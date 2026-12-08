////////////////////////////////////////////////////////////////////////////////
/// DISCLAIMER
///
/// Copyright 2026 SereneDB GmbH, Berlin, Germany
///
/// Licensed under the Apache License, Version 2.0 (the "License");
/// you may not use this file except in compliance with the License.
/// You may obtain a copy of the License at
///
///     http://www.apache.org/licenses/LICENSE-2.0
///
/// Unless required by applicable law or agreed to in writing, software
/// distributed under the License is distributed on an "AS IS" BASIS,
/// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
/// See the License for the specific language governing permissions and
/// limitations under the License.
///
/// Copyright holder is SereneDB GmbH, Berlin, Germany
////////////////////////////////////////////////////////////////////////////////

#include "catch.hpp"
#include "duckdb.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/common/vector/string_vector.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/function/scalar/compressed_materialization_utils.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"

#include <atomic>
#include <thread>

namespace duckdb {

namespace {

string_t WriteToArena(ArenaAllocator &arena, const string &value) {
	auto data = char_ptr_cast(arena.Allocate(value.size()));
	memcpy(data, value.c_str(), value.size());
	return string_t(data, UnsafeNumericCast<uint32_t>(value.size()));
}

} // namespace

TEST_CASE("A result arena starts over once no result holds it", "[vector]") {
	const string first = "the string of the first result";
	ResultArena results(Allocator::DefaultAllocator());
	Vector kept(LogicalType::VARCHAR);
	string_t kept_string;
	optional_ptr<ArenaAllocator> released;
	{
		Vector result(LogicalType::VARCHAR);
		kept_string = WriteToArena(results.Next(result), first);
		StringVector::AddHeapReference(kept, result);
	}
	{
		Vector result(LogicalType::VARCHAR);
		auto &arena = results.Next(result);
		WriteToArena(arena, "the string of the next result");
		released = arena;
	}
	REQUIRE(kept_string.GetString() == first);

	Vector result(LogicalType::VARCHAR);
	auto &arena = results.Next(result);
	REQUIRE(&arena == released.get());
	REQUIRE(arena.SizeInBytes() == 0);
}

TEST_CASE("Every string vector of a result holds its arena", "[vector]") {
	ResultArena results(Allocator::DefaultAllocator());
	const vector<LogicalType> types {
	    LogicalType::VARCHAR, LogicalType::BIT, LogicalType::LIST(LogicalType::VARCHAR),
	    LogicalType::ARRAY(LogicalType::VARCHAR, 2),
	    LogicalType::STRUCT({{"id", LogicalType::BIGINT}, {"names", LogicalType::LIST(LogicalType::VARCHAR)}})};
	for (auto &type : types) {
		Vector result(type);
		auto &held = results.Next(result);
		Vector other(type);
		REQUIRE(&results.Next(other) != &held);
	}

	Vector kept(LogicalType::VARCHAR);
	optional_ptr<ArenaAllocator> held;
	{
		Vector result(LogicalType::LIST(LogicalType::VARCHAR));
		held = results.Next(result);
		StringVector::AddHeapReference(kept, ListVector::GetChild(result));
	}
	Vector next(LogicalType::VARCHAR);
	REQUIRE(&results.Next(next) != held.get());

	ResultArena numbers(Allocator::DefaultAllocator());
	Vector result(LogicalType::LIST(LogicalType::BIGINT));
	auto &arena = numbers.Next(result);
	REQUIRE(&numbers.Next(result) == &arena);
}

TEST_CASE("A result arena that another thread released is written again", "[vector]") {
	const string value = "a string that another thread reads";
	ResultArena results(Allocator::DefaultAllocator());
	auto result = make_uniq<Vector>(LogicalType::VARCHAR);
	auto &arena = results.Next(*result);
	const auto written = WriteToArena(arena, value);
	std::atomic<bool> released {false};
	string read;
	std::thread reader([&, held = std::move(result)]() mutable {
		read = written.GetString();
		held.reset();
		released.store(true, std::memory_order_relaxed);
	});
	while (!released.load(std::memory_order_relaxed)) {
		std::this_thread::yield();
	}
	Vector next(LogicalType::VARCHAR);
	auto &reused = results.Next(next);
	WriteToArena(reused, string(value.size(), 'x'));
	reader.join();
	REQUIRE(&reused == &arena);
	REQUIRE(read == value);
}

TEST_CASE("A JSON result that another thread released is written again", "[vector][json]") {
	DuckDB db(nullptr);
	if (!db.ExtensionIsLoaded("json")) {
		return;
	}
	Connection con(db);
	con.BeginTransaction();
	vector<unique_ptr<Expression>> arguments;
	arguments.push_back(make_uniq<BoundReferenceExpression>(LogicalType::VARCHAR, 0));
	arguments.push_back(make_uniq<BoundConstantExpression>(Value("$.text")));
	auto extract = FunctionBinder(*con.context)
	                   .BindScalarFunction(Identifier::DefaultSchema(), "json_extract_string", std::move(arguments));
	ExpressionExecutor executor(*con.context, *extract);
	auto run = [&](const string &text, Vector &result) {
		const string document = "{\"text\": \"" + text + "\"}";
		DataChunk input;
		input.Initialize(Allocator::DefaultAllocator(), {LogicalType::VARCHAR});
		{
			auto writer = FlatVector::Writer<string_t>(input.data[0], 1);
			writer.WriteValue(string_t(document));
		}
		input.CheckCardinality(1);
		executor.ExecuteExpression(input, result);
	};

	const string value = "a string that another thread reads";
	auto result = make_uniq<Vector>(LogicalType::VARCHAR);
	run(value, *result);
	const auto written = FlatVector::GetData<string_t>(*result)[0];
	std::atomic<bool> released {false};
	string read;
	std::thread reader([&, held = std::move(result)]() mutable {
		read = written.GetString();
		held.reset();
		released.store(true, std::memory_order_relaxed);
	});
	while (!released.load(std::memory_order_relaxed)) {
		std::this_thread::yield();
	}
	const string next_value(value.size(), 'x');
	Vector next(LogicalType::VARCHAR);
	run(next_value, next);
	reader.join();
	con.Rollback();
	REQUIRE(FlatVector::GetData<string_t>(next)[0].GetData() == written.GetData());
	REQUIRE(read == value);
	REQUIRE(next.GetValue(0) == Value(next_value));
}

TEST_CASE("A string slice keeps its strings when its source is written again", "[vector]") {
	const string first = "the string before the chunk is reset";
	DataChunk chunk;
	chunk.Initialize(Allocator::DefaultAllocator(), {LogicalType::VARCHAR});
	auto write = [&](const string &value) {
		auto writer = FlatVector::Writer<string_t>(chunk.data[0], 2);
		writer.WriteValue(string_t(value));
		writer.WriteValue(string_t(value));
	};
	write(first);
	SECTION("rows") {
	}
	SECTION("constant") {
		chunk.data[0].SetVectorType(VectorType::CONSTANT_VECTOR);
	}
	Vector kept(LogicalType::VARCHAR);
	string_t kept_string;
	{
		Vector slice(chunk.data[0], 1, 2);
		kept_string = slice.Values<string_t>()[0].GetValue();
		StringVector::AddHeapReference(kept, slice);
	}
	chunk.Reset();
	write("the string after the chunk was reset");
	REQUIRE(kept_string.GetString() == first);
}

TEST_CASE("Decompressed strings stay as they are when the function runs again", "[vector]") {
	DuckDB db(nullptr);
	Connection con(db);
	vector<unique_ptr<Expression>> strings;
	strings.push_back(make_uniq<BoundReferenceExpression>(LogicalType::VARCHAR, 0));
	vector<unique_ptr<Expression>> compressed;
	compressed.push_back(make_uniq<BoundFunctionExpression>(
	    BoundScalarFunction(CMStringCompressFun::GetFunction(LogicalType::UHUGEINT)), std::move(strings), nullptr));
	BoundFunctionExpression decompress(BoundScalarFunction(CMStringDecompressFun::GetFunction(LogicalType::UHUGEINT)),
	                                   std::move(compressed), nullptr);
	ExpressionExecutor executor(*con.context, decompress);
	auto run = [&](const string &value, Vector &result) {
		DataChunk input;
		input.Initialize(Allocator::DefaultAllocator(), {LogicalType::VARCHAR});
		{
			auto writer = FlatVector::Writer<string_t>(input.data[0], 1);
			writer.WriteValue(string_t(value));
		}
		input.CheckCardinality(1);
		executor.ExecuteExpression(input, result);
	};
	Vector first(LogicalType::VARCHAR);
	Vector second(LogicalType::VARCHAR);
	run("customer 10001", first);
	run("customer 20002", second);
	REQUIRE(first.GetValue(0) == Value("customer 10001"));
	REQUIRE(second.GetValue(0) == Value("customer 20002"));
}

} // namespace duckdb

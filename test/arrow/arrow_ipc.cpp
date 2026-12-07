#include "catch.hpp"

#include "arrow/arrow_test_helper.hpp"

#include <fstream>
#include <sstream>
#include <thread>

#ifndef _WIN32
#include <sys/stat.h>
#endif

using namespace duckdb;

namespace arrow_ipc_test {

vector<string> Messages(Connection &con, const string &query) {
	auto result = con.Query("SELECT ipc FROM to_arrow_ipc((" + query + ")) ORDER BY header DESC");
	REQUIRE_NO_FAIL(*result);
	vector<string> messages;
	for (idx_t row = 0; row < result->RowCount(); row++) {
		messages.push_back(StringValue::Get(result->Collection().GetValue(0, row)));
	}
	return messages;
}

unique_ptr<QueryResult> Scan(Connection &con, const vector<string> &messages) {
	vector<Value> buffers;
	for (auto &message : messages) {
		buffers.push_back(Value::STRUCT(
		    {{"ptr", Value::POINTER(CastPointerToValue(message.data()))}, {"size", Value::UBIGINT(message.size())}}));
	}
	return con.Query("SELECT count(*), sum(i), count(s), count(DISTINCT s) FROM scan_arrow_ipc($1)",
	                 Value::LIST(buffers));
}

void ReleaseSchema(ArrowSchema *schema) {
	schema->release = nullptr;
}

void ReleaseArray(ArrowArray *array) {
	array->release = nullptr;
}

unique_ptr<QueryResult> ScanText(Connection &con, const vector<int32_t> &offsets, uint8_t validity, const char *text) {
	ArrowSchema column_schema {};
	column_schema.format = "u";
	column_schema.name = "s";
	column_schema.flags = ARROW_FLAG_NULLABLE;
	column_schema.release = ReleaseSchema;
	ArrowSchema *schema_children[1] = {&column_schema};
	ArrowSchema schema {};
	schema.format = "+s";
	schema.n_children = 1;
	schema.children = schema_children;
	schema.release = ReleaseSchema;

	const void *column_buffers[3] = {&validity, offsets.data(), text};
	ArrowArray column {};
	column.length = int64_t(offsets.size()) - 1;
	column.null_count = -1;
	column.n_buffers = 3;
	column.buffers = column_buffers;
	column.release = ReleaseArray;
	ArrowArray *array_children[1] = {&column};
	const void *buffers[1] = {nullptr};
	ArrowArray array {};
	array.length = column.length;
	array.n_buffers = 1;
	array.buffers = buffers;
	array.n_children = 1;
	array.children = array_children;
	array.release = ReleaseArray;

	ArrowArrayStream stream {};
	ArrowTestHelper::SingleBatchStream(stream, schema, array);
	auto result = con.Query(ArrowTestHelper::ArrowScanSelect(ArrowTestHelper::ConstructArrowScan(stream)));
	stream.release = nullptr;
	return result;
}

} // namespace arrow_ipc_test

TEST_CASE("scan_arrow_ipc reads the messages of to_arrow_ipc", "[arrow]") {
	DuckDB db(nullptr);
	if (!db.ExtensionIsLoaded("arrow")) {
		return;
	}
	Connection con(db);
	auto messages = arrow_ipc_test::Messages(
	    con, "SELECT i, CASE WHEN i % 3 <> 0 THEN 'text ' || i END AS s FROM range(500000) t(i)");
	REQUIRE(messages.size() > 2);

	SECTION("one buffer per message") {
		auto result = arrow_ipc_test::Scan(con, messages);
		REQUIRE(CHECK_COLUMN(result, 0, {500000}));
		REQUIRE(CHECK_COLUMN(result, 1, {Value::HUGEINT(124999750000)}));
		REQUIRE(CHECK_COLUMN(result, 2, {333333}));
		REQUIRE(CHECK_COLUMN(result, 3, {333333}));
	}
	SECTION("a stream from before Arrow 0.15") {
		string stream;
		for (auto &message : messages) {
			stream += message.substr(sizeof(uint32_t));
		}
		stream += string(sizeof(uint32_t), '\0');
		auto result = arrow_ipc_test::Scan(con, {stream});
		REQUIRE(CHECK_COLUMN(result, 0, {500000}));
		REQUIRE(CHECK_COLUMN(result, 1, {Value::HUGEINT(124999750000)}));
		REQUIRE(CHECK_COLUMN(result, 2, {333333}));
		REQUIRE(CHECK_COLUMN(result, 3, {333333}));
	}
	SECTION("a message that is cut off") {
		messages.back().resize(messages.back().size() - 8);
		auto result = arrow_ipc_test::Scan(con, messages);
		REQUIRE(result->HasError());
		REQUIRE(StringUtil::Contains(result->GetError(), "Arrow IPC buffer is truncated, it ends inside a message"));
	}
}

TEST_CASE("Arrow text whose offsets go back at a NULL row is checked row by row", "[arrow]") {
	DuckDB db(nullptr);
	Connection con(db);
	const vector<int32_t> offsets {2, 4, 0, 2, 4};

	auto result = arrow_ipc_test::ScanText(con, offsets, 0x0D,
	                                       "\xC3\xA9"
	                                       "ab");
	REQUIRE(CHECK_COLUMN(result, 0, {"ab", Value(), "\xC3\xA9", "ab"}));

	result = arrow_ipc_test::ScanText(con, offsets, 0x0D, "\xFFzab");
	REQUIRE(result->HasError());
	REQUIRE(StringUtil::Contains(result->GetError(), "Invalid string encoding found in Arrow data"));

	result = arrow_ipc_test::ScanText(con, offsets, 0x0F,
	                                  "\xC3\xA9"
	                                  "ab");
	REQUIRE(result->HasError());
	REQUIRE(StringUtil::Contains(result->GetError(), "Arrow string offsets must be non-decreasing"));
}

TEST_CASE("Arrow IPC refuses a compressed buffer whose length its compressed bytes cannot hold", "[arrow]") {
	DuckDB db(nullptr);
	if (!db.ExtensionIsLoaded("arrow")) {
		return;
	}
	Connection con(db);
	for (const string codec : {"zstd", "lz4"}) {
		INFO("codec " << codec);
		auto ipc =
		    con.Query("SELECT ipc FROM to_arrow_ipc((SELECT 7::INTEGER AS i FROM range(1000)), compression := '" +
		              codec + "') ORDER BY header DESC");
		REQUIRE_NO_FAIL(*ipc);
		REQUIRE(ipc->RowCount() == 2);
		vector<string> messages;
		for (idx_t row = 0; row < ipc->RowCount(); row++) {
			messages.push_back(StringValue::Get(ipc->Collection().GetValue(0, row)));
		}
		const auto scan = [&]() {
			vector<Value> buffers;
			for (auto &message : messages) {
				buffers.push_back(Value::STRUCT({{"ptr", Value::POINTER(CastPointerToValue(message.data()))},
				                                 {"size", Value::UBIGINT(message.size())}}));
			}
			return con.Query("SELECT count(*), sum(i) FROM scan_arrow_ipc($1)", Value::LIST(buffers));
		};
		auto result = scan();
		REQUIRE(CHECK_COLUMN(result, 0, {1000}));
		REQUIRE(CHECK_COLUMN(result, 1, {7000}));

		auto &batch = messages[1];
		uint32_t metadata_size;
		memcpy(&metadata_size, batch.data() + sizeof(uint32_t), sizeof(metadata_size));
		const idx_t header_size = 2 * sizeof(uint32_t) + metadata_size;
		const int64_t uncompressed = 4000;
		vector<idx_t> found;
		for (idx_t at = header_size; at + sizeof(uncompressed) <= batch.size(); at++) {
			if (memcmp(batch.data() + at, &uncompressed, sizeof(uncompressed)) == 0) {
				found.push_back(at);
			}
		}
		REQUIRE(found.size() == 1);
		const auto claimed = int64_t(1) << 39;
		memcpy(&batch[found[0]], &claimed, sizeof(claimed));
		result = scan();
		REQUIRE(result->HasError());
		REQUIRE(
		    StringUtil::Contains(result->GetError(), "uncompressed length is more than its compressed bytes can hold"));
	}
}

#ifndef _WIN32
TEST_CASE("read_arrow reads a named pipe once", "[arrow]") {
	DuckDB db(nullptr);
	if (!db.ExtensionIsLoaded("arrow")) {
		return;
	}
	Connection con(db);
	const auto file = TestJoinPath(LocalTestDirectoryPath(), "piped_file.arrows");
	const auto pipe = TestJoinPath(LocalTestDirectoryPath(), "pipe.arrows");
	REQUIRE_NO_FAIL(con.Query("COPY (SELECT i, 's' || i AS s FROM range(100000) t(i)) TO '" + file +
	                          "' (FORMAT arrows, ROW_GROUP_SIZE 10000)"));
	std::stringstream stream;
	stream << std::ifstream(file, std::ios::binary).rdbuf();
	const auto bytes = stream.str();

	TestDeleteFile(pipe);
	REQUIRE(mkfifo(pipe.c_str(), S_IRUSR | S_IWUSR) == 0);
	std::thread writer([&] {
		std::ofstream out(pipe, std::ios::binary);
		out.write(bytes.data(), std::streamsize(bytes.size()));
	});
	auto result = con.Query("SELECT count(*), sum(i), count(DISTINCT s) FROM read_arrow('" + pipe + "')");
	writer.join();
	REQUIRE(CHECK_COLUMN(result, 0, {100000}));
	REQUIRE(CHECK_COLUMN(result, 1, {Value::HUGEINT(4999950000)}));
	REQUIRE(CHECK_COLUMN(result, 2, {100000}));
	TestDeleteFile(pipe);
}

TEST_CASE("read_arrow allocates a piped message as its bytes arrive", "[arrow]") {
	DuckDB db(nullptr);
	if (!db.ExtensionIsLoaded("arrow")) {
		return;
	}
	Connection con(db);
	const auto messages = arrow_ipc_test::Messages(con, "SELECT i, i::INTEGER AS j FROM range(1000) t(i)");
	REQUIRE(messages.size() == 2);
	const auto &schema = messages[0];
	const auto &batch = messages[1];
	uint32_t metadata_size;
	memcpy(&metadata_size, batch.data() + sizeof(uint32_t), sizeof(metadata_size));
	const idx_t header_size = 2 * sizeof(uint32_t) + metadata_size;
	const auto pipe = TestJoinPath(LocalTestDirectoryPath(), "pipe_message.arrows");
	const auto read_piped = [&](const string &bytes) {
		TestDeleteFile(pipe);
		REQUIRE(mkfifo(pipe.c_str(), S_IRUSR | S_IWUSR) == 0);
		std::thread writer([&] {
			std::ofstream out(pipe, std::ios::binary);
			out.write(bytes.data(), std::streamsize(bytes.size()));
		});
		auto result = con.Query("SELECT sum(i) FROM read_arrow('" + pipe + "')");
		writer.join();
		TestDeleteFile(pipe);
		return result;
	};

	SECTION("a body that claims far more bytes than the stream holds") {
		auto header = batch.substr(0, header_size);
		const auto body_size = int64_t(batch.size() - header_size);
		vector<idx_t> found;
		for (idx_t at = 0; at + sizeof(body_size) <= header.size(); at++) {
			if (memcmp(header.data() + at, &body_size, sizeof(body_size)) == 0) {
				found.push_back(at);
			}
		}
		REQUIRE(found.size() == 1);
		const auto claimed = int64_t(1) << 62;
		memcpy(&header[found[0]], &claimed, sizeof(claimed));
		auto result = read_piped(schema + header + string(64, '\0'));
		REQUIRE(result->HasError());
		REQUIRE(StringUtil::Contains(result->GetError(), "Arrow IPC stream is truncated, it ends inside a message"));
	}
	SECTION("a header that claims more bytes than memory_limit") {
		REQUIRE_NO_FAIL(con.Query("SET memory_limit = '64MiB'"));
		string prefix(2 * sizeof(uint32_t), '\xFF');
		const int32_t claimed = 0x7FFFFFF0;
		memcpy(&prefix[sizeof(uint32_t)], &claimed, sizeof(claimed));
		auto result = read_piped(schema + prefix + string(64, '\0'));
		REQUIRE(result->HasError());
		REQUIRE(StringUtil::Contains(result->GetError(), "Arrow IPC stream is truncated, it ends inside a message"));
	}
}
#endif

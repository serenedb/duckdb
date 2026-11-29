#include "catch.hpp"
#include "duckdb/common/json_document.hpp"

#include <cstdlib>
#include <cstring>

using namespace duckdb;

namespace {

constexpr idx_t PAGE = 4096;

struct TwoPages {
	TwoPages() : data(static_cast<char *>(std::aligned_alloc(PAGE, 2 * PAGE))) {
		memset(data, '9', 2 * PAGE);
	}
	~TwoPages() {
		std::free(data);
	}
	char *data;
};

} // namespace

TEST_CASE("A JSON document parses alike wherever it lies in memory and whatever bytes follow it", "[json]") {
	const string documents[] = {"[12,34]", "{\"a\":\"x\\\"y\",\"b\":[true,null]}", "1234", "\"quoted\"", "true",
	                            "null"};
	const string after = "5678\"]}, \x01\xff";
	TwoPages pages;
	JSONTreeParser parser;
	for (auto &document : documents) {
		const idx_t size = document.size();
		for (const idx_t at : {idx_t(100), PAGE - size - 10, PAGE - size}) {
			CAPTURE(document, at);
			char *data = pages.data + at;
			memcpy(data, document.data(), size);
			memcpy(data + size, after.data(), after.size());

			JSONParseError error;
			auto root = parser.Parse(data, size, error);
			REQUIRE(root);
			JSONStringWriter parsed;
			parsed.Value(*root);
			REQUIRE(parsed.ToString() == document);

			JSONStringWriter written;
			REQUIRE(parser.Write(data, size, written, error));
			REQUIRE(written.ToString() == document);
			REQUIRE(parser.IsValid(data, size, error));
		}
	}
}

TEST_CASE("JSON parsers, documents and writers keep working after a move", "[json]") {
	const string text = "[1,-2,2.5,\"x\"]";
	JSONTreeParser first;
	JSONTreeParser moved(std::move(first));
	JSONTreeParser assigned;
	assigned = std::move(moved);
	auto root = assigned.Parse(text.data(), text.size());
	REQUIRE(root->size == 4);
	REQUIRE_THROWS_WITH(assigned.Parse("[1,", 3), Catch::Contains("Malformed JSON"));

	auto document = JSONDocument::Parse(text.data(), text.size());
	JSONDocument moved_document(std::move(*document));
	JSONDocument assigned_document;
	assigned_document = std::move(moved_document);
	vector<double> numbers;
	vector<bool> numeric;
	assigned_document.GetRoot().IterateArray([&](JSONValue value) {
		numeric.push_back(value.IsNumber());
		numbers.push_back(value.GetNumber());
	});
	REQUIRE(numeric == vector<bool> {true, true, true, false});
	REQUIRE(numbers == vector<double> {1, -2, 2.5, 0});
	REQUIRE(!JSONValue().IsNumber());
	REQUIRE(JSONValue().GetNumber() == 0);

	JSONWriter writer;
	JSONMutableValue empty;
	REQUIRE(!empty.IsValid());
	auto object = writer.CreateObject();
	REQUIRE(object.IsValid());
	object.AddString("k", "v");
	writer.SetRoot(object);
	JSONWriter moved_writer(std::move(writer));
	JSONWriter assigned_writer;
	assigned_writer = std::move(moved_writer);
	REQUIRE(assigned_writer.ToString() == "{\"k\":\"v\"}");
}

#include "catch.hpp"
#include "duckdb/common/json_document.hpp"
#include "duckdb/common/json_raw_reader.hpp"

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

	JSONStringWriter writer;
	writer.StartObject();
	writer.Key("k");
	writer.String("v");
	writer.EndObject();
	JSONStringWriter moved_writer(std::move(writer));
	JSONStringWriter assigned_writer;
	assigned_writer = std::move(moved_writer);
	REQUIRE(assigned_writer.ToString() == "{\"k\":\"v\"}");
}

TEST_CASE("A raw JSON read returns slices of the original text, also when it retries without trailing commas",
          "[json]") {
	JSONTreeParser parser(JSON_TYPE_READ_FLAGS);
	const std::string text = "{\"a\": [1,  2,], \"b\": 3,}";
	idx_t attempts = 0;
	bool retried = false;
	std::string raw;
	std::string token;
	JSONParseError error;
	const bool read =
	    JSONReader::Read(parser, text.data(), text.size(), error,
	                     [&](simdjson::ondemand::document &document, const JSONSource &source) -> simdjson::error_code {
		                     if (++attempts == 1) {
			                     return simdjson::TAPE_ERROR;
		                     }
		                     retried = source.commas != nullptr;
		                     simdjson::ondemand::object object;
		                     if (auto failed = document.get_object().get(object)) {
			                     return failed;
		                     }
		                     simdjson::ondemand::value value;
		                     if (auto failed = object.find_field("a").get(value)) {
			                     return failed;
		                     }
		                     std::string_view slice;
		                     if (auto failed = value.raw_json().get(slice)) {
			                     return failed;
		                     }
		                     raw = std::string(source.Original(slice));
		                     simdjson::ondemand::value b;
		                     if (auto failed = object.find_field("b").get(b)) {
			                     return failed;
		                     }
		                     token = std::string(source.Token(b.raw_json_token()));
		                     return simdjson::SUCCESS;
	                     });
	REQUIRE(read);
	REQUIRE(attempts == 2);
	REQUIRE(retried);
	REQUIRE(raw == "[1,  2,]");
	REQUIRE(token == "3");

	attempts = 0;
	const std::string plain = "[1, 2]";
	REQUIRE(JSONReader::Read(parser, plain.data(), plain.size(), error,
	                         [&](simdjson::ondemand::document &, const JSONSource &source) -> simdjson::error_code {
		                         attempts++;
		                         retried = source.commas != nullptr;
		                         return simdjson::SUCCESS;
	                         }));
	REQUIRE(attempts == 1);
	REQUIRE(!retried);
}

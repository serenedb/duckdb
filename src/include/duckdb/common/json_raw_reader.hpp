//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/json_raw_reader.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/json_document.hpp"
#include "duckdb/common/read_within_page.hpp"
#include "simdjson.h"

#include <algorithm>
#include <string>
#include <string_view>

namespace duckdb {

//! [json] padded for simdjson: in place where the padding stays in its memory page, otherwise copied into [buffer]
//! with zeroed padding
inline simdjson::padded_string_view PadJSON(std::string_view json, std::string &buffer) {
	if (!json.empty() && ReadableWithinPage(json.data() + json.size() - 1, JSONTreeParser::PADDING + 1)) {
		return simdjson::padded_string_view(json.data(), json.size(), json.size() + JSONTreeParser::PADDING);
	}
	buffer.resize(json.size() + JSONTreeParser::PADDING);
	memcpy(buffer.data(), json.data(), json.size());
	memset(buffer.data() + json.size(), 0, JSONTreeParser::PADDING);
	return simdjson::padded_string_view(buffer.data(), json.size(), buffer.size());
}

//! The first member of [object] whose name, unescaped, is [key]; [escaped] tells that [key] holds a backslash, which a
//! member name only matches through its escapes
simdjson::error_code FindJSONMember(simdjson::ondemand::object &object, std::string_view key, bool escaped,
                                    simdjson::ondemand::value &value, bool &found);

//! A JSON text read for functions that return parts of it as they were written. A read that fails is retried once,
//! on a copy without trailing commas where the text has any, and the slices it returns map back to the original text
class JSONRawReader {
public:
	template <class READ>
	decltype(auto) Read(std::string_view json, READ &&read) {
		Open(json);
		try {
			return read();
		} catch (...) {
			Relax();
		}
		return read();
	}

	simdjson::simdjson_result<simdjson::ondemand::document> Iterate() {
		return parser.iterate(padded);
	}

	//! Whether the current read is the retry without trailing commas
	bool Retried() const {
		return retried;
	}

	//! The original text of a slice of the document
	std::string_view Original(std::string_view view) const {
		if (commas.empty()) {
			return view;
		}
		return input.substr(Offset(view), view.size());
	}

	//! The original text of a scalar token, which ends before a trailing comma the retry removed
	std::string_view Token(std::string_view token) const {
		if (commas.empty()) {
			return token;
		}
		const auto offset = Offset(token);
		auto end = offset + token.size();
		const auto comma = std::lower_bound(commas.begin(), commas.end(), offset);
		if (comma != commas.end() && *comma < end) {
			end = *comma;
		}
		return input.substr(offset, end - offset);
	}

private:
	void Open(std::string_view json) {
		input = json;
		commas.clear();
		retried = false;
		padded = PadJSON(json, buffer);
	}

	void Relax() {
		retried = true;
		FindJSONTrailingCommas(input.data(), input.size(), commas);
		if (commas.empty()) {
			return;
		}
		buffer.resize(input.size() + JSONTreeParser::PADDING);
		memcpy(buffer.data(), input.data(), input.size());
		memset(buffer.data() + input.size(), 0, JSONTreeParser::PADDING);
		for (const auto comma : commas) {
			buffer[comma] = ' ';
		}
		padded = simdjson::padded_string_view(buffer.data(), input.size(), buffer.size());
	}

	idx_t Offset(std::string_view view) const {
		return static_cast<idx_t>(view.data() - padded.data());
	}

	simdjson::ondemand::parser parser;
	std::string buffer;
	std::string_view input;
	simdjson::padded_string_view padded;
	vector<idx_t> commas;
	bool retried = false;
};

} // namespace duckdb

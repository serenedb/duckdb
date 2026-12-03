#include "duckdb/formats/utf8_validation.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/vector.hpp"
#include "simdutf.h"

namespace duckdb {

Utf8Validation ParseUtf8Validation(const string &value) {
	if (StringUtil::CIEquals(value, "strict")) {
		return Utf8Validation::STRICT_UTF8;
	}
	if (StringUtil::CIEquals(value, "replace")) {
		return Utf8Validation::REPLACE_UTF8;
	}
	if (StringUtil::CIEquals(value, "ignore")) {
		return Utf8Validation::IGNORE_UTF8;
	}
	throw BinderException("utf8_validation option \"%s\" not recognized, must be one of 'strict', 'replace', 'ignore'",
	                      value);
}

std::string_view Utf8Replacement(Utf8Validation mode) {
	return mode == Utf8Validation::REPLACE_UTF8 ? "?" : "";
}

namespace {

template <class VALID, class INVALID>
void WalkUtf8(const char *data, idx_t size, VALID &&valid, INVALID &&invalid) {
	idx_t i = 0;
	while (i < size) {
		const auto result = simdutf::validate_utf8_with_errors(data + i, size - i);
		if (result.error == simdutf::SUCCESS) {
			valid(data + i, size - i);
			return;
		}
		valid(data + i, result.count);
		invalid();
		i += result.count + 1;
		while (i < size && (static_cast<uint8_t>(data[i]) & 0xC0) == 0x80) {
			i++;
		}
	}
}

} // namespace

void RepairUtf8(const char *data, idx_t size, std::string_view replacement, string &out) {
	out.reserve(out.size() + size);
	WalkUtf8(
	    data, size, [&](const char *run, idx_t length) { out.append(run, length); },
	    [&]() { out.append(replacement.data(), replacement.size()); });
}

string_t RepairUtf8(Utf8Validation mode, Vector &result, const char *data, idx_t size) {
	D_ASSERT(mode != Utf8Validation::STRICT_UTF8);
	const auto replacement = Utf8Replacement(mode);
	idx_t length = 0;
	WalkUtf8(
	    data, size, [&](const char *, idx_t run) { length += run; }, [&]() { length += replacement.size(); });
	auto target = StringVector::EmptyString(result, length);
	auto out = target.GetDataWriteable();
	WalkUtf8(
	    data, size,
	    [&](const char *run, idx_t run_length) {
		    memcpy(out, run, run_length);
		    out += run_length;
	    },
	    [&]() {
		    memcpy(out, replacement.data(), replacement.size());
		    out += replacement.size();
	    });
	target.Finalize();
	return target;
}

} // namespace duckdb

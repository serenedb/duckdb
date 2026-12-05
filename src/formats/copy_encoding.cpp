#include "duckdb/formats/copy_encoding.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/formats/copy_fields.hpp"
#include "duckdb/formats/copy_options.hpp"
#include "simdutf.h"

namespace duckdb {

namespace {

[[noreturn]] void ThrowInvalidUtf8(std::string_view utf8) {
	ThrowCopyError("22021", CopyInvalidUtf8(utf8));
}

[[noreturn]] void ThrowNotInLatin1(std::string_view utf8) {
	const idx_t valid = Utf8Proc::ValidPrefixLength(utf8.data(), utf8.size());
	for (idx_t at = 0; at < valid;) {
		const auto lead = static_cast<uint8_t>(utf8[at]);
		const idx_t length = Utf8Proc::ClassifyLead(lead).claimed;
		if (length > 2 || (length == 2 && lead > 0xC3)) {
			string bytes;
			for (idx_t i = at; i < at + length; i++) {
				bytes += StringUtil::Format("%s0x%02x", i == at ? "" : " ", static_cast<uint8_t>(utf8[i]));
			}
			ThrowCopyError("22P05", "character with byte sequence " + bytes +
			                            " in encoding \"UTF8\" has no equivalent in encoding \"LATIN1\"");
		}
		at += length;
	}
	ThrowInvalidUtf8(utf8);
}

} // namespace

std::optional<TextEncoding> CopyOutputEncoding(const string &name) {
	if (name == "utf-8") {
		return std::nullopt;
	}
	const bool little_endian = name == "utf-16" || name == "utf-32";
	const auto encoding = FindTextEncoding(little_endian ? name + "le" : name);
	if (!encoding) {
		throw InternalException("COPY has no encoder for \"%s\"", name);
	}
	return encoding;
}

CopyEncoder::CopyEncoder(TextEncoding encoding_p) : encoding(encoding_p) {
}

void CopyEncoder::Encode(std::string_view input, message::Writer &out) {
	if (!carry.empty()) {
		const idx_t length = Utf8Proc::ClassifyLead(static_cast<uint8_t>(carry[0])).claimed;
		const idx_t take = MinValue<idx_t>(length - carry.size(), input.size());
		carry.append(input.data(), take);
		input.remove_prefix(take);
		if (carry.size() < length) {
			return;
		}
		EncodeComplete(carry, out);
		carry.clear();
	}
	const idx_t end = simdutf::trim_partial_utf8(input.data(), input.size());
	const auto data = input.substr(0, end);
	carry.assign(input.substr(end));
	if (!data.empty()) {
		EncodeComplete(data, out);
	}
}

idx_t CopyEncoder::EncodedSize(std::string_view data) const {
	switch (encoding) {
	case TextEncoding::LATIN1:
		return data.size();
	case TextEncoding::UTF16_LE:
	case TextEncoding::UTF16_BE:
		return simdutf::utf16_length_from_utf8(data.data(), data.size()) * sizeof(char16_t);
	case TextEncoding::UTF32_LE:
	case TextEncoding::UTF32_BE:
		return simdutf::utf32_length_from_utf8(data.data(), data.size()) * sizeof(char32_t);
	}
	throw InternalException("Unsupported text encoding");
}

void CopyEncoder::EncodeComplete(std::string_view data, message::Writer &out) const {
	Utf8EncodeResult result;
	out.Write(EncodedSize(data), [&](uint8_t *buffer) {
		result = EncodeFromUtf8(encoding, data.data(), data.size(), char_ptr_cast(buffer));
		return result.written;
	});
	if (result.read == data.size()) {
		return;
	}
	if (encoding == TextEncoding::LATIN1) {
		ThrowNotInLatin1(data);
	}
	ThrowInvalidUtf8(data);
}

} // namespace duckdb

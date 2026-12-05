#include "duckdb/formats/copy_fields.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/blob.hpp"
#include "duckdb/formats/byte_escaper.hpp"

#include <bit>
#include <cstring>

namespace duckdb {

namespace {

constexpr const char *SQLSTATE_BAD_COPY_FILE_FORMAT = "22P04";
constexpr idx_t PRINTOUT_BYTES = 100;

bool IsEndMarkerPrefix(std::string_view bytes) {
	return bytes == "\\" || bytes == "\\." || bytes == "\\.\r";
}

} // namespace

std::string_view UnescapePostgresText(std::string_view field, char *out, bool &escaped_high_or_nul) {
	escaped_high_or_nul = false;
	const char *end = RewriteSpecials(out, field, MatchAny('\\'), [&](char *&cursor, idx_t at) -> idx_t {
		idx_t i = at + 1;
		if (i == field.size()) {
			*cursor++ = '\\';
			return i;
		}
		const char e = field[i++];
		switch (e) {
		case 'b':
			*cursor++ = '\b';
			break;
		case 'f':
			*cursor++ = '\f';
			break;
		case 'n':
			*cursor++ = '\n';
			break;
		case 'r':
			*cursor++ = '\r';
			break;
		case 't':
			*cursor++ = '\t';
			break;
		case 'v':
			*cursor++ = '\v';
			break;
		case 'x': {
			int value = 0;
			idx_t digits = 0;
			for (; digits < 2 && i < field.size(); digits++, i++) {
				const int digit = Blob::HexValue(field[i]);
				if (digit < 0) {
					break;
				}
				value = value * 16 + digit;
			}
			escaped_high_or_nul |= digits > 0 && (value == 0 || value >= 0x80);
			*cursor++ = digits == 0 ? 'x' : static_cast<char>(value);
			break;
		}
		case '0':
		case '1':
		case '2':
		case '3':
		case '4':
		case '5':
		case '6':
		case '7': {
			int value = e - '0';
			for (idx_t digits = 1; digits < 3 && i < field.size() && Blob::OctalDigit(field[i]); digits++, i++) {
				value = value * 8 + (field[i] - '0');
			}
			value &= 0xFF;
			escaped_high_or_nul |= value == 0 || value >= 0x80;
			*cursor++ = static_cast<char>(value);
			break;
		}
		case '.':
			ThrowCopyError(SQLSTATE_BAD_COPY_FILE_FORMAT, "end-of-copy marker is not alone on its line");
		default:
			*cursor++ = e;
			break;
		}
		return i;
	});
	return {out, static_cast<size_t>(end - out)};
}

std::string_view UnquotePostgresCsv(std::string_view field, char quote, char escape, char *out) {
	bool quoted = false;
	const char *end = RewriteSpecials(out, field, MatchAny(quote, escape), [&](char *&cursor, idx_t at) -> idx_t {
		const char c = field[at];
		if (quoted && c == escape && at + 1 < field.size() && (field[at + 1] == escape || field[at + 1] == quote)) {
			*cursor++ = field[at + 1];
			return at + 2;
		}
		if (c == quote) {
			quoted = !quoted;
		} else {
			*cursor++ = c;
		}
		return at + 1;
	});
	return {out, static_cast<size_t>(end - out)};
}

void CopyEndMarkerScanner::LearnLineBreak(const char *data, idx_t at, idx_t size) {
	if (data[at] == '\n') {
		line_break = '\n';
	} else if (at + 1 < size) {
		crlf = data[at + 1] == '\n';
		line_break = crlf ? '\n' : '\r';
	} else {
		cr_pending = true;
	}
}

CopyEndScan CopyEndMarkerScanner::Scan(std::string_view chunk) {
	CopyEndScan result;
	if (ended) {
		return result;
	}
	while (!pending.empty() && !chunk.empty()) {
		if (pending == "\\.\r" && chunk.front() != '\n') {
			ended = true;
			pending.clear();
			return result;
		}
		pending.push_back(chunk.front());
		if (pending == "\\.\n" || pending == "\\.\r\n") {
			ended = true;
			pending.clear();
			return result;
		}
		if (IsEndMarkerPrefix(pending)) {
			chunk.remove_prefix(1);
			continue;
		}
		pending.pop_back();
		escape_carry = pending == "\\" ? 1 : 0;
		at_line_start = false;
		carry = std::move(pending);
		pending.clear();
		result.carry = carry;
		break;
	}
	if (!pending.empty()) {
		return result;
	}
	result.data = ScanChunk(chunk);
	return result;
}

std::string_view CopyEndMarkerScanner::Finish() {
	if (ended || pending == "\\." || pending == "\\.\r") {
		ended = true;
		pending.clear();
		return std::string_view();
	}
	carry = std::move(pending);
	pending.clear();
	return carry;
}

std::string_view CopyEndMarkerScanner::Hold(std::string_view chunk, idx_t at) {
	pending = string(chunk.substr(at));
	return chunk.substr(0, at);
}

std::string_view CopyEndMarkerScanner::ScanChunk(std::string_view chunk) {
	const char *data = chunk.data();
	const idx_t size = chunk.size();
	std::string_view result = chunk;
	CsvScanEscapedBlocks(data, size, '\\', escape_carry, [&](const CsvEscapedBlock &block) {
		const idx_t last = block.available - 1;
		uint64_t candidates = block.escapes & ~block.escaped;
		const bool line_start = at_line_start;
		const char final_byte = data[block.offset + last];
		at_line_start = (final_byte == '\n' || final_byte == '\r') && !((block.escaped >> last) & 1);
		if (!candidates) {
			return true;
		}
		candidates &= ((block.vector.EqualAny('\n', '\r') & ~block.escaped) << 1) | uint64_t(line_start);
		for (; candidates; candidates &= candidates - 1) {
			const idx_t at = block.offset + NumericCast<idx_t>(std::countr_zero(candidates));
			if (at + 1 == size || (data[at + 1] == '.' && at + 2 == size)) {
				result = Hold(chunk, at);
				return false;
			}
			if (data[at + 1] != '.') {
				continue;
			}
			if (data[at + 2] == '\r') {
				if (at + 3 == size) {
					result = Hold(chunk, at);
					return false;
				}
			} else if (data[at + 2] != '\n') {
				continue;
			}
			ended = true;
			result = chunk.substr(0, at);
			return false;
		}
		return true;
	});
	return result;
}

string CopyPrintout(std::string_view value) {
	if (value.size() <= PRINTOUT_BYTES) {
		return string(value);
	}
	idx_t size = PRINTOUT_BYTES;
	while (size != 0 && Utf8Proc::IsContinuation(static_cast<uint8_t>(value[size]))) {
		size--;
	}
	return string(value.substr(0, size)) + "...";
}

bool CopyValidText(std::string_view bytes) {
	return Utf8TextValid(bytes.data(), bytes.size());
}

string CopyInvalidUtf8(std::string_view bytes) {
	const idx_t valid = Utf8Proc::ValidPrefixLength(bytes.data(), bytes.size());
	idx_t offset = bytes.substr(0, valid).find('\0');
	idx_t length = 1;
	if (offset == std::string_view::npos) {
		D_ASSERT(valid < bytes.size());
		offset = valid;
		length = Utf8Proc::ClassifyLead(static_cast<uint8_t>(bytes[offset])).claimed;
	}
	string message = "invalid byte sequence for encoding \"UTF8\":";
	for (idx_t at = offset; at < MinValue<idx_t>(offset + length, bytes.size()); at++) {
		message += StringUtil::Format(" 0x%02x", static_cast<uint8_t>(bytes[at]));
	}
	return message;
}

string CopyContext(const string &source, idx_t line, const string &column, bool has_value, const string &value) {
	auto context = source + ", line " + std::to_string(line);
	if (!column.empty()) {
		context += ", column " + column;
	}
	if (has_value) {
		context += ": \"" + value + "\"";
	}
	return context;
}

} // namespace duckdb

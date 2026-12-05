//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/formats/byte_escaper.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/exception.hpp"
#include "duckdb/common/read_within_page.hpp"
#include "duckdb/formats/csv_simd.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <iterator>
#include <string_view>

namespace duckdb {

class ByteSet {
public:
	constexpr ByteSet() = default;
	explicit constexpr ByteSet(std::string_view bytes) {
		for (const char byte : bytes) {
			Add(byte);
		}
	}

	constexpr void Add(char byte) {
		AddRange(byte, byte);
	}
	constexpr void AddRange(char first, char last) {
		Members next = members;
		for (unsigned value = static_cast<uint8_t>(first); value <= static_cast<uint8_t>(last); value++) {
			next[value >> 4] = static_cast<uint16_t>(next[value >> 4] | (1U << (value & 0x0F)));
		}
		Build(next);
		members = next;
	}

	uint64_t operator()(const CsvVector &block) const {
		return block.Lookup(low, high);
	}
	bool In(std::string_view field) const {
		if (field.size() - 1 < CSV_BLOCK_BYTES - 1) {
			if (const char *readable = ReadableWithinPage(field.data(), CSV_BLOCK_BYTES)) {
				return (CsvVector(readable).Lookup(low, high) & ((uint64_t(1) << field.size()) - 1)) != 0;
			}
		}
		return Find(field, 0) < field.size();
	}
	idx_t Find(std::string_view field, idx_t from) const;

private:
	using Members = std::array<uint16_t, 16>;

	constexpr void Build(const Members &next) {
		uint16_t groups[8] = {};
		idx_t count = 0;
		uint8_t next_low[16] = {};
		uint8_t next_high[16] = {};
		for (idx_t nibble = 0; nibble < 16; nibble++) {
			const uint16_t lows = next[nibble];
			if (!lows) {
				continue;
			}
			idx_t group = 0;
			while (group < count && groups[group] != lows) {
				group++;
			}
			if (group == count) {
				if (count == 8) {
					throw InternalException("ByteSet holds at most eight different low-nibble patterns");
				}
				groups[count++] = lows;
				for (idx_t value = 0; value < 16; value++) {
					if ((lows >> value) & 1) {
						next_low[value] = static_cast<uint8_t>(next_low[value] | (1U << group));
					}
				}
			}
			next_high[nibble] = static_cast<uint8_t>(1U << group);
		}
		std::copy(std::begin(next_low), std::end(next_low), low);
		std::copy(std::begin(next_high), std::end(next_high), high);
	}

	Members members = {};
	uint8_t low[16] = {};
	uint8_t high[16] = {};
};

template <class... BYTES>
auto MatchAny(BYTES... bytes) {
	return [=](const CsvVector &block) {
		return block.EqualAny(bytes...);
	};
}

template <class MATCH>
uint64_t SpecialBits(std::string_view field, idx_t at, const MATCH &match) {
	const idx_t rest = field.size() - at;
	return match(LoadBlock(field.data() + at, rest)) & BlockMask(rest);
}

template <class MATCH>
idx_t FindSpecial(std::string_view field, idx_t from, const MATCH &match) {
	for (idx_t block = from; block < field.size(); block += CSV_BLOCK_BYTES) {
		if (const uint64_t bits = SpecialBits(field, block, match)) {
			return block + static_cast<idx_t>(std::countr_zero(bits));
		}
	}
	return field.size();
}

template <class MATCH, class VISIT>
void ForEachSpecial(std::string_view field, const MATCH &match, VISIT &&visit) {
	idx_t next = 0;
	for (idx_t block = 0; block < field.size(); block += CSV_BLOCK_BYTES) {
		if (next >= block + CSV_BLOCK_BYTES) {
			continue;
		}
		for (uint64_t bits = SpecialBits(field, block, match); bits; bits &= bits - 1) {
			const idx_t at = block + static_cast<idx_t>(std::countr_zero(bits));
			if (at >= next) {
				next = visit(at);
			}
		}
	}
}

template <class MATCH>
idx_t CountSpecials(std::string_view field, const MATCH &match) {
	idx_t count = 0;
	for (idx_t block = 0; block < field.size(); block += CSV_BLOCK_BYTES) {
		count += static_cast<idx_t>(std::popcount(SpecialBits(field, block, match)));
	}
	return count;
}

template <class MATCH, class EXTRA>
idx_t EscapedSize(std::string_view field, const MATCH &match, EXTRA &&extra) {
	idx_t size = field.size();
	ForEachSpecial(field, match, [&](idx_t at) {
		size += static_cast<idx_t>(extra(field[at]));
		return at + 1;
	});
	return size;
}

template <class MATCH, class REWRITE>
char *RewriteSpecials(char *out, std::string_view field, const MATCH &match, REWRITE &&rewrite) {
	idx_t from = 0;
	ForEachSpecial(field, match, [&](idx_t at) {
		if (at != from) {
			memcpy(out, field.data() + from, at - from);
			out += at - from;
		}
		from = rewrite(out, at);
		return from;
	});
	memcpy(out, field.data() + from, field.size() - from);
	return out + (field.size() - from);
}

template <class MATCH, class SUBSTITUTE>
char *WriteEscaped(char *out, std::string_view field, const MATCH &match, SUBSTITUTE &&substitute) {
	return RewriteSpecials(out, field, match, [&](char *&cursor, idx_t at) {
		cursor = substitute(cursor, field[at]);
		return at + 1;
	});
}

template <class MATCH>
char *WritePrefixed(char *out, std::string_view field, const MATCH &match, char prefix) {
	return WriteEscaped(out, field, match, [prefix](char *cursor, char byte) {
		cursor[0] = prefix;
		cursor[1] = byte;
		return cursor + 2;
	});
}

template <class MATCH>
void PrefixInPlace(char *data, idx_t size, idx_t specials, idx_t lead, const MATCH &match, char prefix) {
	const std::string_view field(data, size);
	idx_t end = size;
	idx_t shift = specials + lead;
	for (idx_t block = size ? (size - 1) / CSV_BLOCK_BYTES * CSV_BLOCK_BYTES : 0; shift > lead;
	     block -= CSV_BLOCK_BYTES) {
		for (uint64_t bits = SpecialBits(field, block, match); bits;) {
			const auto bit = static_cast<idx_t>(63 - std::countl_zero(bits));
			const idx_t at = block + bit;
			memmove(data + at + shift, data + at, end - at);
			data[at + --shift] = prefix;
			end = at;
			bits &= ~(uint64_t(1) << bit);
		}
	}
	if (lead) {
		memmove(data + lead, data, end);
	}
}

} // namespace duckdb

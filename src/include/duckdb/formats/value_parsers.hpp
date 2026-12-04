//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/formats/value_parsers.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/text_parse.hpp"
#include "duckdb/function/scalar/strftime_format.hpp"

namespace duckdb {

[[gnu::always_inline]] inline void MakeString(const char *value, idx_t size, const char *limit, string_t &out) {
	if constexpr (string_t::INLINE_LENGTH == 12 && string_t::PREFIX_LENGTH == 4) {
		uint64_t words[2];
		if (size <= 12 && value + 12 <= limit) {
			uint32_t head;
			uint64_t tail;
			memcpy(&head, value, sizeof(head));
			memcpy(&tail, value + 4, sizeof(tail));
			const idx_t head_bytes = MinValue<idx_t>(size, 4);
			const idx_t tail_bytes = size > 4 ? size - 4 : 0;
			head &= head_bytes == 4 ? ~uint32_t(0) : (uint32_t(1) << (head_bytes * 8)) - 1;
			tail &= tail_bytes == 8 ? ~uint64_t(0) : (uint64_t(1) << (tail_bytes * 8)) - 1;
			words[0] = size | (uint64_t(head) << 32);
			words[1] = tail;
			memcpy(&out, words, sizeof(words));
			return;
		}
		if (size > 12) {
			uint32_t prefix;
			memcpy(&prefix, value, sizeof(prefix));
			words[0] = size | (uint64_t(prefix) << 32);
			words[1] = reinterpret_cast<uintptr_t>(value);
			memcpy(&out, words, sizeof(words));
			return;
		}
	}
	out = string_t(value, UnsafeNumericCast<uint32_t>(size));
}

inline bool IsIsoDateFormat(const StrpTimeFormat &format) {
	return format.format_specifier == "%Y-%m-%d";
}

template <class T>
struct ParsedAs {
	using type = T;
};

template <class FORM, class T>
struct IntegerParser {
	[[gnu::always_inline]] bool operator()(const char *value, idx_t size, T &out) const {
		return TextParse::Integer<FORM>(value, size, limit, out).Ok();
	}
	const char *limit;
};

template <class FORM, class T>
struct FloatParser {
	[[gnu::always_inline]] bool operator()(const char *value, idx_t size, T &out) const {
		return TextParse::Float<FORM>(value, size, limit, separator, out).Ok();
	}
	const char *limit;
	char separator;
};

template <class T>
struct DecimalParser {
	[[gnu::always_inline]] bool operator()(const char *value, idx_t size, T &out) const {
		return TextParse::Decimal(value, size, limit, separator, width, scale, out).Ok();
	}
	const char *limit;
	char separator;
	uint8_t width;
	uint8_t scale;
};

struct ValueParseContext {
	const StrpTimeFormat *date_format;
	const StrpTimeFormat *timestamp_format;
	const char *limit;
	char separator;
};

template <class FORM, class FN>
bool WithValueParser(const LogicalType &type, const ValueParseContext &context, FN &&fn) {
	static constexpr bool STRICT = TextParse::STRICT_FORM<FORM>;
	const char separator = context.separator;
	const char *limit = context.limit;
	switch (type.id()) {
	case LogicalTypeId::BOOLEAN:
		return fn(ParsedAs<bool>(),
		          [](const char *value, idx_t size, bool &out) { return TryCastStringBool(value, size, out, STRICT); });
	case LogicalTypeId::TINYINT:
		return fn(ParsedAs<int8_t>(), IntegerParser<FORM, int8_t> {limit});
	case LogicalTypeId::SMALLINT:
		return fn(ParsedAs<int16_t>(), IntegerParser<FORM, int16_t> {limit});
	case LogicalTypeId::INTEGER:
		return fn(ParsedAs<int32_t>(), IntegerParser<FORM, int32_t> {limit});
	case LogicalTypeId::BIGINT:
		return fn(ParsedAs<int64_t>(), IntegerParser<FORM, int64_t> {limit});
	case LogicalTypeId::UTINYINT:
		return fn(ParsedAs<uint8_t>(), IntegerParser<FORM, uint8_t> {limit});
	case LogicalTypeId::USMALLINT:
		return fn(ParsedAs<uint16_t>(), IntegerParser<FORM, uint16_t> {limit});
	case LogicalTypeId::UINTEGER:
		return fn(ParsedAs<uint32_t>(), IntegerParser<FORM, uint32_t> {limit});
	case LogicalTypeId::UBIGINT:
		return fn(ParsedAs<uint64_t>(), IntegerParser<FORM, uint64_t> {limit});
	case LogicalTypeId::HUGEINT:
		return fn(ParsedAs<hugeint_t>(), [](const char *value, idx_t size, hugeint_t &out) {
			return TryCast::Operation<string_t, hugeint_t>(string_t(value, NumericCast<uint32_t>(size)), out, STRICT);
		});
	case LogicalTypeId::UHUGEINT:
		return fn(ParsedAs<uhugeint_t>(), [](const char *value, idx_t size, uhugeint_t &out) {
			return TryCast::Operation<string_t, uhugeint_t>(string_t(value, NumericCast<uint32_t>(size)), out, STRICT);
		});
	case LogicalTypeId::DOUBLE:
		return fn(ParsedAs<double>(), FloatParser<FORM, double> {limit, separator});
	case LogicalTypeId::FLOAT:
		return fn(ParsedAs<float>(), FloatParser<FORM, float> {limit, separator});
	case LogicalTypeId::DATE: {
		const auto format = context.date_format;
		if (!format->Empty()) {
			const bool iso = IsIsoDateFormat(*format);
			return fn(ParsedAs<date_t>(), [format, iso](const char *value, idx_t size, date_t &out) {
				return (iso && FastDate(value, size, out)) || format->TryParseDate(value, size, out);
			});
		}
		return fn(ParsedAs<date_t>(), [](const char *value, idx_t size, date_t &out) {
			return TextParse::Date<FORM>(value, size, out).Ok();
		});
	}
	case LogicalTypeId::TIME:
		return fn(ParsedAs<dtime_t>(), [](const char *value, idx_t size, dtime_t &out) {
			return TextParse::Time<FORM>(value, size, out).Ok();
		});
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ: {
		const auto format = context.timestamp_format;
		if (!format->Empty()) {
			return fn(ParsedAs<timestamp_t>(), [format](const char *value, idx_t size, timestamp_t &out) {
				return format->TryParseTimestamp(value, size, out);
			});
		}
		if (type.id() == LogicalTypeId::TIMESTAMP) {
			return fn(ParsedAs<timestamp_t>(), [](const char *value, idx_t size, timestamp_t &out) {
				return TextParse::Timestamp<FORM>(value, size, out).Ok();
			});
		}
		return fn(ParsedAs<timestamp_t>(), [](const char *value, idx_t size, timestamp_t &out) {
			return Timestamp::TryConvertTimestamp(value, size, out, true, nullptr, STRICT) ==
			       TimestampCastResult::SUCCESS;
		});
	}
	case LogicalTypeId::DECIMAL: {
		uint8_t width;
		uint8_t scale;
		type.GetDecimalProperties(width, scale);
		switch (type.InternalType()) {
		case PhysicalType::INT16:
			return fn(ParsedAs<int16_t>(), DecimalParser<int16_t> {limit, separator, width, scale});
		case PhysicalType::INT32:
			return fn(ParsedAs<int32_t>(), DecimalParser<int32_t> {limit, separator, width, scale});
		case PhysicalType::INT64:
			return fn(ParsedAs<int64_t>(), DecimalParser<int64_t> {limit, separator, width, scale});
		case PhysicalType::INT128:
			return fn(ParsedAs<hugeint_t>(), DecimalParser<hugeint_t> {limit, separator, width, scale});
		default:
			throw InternalException("Invalid physical type for a decimal");
		}
	}
	default:
		return unsupported();
	}
}

template <class FORM, class FN>
bool WithValueParser(const LogicalType &type, const ValueParseContext &context, FN &&fn) {
	return VisitValueParser<FORM>(type, context, std::forward<FN>(fn), [&]() -> bool {
		throw InternalException("No value parser for %s", type.ToString());
	});
}

bool HasValueParser(const LogicalType &type);
bool ParsesTextDirectly(const LogicalType &type, char thousands_separator, bool zone_names);
bool ValueParses(const LogicalType &type, const char *value, idx_t size, const ValueParseContext &context);

} // namespace duckdb

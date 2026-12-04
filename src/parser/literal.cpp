#include "duckdb/parser/literal.hpp"

#include "duckdb/common/algorithm.hpp"
#include "duckdb/common/exception/parser_exception.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/bignum.hpp"
#include "duckdb/common/types/decimal.hpp"
#include "duckdb/common/types/value.hpp"

#include <absl/numeric/int128.h>
#include <absl/strings/str_replace.h>

namespace duckdb {

Literal::Literal(LiteralKind kind_p, string text_p) : kind(kind_p), text(std::move(text_p)) {
}

Literal Literal::Null() {
	return Literal(LiteralKind::NULL_LITERAL, string());
}

Literal Literal::Boolean(bool value) {
	return Literal(LiteralKind::BOOLEAN, value ? "true" : "false");
}

Literal Literal::Integer(int64_t value) {
	return Literal(LiteralKind::INTEGER, std::to_string(value));
}

static bool IsPrefixedInteger(const string &text) {
	const idx_t start = text[0] == '-' ? 1 : 0;
	if (text.size() < start + 3 || text[start] != '0') {
		return false;
	}
	const auto prefix = StringUtil::CharacterToLower(text[start + 1]);
	return prefix == 'x' || prefix == 'o' || prefix == 'b';
}

static idx_t PrefixedIntegerDigitsStart(const string &text) {
	return text[0] == '-' ? 3 : 2;
}

static int PrefixedIntegerDigitBits(const string &text, idx_t digits_start) {
	const auto prefix = StringUtil::CharacterToLower(text[digits_start - 1]);
	return prefix == 'x' ? 4 : prefix == 'o' ? 3 : 1;
}

static uint32_t PrefixedIntegerDigit(char c) {
	return static_cast<uint32_t>(c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10);
}

static bool TryPrefixedIntegerMagnitude(const string &text, absl::uint128 &result) {
	const auto digits_start = PrefixedIntegerDigitsStart(text);
	const auto digit_bits = PrefixedIntegerDigitBits(text, digits_start);
	absl::uint128 magnitude = 0;
	for (idx_t pos = digits_start; pos < text.size(); pos++) {
		if (text[pos] == '_') {
			continue;
		}
		if (absl::Uint128High64(magnitude) >> (64 - digit_bits) != 0) {
			return false;
		}
		magnitude = magnitude << digit_bits | PrefixedIntegerDigit(text[pos]);
	}
	result = magnitude;
	return true;
}

static bool TryMagnitudeToInt64(bool negative, absl::uint128 magnitude, int64_t &result) {
	if (magnitude > static_cast<uint64_t>(NumericLimits<int64_t>::Maximum()) + negative) {
		return false;
	}
	const auto low = absl::Uint128Low64(magnitude);
	result = static_cast<int64_t>(negative ? ~low + 1 : low);
	return true;
}

static string PrefixedIntegerToBignum(const string &text) {
	const auto digits_start = PrefixedIntegerDigitsStart(text);
	const auto digit_bits = PrefixedIntegerDigitBits(text, digits_start);
	vector<uint8_t> bytes;
	uint32_t pending = 0;
	int pending_bits = 0;
	for (idx_t pos = text.size(); pos > digits_start; pos--) {
		if (text[pos - 1] == '_') {
			continue;
		}
		pending |= PrefixedIntegerDigit(text[pos - 1]) << pending_bits;
		pending_bits += digit_bits;
		if (pending_bits >= 8) {
			bytes.push_back(static_cast<uint8_t>(pending));
			pending >>= 8;
			pending_bits -= 8;
		}
	}
	bytes.push_back(static_cast<uint8_t>(pending));
	while (bytes.size() > 1 && bytes.back() == 0) {
		bytes.pop_back();
	}
	std::reverse(bytes.begin(), bytes.end());
	return Bignum::FromByteArray(bytes.data(), bytes.size(), text[0] == '-');
}

static Value PrefixedIntegerToValue(const string &text) {
	const bool negative = text[0] == '-';
	absl::uint128 magnitude;
	if (TryPrefixedIntegerMagnitude(text, magnitude)) {
		int64_t value;
		if (TryMagnitudeToInt64(negative, magnitude, value)) {
			if (value >= NumericLimits<int32_t>::Minimum() && value <= NumericLimits<int32_t>::Maximum()) {
				return Value::INTEGER(static_cast<int32_t>(value));
			}
			return Value::BIGINT(value);
		}
		const auto hugeint_limit = absl::uint128(1) << 127;
		if (negative ? magnitude <= hugeint_limit : magnitude < hugeint_limit) {
			return Value::HUGEINT(hugeint_t::FromUint128(negative ? -magnitude : magnitude));
		}
		if (!negative) {
			return Value::UHUGEINT(uhugeint_t::FromUint128(magnitude));
		}
	}
	return Value::BIGNUM(PrefixedIntegerToBignum(text));
}

Literal Literal::Number(string text) {
	if (!IsPrefixedInteger(text)) {
		for (auto c : text) {
			if (c == '.' || c == 'e' || c == 'E') {
				return Literal(LiteralKind::NUMERIC, std::move(text));
			}
		}
	}
	return Literal(LiteralKind::INTEGER, std::move(text));
}

Literal Literal::String(string text) {
	return Literal(LiteralKind::STRING, std::move(text));
}

Literal Literal::Hex(string text) {
	if (text.size() % 2 != 0) {
		throw ParserException("Hex string literal must have an even number of hex digits");
	}
	for (auto c : text) {
		if (!StringUtil::CharacterIsHex(c)) {
			throw ParserException("Hex string literal contains a non-hexadecimal character '%c'", c);
		}
	}
	return Literal(LiteralKind::HEX, std::move(text));
}

Literal Literal::Bit(string text) {
	for (auto c : text) {
		if (c != '0' && c != '1') {
			throw ParserException("Bit string literal contains a non-binary character '%c'", c);
		}
	}
	return Literal(LiteralKind::BIT, std::move(text));
}

Literal Literal::Pointer(uintptr_t address) {
	return Literal(LiteralKind::POINTER, Value::POINTER(address).ToString());
}

bool Literal::IsNumeric() const {
	return kind == LiteralKind::INTEGER || kind == LiteralKind::NUMERIC;
}

bool Literal::IsNull() const {
	return kind == LiteralKind::NULL_LITERAL;
}

bool Literal::IsPointer() const {
	return kind == LiteralKind::POINTER;
}

bool Literal::TryGetInt64(int64_t &result) const {
	if (kind != LiteralKind::INTEGER) {
		return false;
	}
	if (IsPrefixedInteger(text)) {
		absl::uint128 magnitude;
		return TryPrefixedIntegerMagnitude(text, magnitude) && TryMagnitudeToInt64(text[0] == '-', magnitude, result);
	}
	return TryCast::Operation<string_t, int64_t>(string_t(text), result);
}

Literal Literal::Negate() const {
	D_ASSERT(IsNumeric());
	if (!text.empty() && text[0] == '-') {
		return Literal(kind, text.substr(1));
	}
	return Literal(kind, "-" + text);
}

static Value NumberToValue(const string &val) {
	if (IsPrefixedInteger(val)) {
		return PrefixedIntegerToValue(val);
	}
	string_t str_val(val);
	bool try_cast_as_integer = true;
	bool try_cast_as_decimal = true;
	optional_idx decimal_position = optional_idx::Invalid();
	idx_t num_underscores = 0;
	idx_t num_integer_underscores = 0;
	for (idx_t i = 0; i < str_val.GetSize(); i++) {
		if (val[i] == '.') {
			// decimal point: cast as either decimal or double
			try_cast_as_integer = false;
			decimal_position = i;
		}
		if (val[i] == 'e' || val[i] == 'E') {
			// found exponent, cast as double
			try_cast_as_integer = false;
			try_cast_as_decimal = false;
		}
		if (val[i] == '_') {
			num_underscores++;
			if (!decimal_position.IsValid()) {
				num_integer_underscores++;
			}
		}
	}
	if (try_cast_as_integer) {
		int32_t int_value;
		if (TryCast::Operation<string_t, int32_t>(str_val, int_value)) {
			return Value::INTEGER(int_value);
		}
		int64_t bigint_value;
		if (TryCast::Operation<string_t, int64_t>(str_val, bigint_value)) {
			return Value::BIGINT(bigint_value);
		}
		hugeint_t hugeint_value;
		if (TryCast::Operation<string_t, hugeint_t>(str_val, hugeint_value)) {
			return Value::HUGEINT(hugeint_value);
		}
		uhugeint_t uhugeint_value;
		if (TryCast::Operation<string_t, uhugeint_t>(str_val, uhugeint_value)) {
			return Value::UHUGEINT(uhugeint_value);
		}
		// integers beyond uhugeint keep their precision as a bignum
		try {
			auto bignum_str = Bignum::VarcharToBignum(str_val);
			return Value::BIGNUM(bignum_str);
		} catch (const ConversionException &) {
			// not a valid bignum either: fall through to the decimal/double path
		}
	}
	idx_t decimal_offset = val[0] == '-' ? 3 : 2;
	if (try_cast_as_decimal && decimal_position.IsValid() &&
	    str_val.GetSize() - num_underscores < Decimal::MAX_WIDTH_DECIMAL + decimal_offset) {
		// figure out the width/scale based on the decimal position
		auto width = NumericCast<uint8_t>(str_val.GetSize() - 1 - num_underscores);
		auto scale = NumericCast<uint8_t>(width - decimal_position.GetIndex() + num_integer_underscores);
		if (val[0] == '-') {
			width--;
		}
		if (width <= Decimal::MAX_WIDTH_DECIMAL) {
			return Value(str_val).DefaultCastAs(LogicalType::DECIMAL(width, scale));
		}
	}
	// there is an exponent, or the value is too wide for a decimal
	if (num_underscores > 0) {
		auto cleaned = absl::StrReplaceAll(val, {{"_", ""}});
		return Value::DOUBLE(Cast::Operation<string_t, double>(string_t(cleaned)));
	}
	double dbl_value = Cast::Operation<string_t, double>(str_val);
	return Value::DOUBLE(dbl_value);
}

Value Literal::ToValue() const {
	switch (kind) {
	case LiteralKind::NULL_LITERAL:
		return Value();
	case LiteralKind::BOOLEAN:
		return Value::BOOLEAN(text == "true");
	case LiteralKind::INTEGER:
	case LiteralKind::NUMERIC:
		return NumberToValue(text);
	case LiteralKind::STRING:
		return Value(text);
	case LiteralKind::HEX: {
		string bytes;
		bytes.reserve(text.size() / 2);
		for (idx_t i = 0; i + 1 < text.size(); i += 2) {
			auto byte = StringUtil::GetHexValue(text[i]) * 16 + StringUtil::GetHexValue(text[i + 1]);
			bytes.push_back(static_cast<char>(byte));
		}
		return Value::BLOB_RAW(std::move(bytes));
	}
	case LiteralKind::BIT:
		return Value::BIT(text);
	case LiteralKind::POINTER:
		return Value::POINTER(CastToPointer::Operation<string_t, uintptr_t>(string_t(text)));
	default:
		throw InternalException("Cannot convert an invalid literal to a value");
	}
}

string Literal::ToString() const {
	switch (kind) {
	case LiteralKind::NULL_LITERAL:
		return "NULL";
	case LiteralKind::BOOLEAN:
		return text;
	case LiteralKind::INTEGER:
	case LiteralKind::NUMERIC:
		return text;
	case LiteralKind::STRING:
		return SQLString::ToString(text);
	case LiteralKind::HEX:
		return "X'" + text + "'";
	case LiteralKind::BIT:
		return "B'" + text + "'";
	case LiteralKind::POINTER:
		return text;
	default:
		throw InternalException("Cannot render an invalid literal");
	}
}

hash_t Literal::Hash() const {
	auto hash = duckdb::Hash<uint8_t>(static_cast<uint8_t>(kind));
	return CombineHash(hash, duckdb::Hash(text.c_str(), text.size()));
}

bool Literal::operator==(const Literal &other) const {
	return kind == other.kind && text == other.text;
}

bool Literal::operator!=(const Literal &other) const {
	return !(*this == other);
}

} // namespace duckdb

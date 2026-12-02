#include "duckdb/common/types/time.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/cast_helpers.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/common/types/time_zone_names.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/operator/add.hpp"
#include "duckdb/common/operator/multiply.hpp"
#include "duckdb/common/operator/subtract.hpp"
#include "duckdb/common/exception/conversion_exception.hpp"

#include <cctype>
#include <cstring>

namespace duckdb {
static_assert(sizeof(dtime_t) == sizeof(int64_t), "dtime_t was padded");

static bool OnlySpaceRemains(const char *buf, idx_t len, idx_t &pos) {
	while (pos < len && StringUtil::CharacterIsSpace(buf[pos])) {
		pos++;
	}
	return pos == len;
}

//	The offset is Z or ±HH[:MM[:SS]] (PG claims they don't support :SS but they do...)
static bool TryParseOffsetSuffix(const char *buf, idx_t len, idx_t &pos, int32_t &offset, bool &has_offset) {
	has_offset = !OnlySpaceRemains(buf, len, pos);
	int hh = 0;
	int mm = 0;
	int ss = 0;
	if (has_offset && (buf[pos] == 'Z' || buf[pos] == 'z')) {
		pos++;
	} else if (has_offset && !Timestamp::TryParseUTCOffset(buf, pos, len, hh, mm, ss, false)) {
		return false;
	}

	//	Offsets are in seconds in the open interval (-16:00:00, +16:00:00)
	offset = ((hh * Interval::MINS_PER_HOUR) + mm) * Interval::SECS_PER_MINUTE + ss;
	return OnlySpaceRemains(buf, len, pos);
}

static bool TrySkipZoneName(const char *buf, idx_t len, idx_t &pos) {
	const auto start = pos;
	while (pos < len && StringUtil::CharacterIsSpace(buf[pos])) {
		pos++;
	}
	const auto zone_check = TimeZoneNames::Check();
	if ((pos == start && !zone_check) || pos == len || !StringUtil::CharacterIsAlpha(buf[pos])) {
		return false;
	}
	const auto name = pos;
	while (pos < len && Timestamp::CharacterIsTimeZone(buf[pos])) {
		pos++;
	}
	return (!zone_check || zone_check(std::string_view(buf + name, pos - name))) && OnlySpaceRemains(buf, len, pos);
}

idx_t Time::FieldsEnd(const char *buf, idx_t len) {
	idx_t end = 0;
	while (end < len && StringUtil::CharacterIsSpace(buf[end])) {
		end++;
	}
	while (end < len && (StringUtil::CharacterIsDigit(buf[end]) || buf[end] == ':' || buf[end] == '.')) {
		end++;
	}
	return end;
}

bool Time::TryParseMeridiem(const char *buf, idx_t len, idx_t &pos, dtime_t &time) {
	auto word = pos;
	while (word < len && StringUtil::CharacterIsSpace(buf[word])) {
		word++;
	}
	if (len - word < 2 || StringUtil::CharacterToLower(buf[word + 1]) != 'm' ||
	    (word + 2 < len && StringUtil::CharacterIsAlpha(buf[word + 2]))) {
		return true;
	}
	const auto meridiem = StringUtil::CharacterToLower(buf[word]);
	if (meridiem != 'a' && meridiem != 'p') {
		return true;
	}
	const auto hour = time.value / Interval::MICROS_PER_HOUR;
	if (hour > 12) {
		return false;
	}
	if (meridiem == 'a' && hour == 12) {
		time.value -= 12 * Interval::MICROS_PER_HOUR;
	} else if (meridiem == 'p' && hour != 12) {
		time.value += 12 * Interval::MICROS_PER_HOUR;
	}
	pos = word + 2;
	return true;
}

// string format is hh:mm:ss.microsecondsZ
// microseconds and Z are optional
// ISO 8601

bool Time::TryConvertInternal(const char *buf, idx_t len, idx_t &pos, dtime_t &result, bool strict,
                              optional_ptr<int32_t> nanos, bool negative) {
	int64_t hour = -1;
	int32_t min = -1, sec = -1, micros = -1;
	pos = 0;
	if (nanos) {
		*nanos = 0;
	}

	if (len == 0) {
		return false;
	}

	int sep;

	// skip leading spaces
	while (pos < len && StringUtil::CharacterIsSpace(buf[pos])) {
		pos++;
	}

	if (pos >= len) {
		return false;
	}

	if (!StringUtil::CharacterIsDigit(buf[pos])) {
		return false;
	}

	// Allow up to 10 digit interval hours
	hour = 0;
	for (int32_t digits = 10; pos < len && StringUtil::CharacterIsDigit(buf[pos]); ++pos) {
		if (digits-- > 0) {
			hour = hour * 10 + (buf[pos] - '0');
		} else {
			return false;
		}
	}

	if (pos >= len) {
		return false;
	}

	// fetch the separator
	sep = buf[pos++];
	if (sep != ':') {
		// invalid separator
		return false;
	}
	idx_t sep_pos = pos;
	if (pos == len && !strict) {
		min = 0;
	} else {
		if (!Date::ParseDoubleDigit(buf, len, pos, min)) {
			return false;
		}
		if (min < 0 || min >= 60) {
			return false;
		}
	}

	if (pos > len) {
		return false;
	}
	if (pos == len) {
		// no seconds field: in strict mode this is only valid for a two-digit minute (HH:MM),
		// otherwise there is no separator to read and we must not look past the end of the buffer
		if (strict && sep_pos + 2 != pos) {
			return false;
		}
		sec = 0;
	} else {
		if (buf[pos++] != sep) {
			return false;
		}

		if (pos == len && !strict) {
			sec = 0;
		} else {
			if (!Date::ParseDoubleDigit(buf, len, pos, sec)) {
				return false;
			}
			if (sec < 0 || sec >= 60) {
				return false;
			}
		}
	}

	micros = 0;
	if (pos < len && buf[pos] == '.') {
		pos++;
		// we expect some microseconds
		int32_t mult = 100000;
		if (nanos) {
			// do we expect nanoseconds?
			mult *= Interval::NANOS_PER_MICRO;
		}
		int32_t round_digit = -1;
		bool round_nonzero = false;
		for (; pos < len && StringUtil::CharacterIsDigit(buf[pos]); pos++, mult /= 10) {
			if (mult > 0) {
				micros += (buf[pos] - '0') * mult;
			} else if (round_digit < 0) {
				round_digit = buf[pos] - '0';
			} else if (buf[pos] != '0') {
				round_nonzero = true;
			}
		}
		// round half to even, so that a tie does not always round up
		if (round_digit >= 5 && (round_digit > 5 || round_nonzero || micros % 2 != 0)) {
			micros++;
		}
		if (nanos) {
			*nanos = UnsafeNumericCast<int32_t>(micros % Interval::NANOS_PER_MICRO);
			micros /= Interval::NANOS_PER_MICRO;
		}
	}

	if (strict && !OnlySpaceRemains(buf, len, pos)) {
		return false;
	}

	// a negative interval accumulates below zero, so its minimum fits
	int64_t time_micros;
	auto sub_hour_micros = Time::FromTime(0, min, sec, micros).value;
	if (negative) {
		if (!TryMultiplyOperator::Operation(hour, -Interval::MICROS_PER_HOUR, time_micros) ||
		    !TrySubtractOperator::Operation(time_micros, sub_hour_micros, time_micros)) {
			return false;
		}
	} else if (!TryMultiplyOperator::Operation(hour, Interval::MICROS_PER_HOUR, time_micros) ||
	           !TryAddOperator::Operation(time_micros, sub_hour_micros, time_micros)) {
		return false;
	}
	result = dtime_t(time_micros);
	return true;
}

bool Time::TryConvertInterval(const char *buf, idx_t len, idx_t &pos, dtime_t &result, bool strict,
                              optional_ptr<int32_t> nanos, bool negative) {
	return Time::TryConvertInternal(buf, len, pos, result, strict, nanos, negative);
}

bool Time::TryConvertTime(const char *buf, idx_t len, idx_t &pos, dtime_t &result, bool strict,
                          optional_ptr<int32_t> nanos) {
	if (!Time::TryConvertInternal(buf, strict ? len : FieldsEnd(buf, len), pos, result, strict, nanos)) {
		if (!strict) {
			// last chance, check if we can parse as timestamp
			timestamp_t timestamp;
			bool has_offset;
			string_t zone(nullptr, 0);
			if (Timestamp::TryConvertTimestampTZ(buf, len, timestamp, false, has_offset, zone, nanos, false, &result) ==
			    TimestampCastResult::SUCCESS) {
				const auto zone_check = TimeZoneNames::Check();
				return timestamp.IsFinite() && (zone.GetSize() == 0 || !zone_check ||
				                                zone_check(std::string_view(zone.GetData(), zone.GetSize())));
			}
		}
		return false;
	}
	if (!TryParseMeridiem(buf, len, pos, result)) {
		return false;
	}
	// a TIME drops a UTC offset, as the TIMESTAMP cast does; a strict parse has already rejected one
	const auto suffix = pos;
	int32_t offset;
	bool has_offset;
	if (!TryParseOffsetSuffix(buf, len, pos, offset, has_offset)) {
		pos = suffix;
		if (!TrySkipZoneName(buf, len, pos)) {
			return false;
		}
	}
	return result.value <= Interval::MICROS_PER_DAY;
}

bool Time::TryConvertTimeTZ(const char *buf, idx_t len, idx_t &pos, dtime_tz_t &result, bool &has_offset, bool strict,
                            optional_ptr<int32_t> nanos) {
	dtime_t time_part;
	has_offset = false;
	if (!Time::TryConvertInternal(buf, FieldsEnd(buf, len), pos, time_part, false, nanos)) {
		if (!strict) {
			// last chance, check if we can parse as timestamp
			timestamp_t local;
			timestamp_t instant;
			string_t zone(nullptr, 0);
			dtime_t time_of_day;
			if (Timestamp::TryConvertTimestampTZ(buf, len, local, false, has_offset, zone, nanos, false,
			                                     &time_of_day) == TimestampCastResult::SUCCESS &&
			    Timestamp::TryConvertTimestamp(buf, len, instant, true, nanos) == TimestampCastResult::SUCCESS) {
				if (!local.IsFinite()) {
					return false;
				}
				const auto offset = (local.value - instant.value) / Interval::MICROS_PER_SEC;
				result = dtime_tz_t(time_of_day, UnsafeNumericCast<int32_t>(offset));
				return true;
			}
		}
		return false;
	}

	//	Interval parsing accepts larger hour counts, but we must limit ourselves to <= 24:00:00
	if (time_part.value > Interval::MICROS_PER_DAY) {
		return false;
	}

	if (!TryParseMeridiem(buf, len, pos, time_part)) {
		return false;
	}

	int32_t offset;
	if (!TryParseOffsetSuffix(buf, len, pos, offset, has_offset)) {
		return false;
	}

	result = dtime_tz_t(time_part, offset);

	return true;
}

dtime_t Time::NormalizeTimeTZ(dtime_tz_t timetz) {
	date_t date(0);
	return Interval::Add(timetz.time(), {0, 0, -timetz.offset() * Interval::MICROS_PER_SEC}, date);
}

string Time::ConversionError(const string &str) {
	return StringUtil::Format("time field value out of range: \"%s\", "
	                          "expected format is ([YYYY-MM-DD ]HH:MM:SS[.MS])",
	                          str);
}

string Time::ConversionError(string_t str) {
	return Time::ConversionError(str.GetString());
}

dtime_t Time::FromCString(const char *buf, idx_t len, bool strict, optional_ptr<int32_t> nanos) {
	dtime_t result;
	idx_t pos;
	if (!Time::TryConvertTime(buf, len, pos, result, strict, nanos)) {
		throw ConversionException(ConversionError(string(buf, len)));
	}
	return result;
}

dtime_t Time::FromString(const string &str, bool strict, optional_ptr<int32_t> nanos) {
	return Time::FromCString(str.c_str(), str.size(), strict, nanos);
}

string Time::ToString(dtime_t time) {
	char buffer[TimeToStringCast::MAX_LENGTH];
	return string(buffer, TimeToStringCast::Write(time, buffer));
}

idx_t Time::WriteUTCOffset(int32_t offset_secs, bool seconds, char *data) {
	if (!seconds) {
		offset_secs -= offset_secs % Interval::SECS_PER_MINUTE;
	}
	const bool negative = offset_secs < 0;
	const int32_t magnitude = negative ? -offset_secs : offset_secs;
	const int32_t minutes = magnitude % Interval::SECS_PER_HOUR / Interval::SECS_PER_MINUTE;
	const int32_t secs = magnitude % Interval::SECS_PER_MINUTE;
	idx_t length = 0;
	data[length++] = negative ? '-' : '+';
	TimeToStringCast::FormatTwoDigits(data + length, magnitude / Interval::SECS_PER_HOUR);
	length += 2;
	if (minutes || secs) {
		data[length++] = ':';
		TimeToStringCast::FormatTwoDigits(data + length, minutes);
		length += 2;
	}
	if (secs) {
		data[length++] = ':';
		TimeToStringCast::FormatTwoDigits(data + length, secs);
		length += 2;
	}
	return length;
}

string Time::ToUTCOffset(int hour_offset, int minute_offset, int second_offset) {
	char buffer[UTC_OFFSET_MAX_LENGTH];
	const auto offset_secs =
	    (hour_offset * Interval::MINS_PER_HOUR + minute_offset) * Interval::SECS_PER_MINUTE + second_offset;
	return string(buffer, WriteUTCOffset(offset_secs, true, buffer));
}

dtime_t Time::FromTime(int32_t hour, int32_t minute, int32_t second, int32_t microseconds) {
	int64_t result;
	result = hour;                                             // hours
	result = result * Interval::MINS_PER_HOUR + minute;        // hours -> minutes
	result = result * Interval::SECS_PER_MINUTE + second;      // minutes -> seconds
	result = result * Interval::MICROS_PER_SEC + microseconds; // seconds -> microseconds
	return dtime_t(result);
}

int64_t Time::ToNanoTime(int32_t hour, int32_t minute, int32_t second, int32_t nanoseconds) {
	int64_t result;
	result = hour;                                           // hours
	result = result * Interval::MINS_PER_HOUR + minute;      // hours -> minutes
	result = result * Interval::SECS_PER_MINUTE + second;    // minutes -> seconds
	result = result * Interval::NANOS_PER_SEC + nanoseconds; // seconds -> nanoseconds
	return result;
}

void Time::ThrowOutsideDay(const char *source, int64_t value) {
	throw InvalidInputException("%s time %lld is outside of a day", source, value);
}

bool Time::IsValidTime(int32_t hour, int32_t minute, int32_t second, int32_t microseconds) {
	if (hour < 0 || hour >= 24) {
		return (hour == 24) && (minute == 0) && (second == 0) && (microseconds == 0);
	}
	if (minute < 0 || minute >= 60) {
		return false;
	}
	if (second < 0 || second > 60) {
		return false;
	}
	if (microseconds < 0 || microseconds > 1000000) {
		return false;
	}
	// a leap second (or a full second of microseconds) is allowed, as long as the time does not exceed 24:00:00
	const int64_t total_micros =
	    ((int64_t(hour) * 60 + minute) * 60 + second) * Interval::MICROS_PER_SEC + microseconds;
	if (total_micros > Interval::MICROS_PER_DAY) {
		return false;
	}
	return true;
}

void Time::Convert(dtime_t dtime, int32_t &hour, int32_t &min, int32_t &sec, int32_t &micros) {
	int64_t time = dtime.value;
	hour = int32_t(time / Interval::MICROS_PER_HOUR);
	time -= int64_t(hour) * Interval::MICROS_PER_HOUR;
	min = int32_t(time / Interval::MICROS_PER_MINUTE);
	time -= int64_t(min) * Interval::MICROS_PER_MINUTE;
	sec = int32_t(time / Interval::MICROS_PER_SEC);
	time -= int64_t(sec) * Interval::MICROS_PER_SEC;
	micros = int32_t(time);
	D_ASSERT(Time::IsValidTime(hour, min, sec, micros));
}

dtime_t Time::FromTimeMs(int64_t time_ms) {
	int64_t result;
	if (!TryMultiplyOperator::Operation(time_ms, Interval::MICROS_PER_MSEC, result)) {
		throw ConversionException("Could not convert Time(MS) to Time(US)");
	}
	return dtime_t(result);
}

dtime_t Time::FromTimeNs(int64_t time_ns) {
	return dtime_t(time_ns / Interval::NANOS_PER_MICRO);
}

} // namespace duckdb

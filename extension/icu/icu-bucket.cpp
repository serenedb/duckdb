////////////////////////////////////////////////////////////////////////////////
/// DISCLAIMER
///
/// Copyright 2026 SereneDB GmbH, Berlin, Germany
///
/// Licensed under the Apache License, Version 2.0 (the "License");
/// you may not use this file except in compliance with the License.
/// You may obtain a copy of the License at
///
///     http://www.apache.org/licenses/LICENSE-2.0
///
/// Unless required by applicable law or agreed to in writing, software
/// distributed under the License is distributed on an "AS IS" BASIS,
/// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
/// See the License for the specific language governing permissions and
/// limitations under the License.
///
/// Copyright holder is SereneDB GmbH, Berlin, Germany
////////////////////////////////////////////////////////////////////////////////

#include "include/icu-bucket.hpp"

#include "duckdb/common/operator/add.hpp"
#include "duckdb/common/operator/date_trunc_operators.hpp"
#include "duckdb/common/operator/multiply.hpp"
#include "duckdb/common/optional.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/function/scalar/date_bucket_rewrite.hpp"
#include "duckdb/function/scalar/date_functions.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"
#include "include/icu-constant-args.hpp"
#include "include/icu-datefunc.hpp"
#include "include/icu-datepart-lut.hpp"
#include "include/icu-datetrunc-lut.hpp"
#include "include/icu-helpers.hpp"
#include "include/icu-origin-day.hpp"
#include "include/icu-timebucket-fast.hpp"
#include "include/icu-zone-lut.hpp"

#include <numeric>
#include <string_view>

namespace duckdb {

namespace {

struct ICUBucket : public ICUDateFunc {
	struct BucketSpec {
		enum class Kind : uint8_t { INSTANT, LOCAL_DAY, LOCAL_MONTH };
		Kind kind = Kind::INSTANT;
		DatePartSpecifier part = DatePartSpecifier::HOUR;
		int64_t width = 1;
		int64_t anchor = 0;
		bool origin_days = false;

		int64_t OriginDay() const {
			return kind == Kind::LOCAL_MONTH ? DateTrunc::MonthIndexStartDays(anchor) : anchor;
		}
	};

	static constexpr std::string_view TIME_BUCKET_DAY = "time_bucket_day";
	static constexpr std::string_view TIME_BUCKET_MONTH = "time_bucket_month";

	static bool TryParseBucketPart(std::string_view name, BucketSpec &spec) {
		if (name == TIME_BUCKET_DAY || name == TIME_BUCKET_MONTH) {
			const auto part = name == TIME_BUCKET_DAY ? DatePartSpecifier::DAY : DatePartSpecifier::MONTH;
			TryGetBucketSpec(part, spec);
			spec.origin_days = true;
			return true;
		}
		return TryGetBucketSpec(GetDatePartSpecifier(name), spec);
	}

	static bool TryGetBucketSpec(DatePartSpecifier part, BucketSpec &spec) {
		spec = BucketSpec();
		spec.part = part;
		DateTruncUnit unit;
		if (!DateTrunc::TryGetUnit(part, unit)) {
			return false;
		}
		switch (unit.unit) {
		case DateTruncUnit::Unit::MICROS:
			spec.kind = BucketSpec::Kind::INSTANT;
			break;
		case DateTruncUnit::Unit::DAYS:
			spec.kind = BucketSpec::Kind::LOCAL_DAY;
			break;
		case DateTruncUnit::Unit::MONTHS:
			spec.kind = BucketSpec::Kind::LOCAL_MONTH;
			break;
		}
		spec.width = unit.width;
		spec.anchor = unit.anchor;
		return true;
	}

	[[noreturn]] static void ThrowBucketRange() {
		throw InvalidInputException("Time zone bucket outside the supported range: the statistics of the input may be "
		                            "corrupt (PRAGMA disable_optimizer to disable optimizations that rely on them)");
	}

	[[gnu::always_inline]] static inline int64_t FixUpHour(const ZoneDay &entry, int64_t hour) {
		if (entry.transition == ZoneLUT::NO_TRANSITION) {
			return hour;
		}
		const int64_t duplicated = int64_t(entry.before - entry.after) * Interval::MICROS_PER_SEC;
		if (duplicated > 0 && hour >= entry.transition - duplicated && hour < entry.transition) {
			return hour + duplicated;
		}
		return hour;
	}

	[[gnu::always_inline]] static inline int64_t LocalDay(const ZoneLUT &lut, int64_t micros) {
		int64_t day = 0;
		int64_t offset = 0;
		if (!lut.TryInstantDay(micros, day, offset)) {
			ThrowBucketRange();
		}
		return DateTrunc::FloorDiv(micros + offset, Interval::MICROS_PER_DAY);
	}

	[[gnu::always_inline]] static inline int64_t OriginDay(const ZoneLUT &lut, int64_t micros) {
		int64_t day = 0;
		if (!ICUOriginDay::TryOriginDay(lut, micros, day)) {
			ThrowBucketRange();
		}
		return day;
	}

	[[gnu::always_inline]] static inline int64_t HourWithTransitions(const ZoneLUT &lut, int64_t micros) {
		const auto hour = DateTrunc::FloorDiv(micros, Interval::MICROS_PER_HOUR) * Interval::MICROS_PER_HOUR;
		const auto day = DateTrunc::FloorDiv(micros, Interval::MICROS_PER_DAY) - DateTruncTable::FIRST_DAY;
		if (day < 0 || day + 1 >= DateTruncTable::DAY_COUNT) {
			ThrowBucketRange();
		}
		const auto value = FixUpHour(lut.InstantEntry(day), hour);
		return value == hour ? FixUpHour(lut.InstantEntry(day + 1), hour) : value;
	}

	static bool HourNeedsTransitions(const ZoneLUT &lut, const BucketSpec &spec) {
		return spec.kind == BucketSpec::Kind::INSTANT && spec.part == DatePartSpecifier::HOUR && !lut.HasFixedOffset();
	}

	template <class FUNC>
	static void DispatchBucket(const ZoneLUT &lut, const BucketSpec &spec, FUNC &&func) {
		const auto width = spec.width;
		const auto anchor = spec.anchor;
		switch (spec.kind) {
		case BucketSpec::Kind::INSTANT:
			if (HourNeedsTransitions(lut, spec)) {
				func([&](int64_t micros) {
					return DateTrunc::FloorDiv(HourWithTransitions(lut, micros) - anchor, width);
				});
			} else {
				func([&](int64_t micros) { return DateTrunc::FloorDiv(micros - anchor, width); });
			}
			break;
		case BucketSpec::Kind::LOCAL_DAY:
			if (spec.origin_days) {
				func([&](int64_t micros) { return DateTrunc::FloorDiv(OriginDay(lut, micros) - anchor, width); });
			} else {
				func([&](int64_t micros) { return DateTrunc::FloorDiv(LocalDay(lut, micros) - anchor, width); });
			}
			break;
		default:
			if (spec.origin_days) {
				func([&](int64_t micros) {
					return DateTrunc::FloorDiv(DateTrunc::MonthIndex(OriginDay(lut, micros)) - anchor, width);
				});
			} else {
				func([&](int64_t micros) {
					return DateTrunc::FloorDiv(DateTrunc::MonthIndex(LocalDay(lut, micros)) - anchor, width);
				});
			}
			break;
		}
	}

	static int64_t BucketOf(const ZoneLUT &lut, const BucketSpec &spec, int64_t micros) {
		int64_t result = 0;
		DispatchBucket(lut, spec, [&](auto bucket) { result = bucket(micros); });
		return result;
	}

	static timestamp_tz_t UnbucketOf(const BindData &info, const BucketSpec &spec, int64_t bucket,
	                                 CalendarPtr &calendar) {
		const auto &lut = *info.lut;
		int64_t value = 0;
		if (!TryMultiplyOperator::Operation(bucket, spec.width, value) ||
		    !TryAddOperator::Operation(value, spec.anchor, value)) {
			throw OutOfRangeException("Time zone bucket %lld of width %lld is out of range", bucket, spec.width);
		}
		int64_t day = 0;
		switch (spec.kind) {
		case BucketSpec::Kind::INSTANT:
			return timestamp_tz_t(value);
		case BucketSpec::Kind::LOCAL_DAY:
			day = value;
			break;
		default:
			day = DateTrunc::MonthIndexStartDays(value);
			break;
		}
		int64_t representative = 0;
		if (!lut.TryResolveDay(day - DateTruncTable::FIRST_DAY,
		                       day * Interval::MICROS_PER_DAY + Interval::MICROS_PER_DAY / 2, representative)) {
			ThrowBucketRange();
		}
		if (spec.origin_days) {
			return timestamp_tz_t(representative);
		}
		return ICUDateTruncLUT::Truncate(info, calendar, spec.part, timestamp_tz_t(representative));
	}

	static int64_t BucketFirstDay(const ZoneLUT &lut, const BucketSpec &spec) {
		switch (spec.kind) {
		case BucketSpec::Kind::INSTANT:
			if (spec.part == DatePartSpecifier::HOUR) {
				return lut.HourBucketFirstDay();
			}
			if (spec.part == DatePartSpecifier::MINUTE) {
				return lut.MinuteBucketFirstDay();
			}
			return lut.HasFixedOffset() && lut.FixedOffset() % Interval::MICROS_PER_SEC != 0 ? DateTruncTable::DAY_COUNT
			                                                                                 : 0;
		default:
			return lut.DayBucketFirstDay();
		}
	}

	static int64_t ConstantArgument(Vector &arg, const char *what) {
		int64_t value = 0;
		if (!ICUConstantArgs::TryGet(arg, value)) {
			throw InvalidInputException("Time zone bucket functions need a constant %s", what);
		}
		return value;
	}

	static BucketSpec GetBucketSpec(DataChunk &args) {
		std::string_view part_name;
		if (!ICUConstantArgs::TryGetView(args.data[0], part_name)) {
			throw InvalidInputException("Time zone bucket functions need a constant part");
		}
		BucketSpec spec;
		if (!TryParseBucketPart(part_name, spec)) {
			throw InvalidInputException("Time zone bucket functions do not support this part");
		}
		if (args.ColumnCount() == 4) {
			spec.width = ConstantArgument(args.data[2], "width");
			spec.anchor = ConstantArgument(args.data[3], "anchor");
			if (spec.width <= 0) {
				throw InvalidInputException("Time zone bucket width must be positive");
			}
		}
		return spec;
	}

	static bool Zoned(const Expression &input) {
		const auto id = input.GetReturnType().id();
		return id == LogicalTypeId::TIMESTAMP_TZ || id == LogicalTypeId::TIMESTAMP_TZ_NS;
	}

	static optional_ptr<const BindData> ZonedBindData(const BoundFunctionExpression &expr, idx_t input_index,
	                                                  idx_t min_children, idx_t max_children) {
		auto &children = expr.GetChildren();
		if (children.size() < min_children || children.size() > max_children || !Zoned(*children[input_index]) ||
		    !expr.BindInfo()) {
			return nullptr;
		}
		auto &info = expr.BindInfo()->Cast<BindData>();
		if (!info.lut || !info.lut->IsValid()) {
			return nullptr;
		}
		return &info;
	}

	static const BindData &GetBucketBindData(ExpressionState &state) {
		auto &info = state.expr.Cast<BoundFunctionExpression>().BindInfo()->Cast<BindData>();
		if (!info.lut || !info.lut->IsValid()) {
			throw InvalidInputException("Time zone bucket functions need a Gregorian calendar");
		}
		return info;
	}

	template <class T>
	static void BucketFunction(DataChunk &args, ExpressionState &state, Vector &result) {
		const auto &info = GetBucketBindData(state);
		const auto spec = GetBucketSpec(args);
		const auto &lut = *info.lut;
		DispatchBucket(lut, spec, [&](auto bucket) {
			UnaryExecutor::Execute<T, int64_t>(args.data[1], result, args.size(), [&](T input) {
				return bucket(TruncCast<T, timestamp_tz_t>(input).value);
			});
		});
	}

	static void UnbucketFunction(DataChunk &args, ExpressionState &state, Vector &result) {
		const auto &info = GetBucketBindData(state);
		const auto spec = GetBucketSpec(args);
		CalendarPtr calendar;
		UnaryExecutor::Execute<int64_t, timestamp_tz_t>(args.data[1], result, args.size(), [&](int64_t bucket) {
			return UnbucketOf(info, spec, bucket, calendar);
		});
	}

	static void AddBucketFunctions(ScalarFunctionSet &set, const LogicalType &input, const LogicalType &output,
	                               scalar_function_t function) {
		set.AddFunction(ScalarFunction(set.name, {LogicalType::VARCHAR, input}, output, function, Bind));
		set.AddFunction(ScalarFunction(
		    set.name, {LogicalType::VARCHAR, input, LogicalType::BIGINT, LogicalType::BIGINT}, output, function, Bind));
	}

	static ScalarFunctionSet GetBucketFunctions() {
		ScalarFunctionSet set("__internal_icu_date_trunc_bucket");
		AddBucketFunctions(set, LogicalType::TIMESTAMP_TZ, LogicalType::BIGINT, BucketFunction<timestamp_tz_t>);
		AddBucketFunctions(set, LogicalType::TIMESTAMP_TZ_NS, LogicalType::BIGINT, BucketFunction<timestamp_tz_ns_t>);
		set.SetFallible();
		set.SetStability(FunctionStability::CONSISTENT_WITHIN_SETTINGS);
		return set;
	}

	static ScalarFunctionSet GetUnbucketFunctions() {
		ScalarFunctionSet set("__internal_icu_date_trunc_unbucket");
		AddBucketFunctions(set, LogicalType::BIGINT, LogicalType::TIMESTAMP_TZ, UnbucketFunction);
		set.SetFallible();
		set.SetStability(FunctionStability::CONSISTENT_WITHIN_SETTINGS);
		return set;
	}

	static ScalarFunction GetBucketFunction(LogicalTypeId input, bool bounded) {
		return BucketOverload(GetBucketFunctions(), 1, input, bounded ? 4 : 2);
	}

	static ScalarFunction GetUnbucketFunction(bool bounded) {
		return BucketOverload(GetUnbucketFunctions(), 1, LogicalTypeId::BIGINT, bounded ? 4 : 2);
	}

	class Rewrite : public BucketRewrite {
	public:
		Rewrite(BucketSpec spec_p, const BindData &info_p, Value part_p)
		    : spec(spec_p), info(make_uniq<BindData>(info_p)), part(std::move(part_p)) {
		}

		idx_t InputIndex() const override {
			return 1;
		}
		BucketGrid Grid() const override {
			BucketGrid grid;
			grid.family = BucketGrid::Family::ZONED;
			grid.variant = static_cast<uint8_t>(spec.kind);
			grid.width = spec.width;
			grid.anchor = spec.anchor;
			grid.origin_days = spec.origin_days;
			grid.fixed_offset = info->lut && info->lut->HasFixedOffset();
			grid.identity = info->tz_setting;
			return grid;
		}
		bool Contains(const BucketGrid &finer) const override {
			if (finer.family != BucketGrid::Family::ZONED || spec.origin_days != finer.origin_days ||
			    info->tz_setting != finer.identity) {
				return false;
			}
			const auto fine_kind = static_cast<BucketSpec::Kind>(finer.variant);
			switch (spec.kind) {
			case BucketSpec::Kind::INSTANT:
				return fine_kind == BucketSpec::Kind::INSTANT && info->lut && info->lut->HasFixedOffset() &&
				       Grid().Nests(finer);
			case BucketSpec::Kind::LOCAL_DAY:
				if (fine_kind == BucketSpec::Kind::LOCAL_DAY) {
					return Grid().Nests(finer);
				}
				return fine_kind == BucketSpec::Kind::INSTANT;
			default:
				if (fine_kind == BucketSpec::Kind::LOCAL_MONTH) {
					return Grid().Nests(finer);
				}
				return fine_kind == BucketSpec::Kind::INSTANT ||
				       (fine_kind == BucketSpec::Kind::LOCAL_DAY && finer.width == 1);
			}
		}
		int64_t GranularityMicros() const override {
			if (spec.kind != BucketSpec::Kind::INSTANT) {
				return Interval::MICROS_PER_DAY;
			}
			return std::gcd(spec.width, spec.anchor);
		}
		unique_ptr<BucketRewrite> TryTimeOfDay(ClientContext &context, Expression &input) const override {
			Value session_zone;
			if (!context.TryGetCurrentSetting("TimeZone", session_zone) || session_zone.IsNull() ||
			    session_zone.ToString() != info->tz_setting || !info->lut) {
				return nullptr;
			}
			if (spec.kind != BucketSpec::Kind::INSTANT || BucketFirstDay(*info->lut, spec) != 0 ||
			    !TimeOfDayGrid(spec.width, spec.anchor)) {
				return nullptr;
			}
			return ZonedTimeOfDay(context, *info, input.GetReturnType().id(), spec.width, Value(), &input);
		}
		void RequireYearSpanBelow(int64_t years) {
			max_year_span = years;
		}
		bool TryBucketRange(const BaseStatistics &stats, int64_t &min_bucket, int64_t &max_bucket) const override {
			int64_t min_micros = 0;
			int64_t max_micros = 0;
			bool zoned = false;
			if (!TryGetMicrosRange(stats, min_micros, max_micros, zoned)) {
				return false;
			}
			if (!zoned) {
				min_micros -= Interval::MICROS_PER_DAY;
				max_micros += Interval::MICROS_PER_DAY;
			}
			const timestamp_tz_t min(min_micros);
			const timestamp_tz_t max(max_micros);
			if (max_year_span && DateTrunc::ToYearDay(DateTrunc::ToDays(timestamp_t(max.value))).year -
			                             DateTrunc::ToYearDay(DateTrunc::ToDays(timestamp_t(min.value))).year >=
			                         max_year_span - 1) {
				return false;
			}
			const auto &lut = *info->lut;
			const auto first_day = MaxValue<int64_t>(BucketFirstDay(lut, spec), 1);
			const auto min_day = DateTrunc::FloorDiv(min.value, Interval::MICROS_PER_DAY) - DateTruncTable::FIRST_DAY;
			const auto max_day = DateTrunc::FloorDiv(max.value, Interval::MICROS_PER_DAY) - DateTruncTable::FIRST_DAY;
			if (min_day < first_day || max_day + 1 >= DateTruncTable::DAY_COUNT) {
				return false;
			}
			min_bucket = BucketOf(lut, spec, min.value);
			max_bucket = BucketOf(lut, spec, max.value);
			if (!spec.origin_days) {
				return true;
			}
			const auto lo_day = min_day + DateTruncTable::FIRST_DAY - 1;
			const auto hi_day = max_day + DateTruncTable::FIRST_DAY + 1;
			const auto start = min_bucket * spec.width + spec.anchor;
			const auto start_day =
			    spec.kind == BucketSpec::Kind::LOCAL_MONTH ? DateTrunc::MonthIndexStartDays(start) : start;
			return lut.OriginDaysSupported(spec.OriginDay(), MinValue(start_day, lo_day), hi_day);
		}
		unique_ptr<Expression> Bucket(unique_ptr<Expression> input) const override {
			const auto input_type = input->GetReturnType().id();
			return MakeCall(GetBucketFunction(input_type, HasExplicitBounds()), std::move(input));
		}
		unique_ptr<Expression> Unbucket(unique_ptr<Expression> bucket) const override {
			return MakeCall(GetUnbucketFunction(HasExplicitBounds()), std::move(bucket));
		}

	protected:
		bool HasExplicitBounds() const {
			BucketSpec base;
			return !TryGetBucketSpec(spec.part, base) || base.width != spec.width || base.anchor != spec.anchor;
		}

		unique_ptr<Expression> MakeCall(const ScalarFunction &function, unique_ptr<Expression> input) const {
			vector<unique_ptr<Expression>> arguments;
			arguments.push_back(make_uniq<BoundConstantExpression>(part));
			arguments.push_back(std::move(input));
			if (HasExplicitBounds()) {
				arguments.push_back(make_uniq<BoundConstantExpression>(Value::BIGINT(spec.width)));
				arguments.push_back(make_uniq<BoundConstantExpression>(Value::BIGINT(spec.anchor)));
			}
			return MakeBucketCall(function, std::move(arguments), make_uniq<BindData>(*info));
		}

		BucketSpec spec;
		unique_ptr<BindData> info;
		Value part;
		int64_t max_year_span = 0;
	};

	class DateCastRewrite : public Rewrite {
	public:
		DateCastRewrite(ClientContext &context_p, BucketSpec spec_p, const BindData &info_p)
		    : Rewrite(spec_p, info_p, Value("day")), context(context_p) {
		}

		idx_t InputIndex() const override {
			return 0;
		}
		unique_ptr<Expression> Unbucket(unique_ptr<Expression> bucket) const override {
			return BoundCastExpression::AddCastToType(context, Rewrite::Unbucket(std::move(bucket)), LogicalType::DATE);
		}

	private:
		ClientContext &context;
	};

	template <class T, class LOCAL, class ZONED>
	static void ExecuteLocal(Vector &input, Vector &result, idx_t count, const BindData &info, LOCAL &&local_row,
	                         ZONED &&zoned_row) {
		const auto &lut = *info.lut;
		CalendarPtr calendar;
		UnaryExecutor::Execute<T, int64_t>(input, result, count, [&](T value) -> optional<int64_t> {
			if (!value.IsFinite()) {
				return nullopt;
			}
			const auto micros = TruncCast<T, timestamp_tz_t>(value);
			ICUDatePartLUT::LocalTime local;
			if (ICUDatePartLUT::TryLocalTime(lut, micros, local)) {
				return local_row(local);
			}
			if (!calendar) {
				calendar = info.calendar->Copy();
			}
			return zoned_row(calendar.get(), micros);
		});
	}

	template <class T>
	static void CyclicFunction(DataChunk &args, ExpressionState &state, Vector &result) {
		const auto &info = GetBucketBindData(state);
		std::string_view part;
		if (!ICUConstantArgs::TryGetView(args.data[0], part)) {
			throw InvalidInputException("Time zone cyclic buckets need a constant part");
		}
		const bool month = part == "month";
		if (!month && part != "dow") {
			throw InvalidInputException("Time zone cyclic buckets support month and dow");
		}
		ExecuteLocal<T>(
		    args.data[1], result, args.size(), info,
		    [&](const ICUDatePartLUT::LocalTime &local) {
			    return month ? ICUDatePartLUT::LocalMonth(local) : ICUDatePartLUT::LocalDayOfWeek(local);
		    },
		    [&](Calendar *calendar, timestamp_tz_t input) {
			    SetTime(calendar, input);
			    return month ? int64_t(ExtractField(calendar, CAL_MONTH)) + 1
			                 : int64_t(ExtractField(calendar, CAL_DAY_OF_WEEK)) - 1;
		    });
	}

	template <class T>
	static void TimeOfDayFunction(DataChunk &args, ExpressionState &state, Vector &result) {
		const auto &info = GetBucketBindData(state);
		const auto width = ConstantArgument(args.data[1], "width");
		if (width <= 0) {
			throw InvalidInputException("Time of day bucket width must be positive");
		}
		ExecuteLocal<T>(
		    args.data[0], result, args.size(), info,
		    [&](const ICUDatePartLUT::LocalTime &local) { return local.time_of_day / width; },
		    [&](Calendar *calendar, timestamp_tz_t input) {
			    const auto micros = SetTime(calendar, input);
			    const int64_t millis = ExtractField(calendar, CAL_MILLISECONDS_IN_DAY);
			    return (millis * Interval::MICROS_PER_MSEC + int64_t(micros)) / width;
		    });
	}

	static ScalarFunctionSet GetTimeOfDayFunctions() {
		ScalarFunctionSet set("__internal_icu_time_of_day_bucket");
		set.AddFunction(ScalarFunction(set.name, {LogicalType::TIMESTAMP_TZ, LogicalType::BIGINT}, LogicalType::BIGINT,
		                               TimeOfDayFunction<timestamp_tz_t>, Bind));
		set.AddFunction(ScalarFunction(set.name, {LogicalType::TIMESTAMP_TZ_NS, LogicalType::BIGINT},
		                               LogicalType::BIGINT, TimeOfDayFunction<timestamp_tz_ns_t>, Bind));
		set.SetFallible();
		set.SetStability(FunctionStability::CONSISTENT_WITHIN_SETTINGS);
		return set;
	}

	static unique_ptr<BucketRewrite> ZonedTimeOfDay(ClientContext &context, const BindData &info,
	                                                LogicalTypeId input_type, int64_t width, const Value &format,
	                                                optional_ptr<Expression> input) {
		return TimeOfDayRewrite(context, BucketOverload(GetTimeOfDayFunctions(), 0, input_type, 2),
		                        make_uniq<BindData>(info), 0, width, format, input);
	}

	static ScalarFunctionSet GetCyclicFunctions() {
		ScalarFunctionSet set("__internal_icu_cyclic_bucket");
		set.AddFunction(ScalarFunction(set.name, {LogicalType::VARCHAR, LogicalType::TIMESTAMP_TZ}, LogicalType::BIGINT,
		                               CyclicFunction<timestamp_tz_t>, Bind));
		set.AddFunction(ScalarFunction(set.name, {LogicalType::VARCHAR, LogicalType::TIMESTAMP_TZ_NS},
		                               LogicalType::BIGINT, CyclicFunction<timestamp_tz_ns_t>, Bind));
		set.SetFallible();
		set.SetStability(FunctionStability::CONSISTENT_WITHIN_SETTINGS);
		return set;
	}

	class CyclicRewrite : public CyclicBucketRewrite {
	public:
		CyclicRewrite(const BindData &info_p, std::string_view part_p, ScalarFunction unbucket, int64_t lo, int64_t hi)
		    : CyclicBucketRewrite(std::move(unbucket), lo, hi), info(make_uniq<BindData>(info_p)), part(part_p) {
		}

		unique_ptr<Expression> Bucket(unique_ptr<Expression> input) const override {
			const auto function = BucketOverload(GetCyclicFunctions(), 1, input->GetReturnType().id(), 2);
			vector<unique_ptr<Expression>> arguments;
			arguments.push_back(make_uniq<BoundConstantExpression>(Value(part)));
			arguments.push_back(std::move(input));
			return MakeBucketCall(function, std::move(arguments), make_uniq<BindData>(*info));
		}

	private:
		unique_ptr<BindData> info;
		string part;
	};

	static unique_ptr<BucketRewrite> NameRewrite(const BoundFunctionExpression &expr, std::string_view part,
	                                             ScalarFunction unbucket, int64_t lo, int64_t hi) {
		auto info = ZonedBindData(expr, 0, 1, 1);
		if (!info) {
			return nullptr;
		}
		return make_uniq<CyclicRewrite>(*info, part, std::move(unbucket), lo, hi);
	}

	static std::string_view PartName(const BucketSpec &spec) {
		if (spec.origin_days) {
			return spec.kind == BucketSpec::Kind::LOCAL_MONTH ? TIME_BUCKET_MONTH : TIME_BUCKET_DAY;
		}
		return DateTruncPartName(spec.part);
	}

	static unique_ptr<BucketRewrite> StrfTimeRewrite(ClientContext &context, const BoundFunctionExpression &expr) {
		auto &children = expr.GetChildren();
		auto info = ZonedBindData(expr, 0, 2, 2);
		if (!info || children[1]->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
			return nullptr;
		}
		const auto &format_value = children[1]->Cast<BoundConstantExpression>().GetValue();
		if (format_value.IsNull() || format_value.type().id() != LogicalTypeId::VARCHAR) {
			return nullptr;
		}
		DatePartSpecifier part;
		BucketSpec spec;
		bool two_digit_year = false;
		if (!TryGetStrfTimeGranularity(StringValue::Get(format_value), false, part, two_digit_year) ||
		    !TryGetBucketSpec(part, spec)) {
			int64_t width = 0;
			if (!TryGetTimeOfDayWidth(StringValue::Get(format_value), width)) {
				return nullptr;
			}
			return ZonedTimeOfDay(context, *info, children[0]->GetReturnType().id(), width, format_value, nullptr);
		}
		auto inner = make_uniq<Rewrite>(spec, *info, Value(DateTruncPartName(part)));
		if (two_digit_year) {
			inner->RequireYearSpanBelow(100);
		}
		return MicrosFunctionBucketRewrite(context, std::move(inner), expr, 0);
	}

	static unique_ptr<BucketRewrite> LastDayRewrite(ClientContext &context, const BoundFunctionExpression &expr) {
		auto info = ZonedBindData(expr, 0, 1, 1);
		if (!info) {
			return nullptr;
		}
		BucketSpec spec;
		TryGetBucketSpec(DatePartSpecifier::MONTH, spec);
		auto inner = make_uniq<Rewrite>(spec, *info, Value("month"));
		return MicrosFunctionBucketRewrite(context, std::move(inner), expr, 0);
	}

	static unique_ptr<BucketRewrite> DateTruncRewrite(ClientContext &context, const BoundFunctionExpression &expr) {
		auto &children = expr.GetChildren();
		auto info = ZonedBindData(expr, 1, 2, 2);
		if (!info || children[0]->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
			return nullptr;
		}
		const auto &part = children[0]->Cast<BoundConstantExpression>().GetValue();
		DatePartSpecifier specifier;
		BucketSpec spec;
		if (part.IsNull() || !TryGetDatePartSpecifier(StringValue::Get(part), specifier) ||
		    !TryGetBucketSpec(specifier, spec)) {
			return nullptr;
		}
		return make_uniq<Rewrite>(spec, *info, part);
	}

	static unique_ptr<BucketRewrite> DateCastRewriteCallback(ClientContext &context,
	                                                         const BoundFunctionExpression &cast) {
		if (!Zoned(BoundCastExpression::Child(cast)) || cast.GetReturnType().id() != LogicalTypeId::DATE) {
			return nullptr;
		}
		auto cast_data = BoundCastExpression::GetBoundCast(cast).GetCastData();
		if (!cast_data) {
			return nullptr;
		}
		auto &info = cast_data->Cast<CastData>().info->Cast<BindData>();
		if (!info.lut || !info.lut->IsValid()) {
			return nullptr;
		}
		BucketSpec spec;
		TryGetBucketSpec(DatePartSpecifier::DAY, spec);
		return make_uniq<DateCastRewrite>(context, spec, info);
	}

	static unique_ptr<BucketRewrite> TimeBucketRewrite(ClientContext &context, const BoundFunctionExpression &expr) {
		auto &children = expr.GetChildren();
		if (children.size() < 2 || children.size() > 4 ||
		    children[0]->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT || !Zoned(*children[1])) {
			return nullptr;
		}
		const auto &width_value = children[0]->Cast<BoundConstantExpression>().GetValue();
		if (width_value.IsNull() || width_value.type().id() != LogicalTypeId::INTERVAL) {
			return nullptr;
		}
		const auto width = width_value.GetValue<interval_t>();
		DateBucketSpec spec;
		switch (ICUTimeBucketFast::Classify(width)) {
		case ICUTimeBucketFast::Kind::MICROS:
			spec.width = width.micros;
			spec.anchor = ICUTimeBucketFast::DEFAULT_ORIGIN_MICROS_1;
			break;
		case ICUTimeBucketFast::Kind::DAYS:
			spec.width = int64_t(width.days) * Interval::MICROS_PER_DAY;
			spec.anchor = ICUTimeBucketFast::DEFAULT_ORIGIN_MICROS_1;
			break;
		case ICUTimeBucketFast::Kind::MONTHS:
			spec.calendar = true;
			spec.width = width.months;
			spec.anchor = DateTrunc::MonthIndex(timestamp_t(ICUTimeBucketFast::DEFAULT_ORIGIN_MICROS_2));
			break;
		default:
			return nullptr;
		}
		if (children.size() == 3) {
			if (children[2]->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
				return nullptr;
			}
			const auto &third = children[2]->Cast<BoundConstantExpression>().GetValue();
			if (third.IsNull()) {
				return nullptr;
			}
			switch (third.type().id()) {
			case LogicalTypeId::INTERVAL: {
				const auto offset = third.GetValue<interval_t>();
				if (spec.calendar || offset.months != 0) {
					return nullptr;
				}
				spec.anchor += Interval::GetMicro(offset);
				break;
			}
			case LogicalTypeId::TIMESTAMP_TZ: {
				const auto origin = third.GetValue<timestamp_tz_t>();
				if (!origin.IsFinite() || !ICUTimeBucketFast::InRange(origin.value)) {
					return nullptr;
				}
				spec.anchor = spec.calendar ? DateTrunc::MonthIndex(timestamp_t(origin.value)) : origin.value;
				break;
			}
			case LogicalTypeId::VARCHAR:
				return ZonedTimeBucketRewrite(context, expr, width, StringValue::Get(third), timestamp_tz_t(0), false);
			default:
				return nullptr;
			}
		}
		if (children.size() == 4) {
			if (children[2]->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT ||
			    children[3]->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
				return nullptr;
			}
			const auto &zone = children[2]->Cast<BoundConstantExpression>().GetValue();
			const auto &origin_value = children[3]->Cast<BoundConstantExpression>().GetValue();
			if (zone.IsNull() || origin_value.IsNull() || zone.type().id() != LogicalTypeId::VARCHAR ||
			    origin_value.type().id() != LogicalTypeId::TIMESTAMP_TZ) {
				return nullptr;
			}
			const auto origin = origin_value.GetValue<timestamp_tz_t>();
			if (!origin.IsFinite() || !ICUTimeBucketFast::InRange(origin.value)) {
				return nullptr;
			}
			return ZonedTimeBucketRewrite(context, expr, width, StringValue::Get(zone), origin, true);
		}
		return make_uniq<DateBucketRewrite>(context, spec, 1, children[1]->GetReturnType(), LogicalType::TIMESTAMP_TZ,
		                                    true);
	}

	static unique_ptr<BucketRewrite> ZonedTimeBucketRewrite(ClientContext &context, const BoundFunctionExpression &expr,
	                                                        interval_t width, string tz, timestamp_tz_t origin,
	                                                        bool has_origin) {
		string error;
		if (!ICUHelpers::GetTimeZone(tz, &error) || !expr.BindInfo()) {
			return nullptr;
		}
		const BindData zoned(tz, expr.BindInfo()->Cast<BindData>().cal_setting);
		if (!zoned.lut || !zoned.lut->IsValid()) {
			return nullptr;
		}
		int64_t origin_day = 0;
		if (has_origin && !ICUOriginDay::TryLocalDay(*zoned.lut, origin.value, origin_day)) {
			return nullptr;
		}
		const bool origin_at_midnight = [&]() {
			int64_t start = 0;
			return ICUOriginDay::TryBucketStart(*zoned.lut, origin_day, start) && start == origin.value;
		}();
		BucketSpec spec;
		switch (ICUTimeBucketFast::Classify(width)) {
		case ICUTimeBucketFast::Kind::MICROS: {
			const auto anchor =
			    has_origin ? origin
			               : FromNaive(zoned.calendar.get(), timestamp_t(ICUTimeBucketFast::DEFAULT_ORIGIN_MICROS_1));
			DateBucketSpec fixed;
			fixed.width = width.micros;
			fixed.anchor = anchor.value;
			return make_uniq<DateBucketRewrite>(context, fixed, 1, expr.GetChildren()[1]->GetReturnType(),
			                                    LogicalType::TIMESTAMP_TZ, true);
		}
		case ICUTimeBucketFast::Kind::DAYS:
			if (has_origin && !origin_at_midnight) {
				return nullptr;
			}
			TryParseBucketPart(TIME_BUCKET_DAY, spec);
			spec.width = width.days;
			spec.anchor =
			    has_origin ? origin_day : ICUTimeBucketFast::DEFAULT_ORIGIN_MICROS_1 / Interval::MICROS_PER_DAY;
			break;
		case ICUTimeBucketFast::Kind::MONTHS:
			if (has_origin && (!origin_at_midnight ||
			                   origin_day != DateTrunc::MonthIndexStartDays(DateTrunc::MonthIndex(origin_day)))) {
				return nullptr;
			}
			TryParseBucketPart(TIME_BUCKET_MONTH, spec);
			spec.width = width.months;
			spec.anchor = has_origin ? DateTrunc::MonthIndex(origin_day)
			                         : DateTrunc::MonthIndex(timestamp_t(ICUTimeBucketFast::DEFAULT_ORIGIN_MICROS_2));
			break;
		default:
			return nullptr;
		}
		auto inner = make_uniq<Rewrite>(spec, zoned, Value(PartName(spec)));
		return MicrosFunctionBucketRewrite(context, std::move(inner), expr, 1);
	}
};

} // namespace

unique_ptr<BucketRewrite> ICUDateTruncBucketRewrite(ClientContext &context, const BoundFunctionExpression &expr) {
	return ICUBucket::DateTruncRewrite(context, expr);
}

unique_ptr<BucketRewrite> ICUTimeBucketBucketRewrite(ClientContext &context, const BoundFunctionExpression &expr) {
	return ICUBucket::TimeBucketRewrite(context, expr);
}

unique_ptr<BucketRewrite> ICUDateCastBucketRewrite(ClientContext &context, const BoundFunctionExpression &cast) {
	return ICUBucket::DateCastRewriteCallback(context, cast);
}

unique_ptr<BucketRewrite> ICUStrfTimeBucketRewrite(ClientContext &context, const BoundFunctionExpression &expr) {
	return ICUBucket::StrfTimeRewrite(context, expr);
}

unique_ptr<BucketRewrite> ICUMonthNameBucketRewrite(ClientContext &context, const BoundFunctionExpression &expr) {
	return ICUBucket::NameRewrite(expr, "month", InternalMonthNameFun::GetFunction(), 1, 12);
}

unique_ptr<BucketRewrite> ICUDayNameBucketRewrite(ClientContext &context, const BoundFunctionExpression &expr) {
	return ICUBucket::NameRewrite(expr, "dow", InternalDayNameFun::GetFunction(), 0, 6);
}

unique_ptr<BucketRewrite> ICULastDayBucketRewrite(ClientContext &context, const BoundFunctionExpression &expr) {
	return ICUBucket::LastDayRewrite(context, expr);
}

void RegisterICUBucketFunctions(ExtensionLoader &loader) {
	loader.RegisterFunction(ICUBucket::GetBucketFunctions());
	loader.RegisterFunction(ICUBucket::GetUnbucketFunctions());
	loader.RegisterFunction(ICUBucket::GetCyclicFunctions());
	loader.RegisterFunction(ICUBucket::GetTimeOfDayFunctions());
}

} // namespace duckdb

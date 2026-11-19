#include "duckdb/storage/table/row_group_reorderer.hpp"

#include "duckdb/common/type_util.hpp"
#include "duckdb/function/create_sort_key.hpp"
#include "duckdb/storage/statistics/bignum_stats.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"
#include "duckdb/storage/statistics/string_stats.hpp"

namespace duckdb {

namespace {

constexpr idx_t STRING_PREFIX_SIZE = StringStatsData::CURRENT_MAX_STRING_MINMAX_SIZE;
static_assert(1 + STRING_PREFIX_SIZE + 1 <= sizeof(RowGroupOrderKey));

void EncodeString(std::string_view value, OrderModifiers modifiers, data_ptr_t key) {
	const string_t prefix(value.substr(0, STRING_PREFIX_SIZE));
	CreateSortKeyHelpers::CreateSortKey(LogicalType::VARCHAR, const_data_ptr_cast(&prefix), modifiers, key);
}

bool IsCutShort(std::string_view bound, StringStatsType type) {
	return type == StringStatsType::TRUNCATED_STATS && bound.size() < STRING_PREFIX_SIZE;
}

bool BoundsAreRowKeys(const BaseStatistics &stats) {
	return stats.GetStatsType() != StatisticsType::STRING_STATS || !StringStats::HasMinMax(stats) ||
	       (!IsCutShort(StringStats::GetMinUnsafe(stats), StringStats::GetMinType(stats)) &&
	        !IsCutShort(StringStats::GetMaxUnsafe(stats), StringStats::GetMaxType(stats)));
}

void EncodeBignum(const string_t &value, OrderModifiers modifiers, data_ptr_t key) {
	key[0] = CreateSortKeyHelpers::ValidByte(modifiers.null_type);
	const auto data = const_data_ptr_cast(value.GetData());
	const auto size = MinValue<idx_t>(value.GetSize(), sizeof(RowGroupOrderKey) - 1);
	const data_t flip = modifiers.order_type == OrderType::DESCENDING ? 0xFF : 0x00;
	for (idx_t i = 0; i < size; i++) {
		key[1 + i] = data[i] ^ flip;
	}
}

bool Encode(const BaseStatistics &stats, bool min, OrderModifiers modifiers, data_ptr_t key) {
	switch (stats.GetStatsType()) {
	case StatisticsType::NUMERIC_STATS:
		if (!NumericStats::HasMinMax(stats)) {
			return false;
		}
		VisitPhysicalType(stats.GetType().InternalType(), [&]<class T>() {
			const T value = min ? NumericStats::GetMinUnsafe<T>(stats) : NumericStats::GetMaxUnsafe<T>(stats);
			CreateSortKeyHelpers::CreateSortKey(stats.GetType(), const_data_ptr_cast(&value), modifiers, key);
		});
		return true;
	case StatisticsType::STRING_STATS: {
		if (!StringStats::HasMinMax(stats)) {
			return false;
		}
		const auto bound = min ? StringStats::GetMinUnsafe(stats) : StringStats::GetMaxUnsafe(stats);
		EncodeString(bound, modifiers, key);
		if (!min && IsCutShort(bound, StringStats::GetMaxType(stats))) {
			const data_t above = modifiers.order_type == OrderType::DESCENDING ? 0x00 : 0xFF;
			memset(key + 1 + bound.size(), above, STRING_PREFIX_SIZE + 1 - bound.size());
		}
		return true;
	}
	case StatisticsType::BIGNUM_STATS:
		if (!BignumStats::HasMinMax(stats)) {
			return false;
		}
		EncodeBignum(min ? BignumStats::GetMinUnsafe(stats) : BignumStats::GetMaxUnsafe(stats), modifiers, key);
		return true;
	default:
		throw InternalException("RowGroupOrderKey: unsupported type %s", stats.GetType().ToString());
	}
}

struct RowGroupOffsetEntry {
	idx_t count;
	optionally_owned_ptr<const BaseStatistics> stats;
	idx_t row_start;
};

//! The partitions ordered by the statistics of the order column - the key of each, its index and those statistics,
//! sorted by key and then by index
using PartitionMap =
    vector<pair<RowGroupOrderKey, pair<idx_t, reference<const RowGroupReorderer::PartitionOrderStatistics>>>>;
using RowGroupOffsetMap = multimap<RowGroupOrderKey, RowGroupOffsetEntry>;

bool IsNullOnly(const BaseStatistics &stats) {
	return !stats.CanHaveNoNull();
}

RowGroupOrderKey StatKey(const BaseStatistics &stats, const OrderByStatistics order_by, const OrderType order_type) {
	return RowGroupOrderKeys::Get(stats, order_by, order_type, OrderByNullType::NULLS_LAST);
}

bool IsNullStatKey(const RowGroupOrderKey &key) {
	return RowGroupOrderKeys::IsNull(key, OrderByNullType::NULLS_LAST);
}

enum class RowGroupPlacement : uint8_t { NULL_ONLY, AMBIGUOUS, ORDERED };

RowGroupPlacement PlaceRowGroup(optional_ptr<const BaseStatistics> stats, const RowGroupOrderOptions &options,
                                RowGroupOrderKey &key) {
	if (!stats) {
		return RowGroupPlacement::AMBIGUOUS;
	}
	if (IsNullOnly(*stats)) {
		return RowGroupPlacement::NULL_ONLY;
	}
	key = StatKey(*stats, options.order_by, options.order_type);
	if (IsNullStatKey(key) || (options.null_order == OrderByNullType::NULLS_FIRST && stats->CanHaveNull())) {
		// No trustworthy ordering statistics, or the row group might still contribute NULLs that must be scanned
		// before definitely non-null groups with NULLS_FIRST.
		return RowGroupPlacement::AMBIGUOUS;
	}
	return RowGroupPlacement::ORDERED;
}

OrderByStatistics Opposite(const OrderByStatistics order_by) {
	return order_by == OrderByStatistics::MAX ? OrderByStatistics::MIN : OrderByStatistics::MAX;
}

bool HoldsBoundRows(const RowGroupReorderer::PartitionOrderStatistics &statistics) {
	return statistics.min_max_is_exact && BoundsAreRowKeys(*statistics.stats);
}

idx_t GetMinimumQualifyingTupleCount(const PartitionMap::value_type &entry, const RowGroupOrderKey &opposite_key,
                                     const RowGroupReorderer::PartitionRowCount &row_count) {
	auto &statistics = entry.second.second.get();
	if (!statistics.stats->CanHaveNull()) {
		// every visible row is non-NULL and within the statistics bounds, so every visible row qualifies
		return row_count(entry.second.first);
	}
	if (!HoldsBoundRows(statistics)) {
		// the bounds may stem from deleted, updated, or invisible rows, so they cannot prove that any
		// visible non-NULL row exists
		return 0;
	}
	return entry.first == opposite_key ? 1 : 2;
}

bool AddRowGroups(PartitionMap::iterator it, const PartitionMap::iterator end, vector<idx_t> &ordered_row_groups,
                  const idx_t row_limit, const OrderByStatistics order_by, const OrderType order_type,
                  const RowGroupReorderer::PartitionRowCount &row_count) {
	const auto opposite_stat_type = Opposite(order_by);

	auto last_unresolved_entry = it;
	auto last_unresolved_boundary = StatKey(*it->second.second.get().stats, opposite_stat_type, order_type);

	// Try to find row groups that can be excluded with limit
	idx_t qualifying_tuples = 0;
	idx_t qualify_later = 0;

	idx_t last_unresolved_row_group_sum = GetMinimumQualifyingTupleCount(*it, last_unresolved_boundary, row_count);
	for (; it != end; ++it) {
		auto &current_key = it->first;

		while (last_unresolved_entry != it) {
			if (current_key <= last_unresolved_boundary) {
				// The guaranteed tuple is the one attaining the previous row group's ordering bound
				const auto previous = std::prev(it);
				const bool holds_boundary_row = HoldsBoundRows(previous->second.second.get());
				if (current_key != previous->first) {
					// Row groups overlap: we can only guarantee one additional qualifying tuple
					qualifying_tuples += qualify_later;
					qualify_later = 0;
					qualifying_tuples += holds_boundary_row;
				} else if (holds_boundary_row) {
					// Row groups have the same order value, we can only guarantee a qualifying tuple later
					qualify_later++;
				}

				break;
			}
			// Row groups do not overlap: we can guarantee that the tuples qualify
			qualifying_tuples = last_unresolved_row_group_sum;
			// The sum may already count the row groups that wait for a later tuple
			qualify_later = 0;
			++last_unresolved_entry;

			last_unresolved_boundary =
			    StatKey(*last_unresolved_entry->second.second.get().stats, opposite_stat_type, order_type);
			last_unresolved_row_group_sum +=
			    GetMinimumQualifyingTupleCount(*last_unresolved_entry, last_unresolved_boundary, row_count);
		}
		if (qualifying_tuples >= row_limit) {
			return true;
		}
		ordered_row_groups.push_back(it->second.first);
	}
	return false;
}

bool SetRowGroupVector(PartitionMap &row_group_map, const RowGroupOrderOptions &options,
                       vector<idx_t> &ordered_row_groups, const RowGroupReorderer::PartitionRowCount &row_count) {
	if (row_group_map.empty()) {
		return false;
	}
	if (options.row_limit.IsValid()) {
		return AddRowGroups(row_group_map.begin(), row_group_map.end(), ordered_row_groups,
		                    options.row_limit.GetIndex(), options.order_by, options.order_type, row_count);
	}
	for (auto &entry : row_group_map) {
		ordered_row_groups.push_back(entry.second.first);
	}
	return false;
}

void AppendRowGroups(const vector<idx_t> &source, vector<idx_t> &target) {
	target.insert(target.end(), source.begin(), source.end());
}

OffsetPruningResult SkippedPartitions(idx_t offset_remainder, vector<idx_t> skipped_partitions) {
	std::sort(skipped_partitions.begin(), skipped_partitions.end());
	return {offset_remainder, std::move(skipped_partitions)};
}

OffsetPruningResult FindOffsetPrunableChunks(const RowGroupOffsetMap &row_groups, const OrderByStatistics order_by,
                                             const OrderType order_type, const idx_t row_offset,
                                             vector<idx_t> skipped_partitions) {
	auto it = row_groups.begin();
	const auto end = row_groups.end();
	if (it == end) {
		return SkippedPartitions(row_offset, std::move(skipped_partitions));
	}
	const auto opposite_stat_type = Opposite(order_by);

	auto last_unresolved_entry = it;
	auto last_unresolved_boundary = StatKey(*it->second.stats, opposite_stat_type, order_type);

	// Try to find row groups that can be excluded with offset
	idx_t seen_tuples = 0;
	idx_t new_row_offset = row_offset;

	for (; it != end; ++it) {
		auto &current_key = it->first;
		auto tuple_count = it->second.count;
		seen_tuples += tuple_count;

		while (last_unresolved_entry != it) {
			if (current_key <= last_unresolved_boundary) {
				break;
			}
			// Row groups do not overlap
			auto &pruned_stats = last_unresolved_entry->second.stats;
			if (pruned_stats->CanHaveNull()) {
				// Offset pruning can only remove a contiguous prefix of row groups. Once the first unresolved
				// row group might still contribute NULLs to the ordered prefix, we cannot prune past it.
				return SkippedPartitions(new_row_offset, std::move(skipped_partitions));
			}
			// This row group has exactly row_group.count valid values. We can exclude those.
			skipped_partitions.push_back(last_unresolved_entry->second.row_start);
			new_row_offset -= last_unresolved_entry->second.count;

			++last_unresolved_entry;
			if (last_unresolved_entry == end) {
				return SkippedPartitions(new_row_offset, std::move(skipped_partitions));
			}
			auto &upcoming_stats = *last_unresolved_entry->second.stats;
			last_unresolved_boundary = StatKey(upcoming_stats, opposite_stat_type, order_type);
		}

		if (seen_tuples > row_offset) {
			break;
		}
	}

	return SkippedPartitions(new_row_offset, std::move(skipped_partitions));
}

//! Whether the first row_offset rows of a NULLS FIRST order contain every row that can be NULL
bool OffsetContainsAllNulls(const vector<PartitionStatistics> &stats, const StorageIndex &storage_index,
                            const idx_t row_offset) {
	idx_t maybe_null_rows = 0;
	for (auto &partition_stats : stats) {
		if (partition_stats.count_type == CountType::COUNT_APPROXIMATE || !partition_stats.partition_row_group) {
			return false;
		}
		auto column_stats = partition_stats.partition_row_group->GetColumnStatistics(storage_index);
		if (!column_stats || column_stats->CanHaveNull()) {
			maybe_null_rows += partition_stats.count;
		}
		if (maybe_null_rows > row_offset) {
			return false;
		}
	}
	return true;
}

} // namespace

RowGroupOrderKey RowGroupOrderKeys::Get(const BaseStatistics &stats, OrderByStatistics order_by, OrderType order_type,
                                        OrderByNullType null_order) {
	auto key = RowGroupOrderKey();
	if (!Encode(stats, order_by == OrderByStatistics::MIN, OrderModifiers(order_type, null_order),
	            data_ptr_cast(&key.part0))) {
		return Null(null_order);
	}
	key.ByteSwap();
	return key;
}

RowGroupOrderKey RowGroupOrderKeys::Get(const Value &value, OrderType order_type, OrderByNullType null_order) {
	if (value.IsNull()) {
		return Null(null_order);
	}
	auto key = RowGroupOrderKey();
	const auto data = data_ptr_cast(&key.part0);
	const OrderModifiers modifiers(order_type, null_order);
	switch (BaseStatistics::GetStatsType(value.type())) {
	case StatisticsType::NUMERIC_STATS:
		VisitPhysicalType(value.type().InternalType(), [&]<class T>() {
			const auto input = value.GetValueUnsafe<T>();
			CreateSortKeyHelpers::CreateSortKey(value.type(), const_data_ptr_cast(&input), modifiers, data);
		});
		break;
	case StatisticsType::STRING_STATS:
		EncodeString(StringValue::Get(value), modifiers, data);
		break;
	case StatisticsType::BIGNUM_STATS:
		EncodeBignum(string_t(StringValue::Get(value)), modifiers, data);
		break;
	default:
		throw InternalException("RowGroupOrderKey: unsupported type %s", value.type().ToString());
	}
	key.ByteSwap();
	return key;
}

RowGroupOrderKey RowGroupOrderKeys::Null(OrderByNullType null_order) {
	auto key = RowGroupOrderKey();
	data_ptr_cast(&key.part0)[0] = CreateSortKeyHelpers::NullByte(null_order);
	key.ByteSwap();
	return key;
}

bool RowGroupOrderKeys::IsNull(const RowGroupOrderKey &key, OrderByNullType null_order) {
	return static_cast<data_t>(key.part0 >> 56) == CreateSortKeyHelpers::NullByte(null_order);
}

bool RowGroupOrderKeys::AreExact(const LogicalType &type) {
	return type.InternalType() != PhysicalType::VARCHAR;
}

RowGroupReorderer::RowGroupReorderer(const RowGroupOrderOptions &options_p, TransactionData transaction_p)
    : options(options_p), transaction(transaction_p), offset(0), initialized(false) {
}

idx_t RowGroupReorderer::ScanRowCount() const {
	D_ASSERT(initialized);
	idx_t count = 0;
	for (auto &row_group : ordered_row_groups) {
		count += row_group.get().GetNode().count;
	}
	return count;
}

optional_ptr<SegmentNode<RowGroup>> RowGroupReorderer::GetNextRowGroup(SegmentNode<RowGroup> &row_group) {
	D_ASSERT(RefersToSameObject(ordered_row_groups[offset].get(), row_group));
	if (offset >= ordered_row_groups.size() - 1) {
		return nullptr;
	}
	return ordered_row_groups[++offset].get();
}

OffsetPruningResult RowGroupReorderer::GetOffsetAfterPruning(const OrderByStatistics order_by,
                                                             const OrderType order_type,
                                                             const OrderByNullType null_order,
                                                             const StorageIndex &storage_index, const idx_t row_offset,
                                                             const vector<PartitionStatistics> &stats,
                                                             const bool has_secondary_order) {
	RowGroupOffsetMap ordered_row_groups;
	idx_t new_row_offset = row_offset;
	vector<idx_t> null_groups;
	bool encountered_maybe_null_group = false;
	const auto stop = [&]() -> OffsetPruningResult {
		if (has_secondary_order && !null_groups.empty() && !OffsetContainsAllNulls(stats, storage_index, row_offset)) {
			// A secondary order sorts the NULLs of all row groups, so we cannot skip only a part of them
			return {row_offset, {}};
		}
		return SkippedPartitions(new_row_offset, std::move(null_groups));
	};

	for (auto &partition_stats : stats) {
		if (partition_stats.count_type == CountType::COUNT_APPROXIMATE || !partition_stats.partition_row_group ||
		    !partition_stats.row_start.IsValid()) {
			return {row_offset, {}};
		}

		auto column_stats = partition_stats.partition_row_group->GetColumnStatistics(storage_index);
		if (!column_stats) {
			return stop();
		}
		if (null_order == OrderByNullType::NULLS_FIRST && IsNullOnly(*column_stats)) {
			if (new_row_offset < partition_stats.count) {
				return stop();
			}
			new_row_offset -= partition_stats.count;
			null_groups.push_back(partition_stats.row_start.GetIndex());
			continue;
		}
		auto comparison_value = StatKey(*column_stats, order_by, order_type);
		if (IsNullStatKey(comparison_value)) {
			if (null_order == OrderByNullType::NULLS_LAST && IsNullOnly(*column_stats)) {
				// With NULLS_LAST, null-stats row groups are scanned after all non-null row groups.
				// They fall outside the offset range being pruned here, so skip them.
				continue;
			}
			// The row group might still contribute ordered values, but we cannot position it safely.
			if (null_order == OrderByNullType::NULLS_FIRST) {
				encountered_maybe_null_group = true;
				continue;
			}
			return stop();
		}
		if (null_order == OrderByNullType::NULLS_FIRST && column_stats->CanHaveNull()) {
			// Groups that might contain NULLs are scanned before definitely non-null groups with NULLS_FIRST.
			// Without exact NULL counts, they block further offset pruning into the non-null region.
			encountered_maybe_null_group = true;
			continue;
		}
		auto entry =
		    RowGroupOffsetEntry {partition_stats.count, std::move(column_stats), partition_stats.row_start.GetIndex()};
		ordered_row_groups.emplace(comparison_value, std::move(entry));
	}
	if (null_order == OrderByNullType::NULLS_FIRST && encountered_maybe_null_group) {
		return stop();
	}

	return FindOffsetPrunableChunks(ordered_row_groups, order_by, order_type, new_row_offset, std::move(null_groups));
}

vector<idx_t> RowGroupReorderer::OrderPartitions(const RowGroupOrderOptions &options,
                                                 const vector<PartitionOrderStatistics> &statistics,
                                                 const PartitionRowCount &row_count) {
	auto &skipped = options.skipped_partitions;
	vector<idx_t> null_only_groups;
	vector<idx_t> ambiguous_groups;
	PartitionMap row_group_map;
	row_group_map.reserve(statistics.size());
	for (idx_t i = 0; i < statistics.size(); i++) {
		auto &stats = statistics[i];
		if (std::binary_search(skipped.begin(), skipped.end(), stats.row_start)) {
			continue;
		}
		RowGroupOrderKey comparison_value;
		switch (PlaceRowGroup(stats.stats.get(), options, comparison_value)) {
		case RowGroupPlacement::NULL_ONLY:
			null_only_groups.push_back(i);
			break;
		case RowGroupPlacement::AMBIGUOUS:
			ambiguous_groups.push_back(i);
			break;
		case RowGroupPlacement::ORDERED:
			row_group_map.emplace_back(comparison_value, make_pair(i, std::cref(stats)));
			break;
		}
	}
	std::sort(row_group_map.begin(), row_group_map.end(), [](const auto &lhs, const auto &rhs) {
		return std::tie(lhs.first, lhs.second.first) < std::tie(rhs.first, rhs.second.first);
	});

	vector<idx_t> ordered_row_groups;
	if (options.null_order == OrderByNullType::NULLS_FIRST) {
		AppendRowGroups(null_only_groups, ordered_row_groups);
		AppendRowGroups(ambiguous_groups, ordered_row_groups);
		SetRowGroupVector(row_group_map, options, ordered_row_groups, row_count);
	} else {
		auto pruned_by_limit = SetRowGroupVector(row_group_map, options, ordered_row_groups, row_count);
		AppendRowGroups(ambiguous_groups, ordered_row_groups);
		// Once an ascending NULLS LAST limit is already satisfied by earlier non-null row groups, null-only
		// groups cannot contribute to the ordered prefix anymore.
		if (!pruned_by_limit || options.order_type != OrderType::ASCENDING) {
			AppendRowGroups(null_only_groups, ordered_row_groups);
		}
	}
	return ordered_row_groups;
}

optional_ptr<SegmentNode<RowGroup>> RowGroupReorderer::GetRootSegment(RowGroupSegmentTree &row_groups) {
	if (initialized) {
		if (ordered_row_groups.empty()) {
			return nullptr;
		}
		return ordered_row_groups[0].get();
	}

	initialized = true;

	vector<reference<SegmentNode<RowGroup>>> nodes;
	vector<PartitionOrderStatistics> statistics;
	for (auto &row_group : row_groups.SegmentNodes()) {
		auto &node = row_group.GetNode();
		auto stats = node.GetStatistics(options.column_idx);
		// the proof that statistics bounds are attained by visible rows is only needed for limit pruning
		const bool min_max_is_exact =
		    stats && options.row_limit.IsValid() && node.ColumnStatsReflectVisibleRows(options.column_idx, transaction);
		nodes.push_back(row_group);
		statistics.push_back(
		    {unique_ptr<const BaseStatistics>(std::move(stats)), min_max_is_exact, row_group.GetRowStart()});
	}
	const auto order = OrderPartitions(options, statistics, [&](idx_t partition) {
		return nodes[partition].get().GetNode().GetVisibleRowCount(transaction);
	});
	for (auto partition : order) {
		ordered_row_groups.push_back(nodes[partition]);
	}

	if (ordered_row_groups.empty()) {
		return nullptr;
	}

	return ordered_row_groups[0].get();
}

} // namespace duckdb

//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/storage/table/row_group_order_options.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/enums/order_type.hpp"
#include "duckdb/common/optional_idx.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/storage/storage_index.hpp"

namespace duckdb {
class Serializer;
class Deserializer;
class Expression;

enum class OrderByStatistics : uint8_t { MIN, MAX };

struct RowGroupOrderOptions {
	RowGroupOrderOptions(const StorageIndex &column_idx_p, OrderByStatistics order_by_p, OrderType order_type_p,
	                     OrderByNullType null_order_p, optional_idx row_limit_p = optional_idx(),
	                     vector<idx_t> skipped_partitions_p = vector<idx_t>(), bool has_secondary_order_p = false,
	                     std::shared_ptr<const Expression> row_limit_expression_p = nullptr,
	                     std::shared_ptr<const Expression> row_offset_expression_p = nullptr)
	    : column_idx(column_idx_p), order_by(order_by_p), order_type(order_type_p), null_order(null_order_p),
	      row_limit(row_limit_p), skipped_partitions(std::move(skipped_partitions_p)),
	      has_secondary_order(has_secondary_order_p), row_limit_expression(std::move(row_limit_expression_p)),
	      row_offset_expression(std::move(row_offset_expression_p)) {
	}

	const StorageIndex column_idx;
	const OrderByStatistics order_by;
	const OrderType order_type;
	const OrderByNullType null_order;
	const optional_idx row_limit;
	const vector<idx_t> skipped_partitions;
	const bool has_secondary_order;
	std::shared_ptr<const Expression> row_limit_expression;
	std::shared_ptr<const Expression> row_offset_expression;

	void Serialize(Serializer &serializer) const;
	static unique_ptr<RowGroupOrderOptions> Deserialize(Deserializer &deserializer);
};

} // namespace duckdb

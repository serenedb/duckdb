//===----------------------------------------------------------------------===//
//                         DuckDB
//
// reader/string_column_reader.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include <stdint.h>
#include <string>

#include "column_reader.hpp"
#include "reader/templated_column_reader.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/shared_ptr_ipp.hpp"
#include "duckdb/common/string.hpp"
#include "duckdb/common/typedefs.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/types/string_type.hpp"
#include "duckdb/formats/raw_predicates.hpp"
#include "duckdb/formats/utf8_validation.hpp"
#include "duckdb/formats/value_parsers.hpp"
#include "resizable_buffer.hpp"

namespace duckdb {
class JSONTreeParser;
class ParquetReader;
class Vector;
struct ParquetColumnSchema;
struct SelectionVector;

class StringColumnReader : public ColumnReader {
public:
	enum class StringColumnType : uint8_t { VARCHAR, JSON, OTHER };

	static StringColumnType GetStringColumnType(const LogicalType &type) {
		if (type.IsJSONType()) {
			return StringColumnType::JSON;
		}
		if (type.id() == LogicalTypeId::VARCHAR) {
			return StringColumnType::VARCHAR;
		}
		return StringColumnType::OTHER;
	}

public:
	static constexpr const PhysicalType TYPE = PhysicalType::VARCHAR;
	void SetCurrentResult(Vector &result) const {
		current_plain_result = &result;
	}

public:
	StringColumnReader(const ParquetReader &reader, const ParquetColumnSchema &schema);
	~StringColumnReader() override;
	idx_t fixed_width_string_length;
	const StringColumnType string_column_type;
	bool ascii_page = false;

public:
	static bool IsValid(const char *str_data, uint32_t str_len, bool is_varchar);
	string_t VerifyString(const char *str_data, uint32_t str_len, bool is_varchar) const;
	string_t VerifyString(const char *str_data, uint32_t str_len) const;

	static void ReferenceBlock(Vector &result, shared_ptr<ResizeableBuffer> &block, BufferManager &buffer_manager);

protected:
	void Plain(ByteBuffer &plain_data, uint8_t *defines, idx_t num_values, idx_t result_offset,
	           Vector &result) override {
		throw NotImplementedException("StringColumnReader can only read plain data from a shared buffer");
	}
	void Plain(shared_ptr<ResizeableBuffer> &plain_data, uint8_t *defines, idx_t num_values, idx_t result_offset,
	           Vector &result) override;
	void PlainSkip(ByteBuffer &plain_data, uint8_t *defines, idx_t num_values) override;
	void PlainSelect(shared_ptr<ResizeableBuffer> &plain_data, uint8_t *defines, idx_t num_values, Vector &result,
	                 const SelectionVector &sel, idx_t count, idx_t result_offset) override;
	void PlainPage(const ByteBuffer &values) override;

	bool SupportsDirectFilter() const override {
		return true;
	}
	bool SupportsDirectSelect() const override {
		return true;
	}
	bool PlainFilters(const TableFilter &filter) override;
	void PlainFilter(shared_ptr<ResizeableBuffer> &plain_data, uint8_t *defines, idx_t num_values, Vector &result,
	                 SelectionVector &sel, idx_t &approved_tuple_count) override;

private:
	void PlainFilterContains(ByteBuffer &values, uint8_t *defines, idx_t num_values, Vector &result,
	                         SelectionVector &passed, idx_t &count);

	unique_ptr<JSONTreeParser> json_parser;
	mutable optional_ptr<Vector> current_plain_result;
	optional_ptr<const TableFilter> raw_filter;
	vector<RawPredicate> raw_predicates;
	shared_ptr<RawContains> raw_contains;
};

struct StringParquetValueConversion {
	template <bool CHECKED>
	static string_t PlainRead(ByteBuffer &plain_data, ColumnReader &reader) {
		auto &scr = reader.Cast<StringColumnReader>();
		uint32_t str_len =
		    scr.fixed_width_string_length == 0 ? plain_data.Read<uint32_t>() : scr.fixed_width_string_length;
		plain_data.Available(str_len);
		auto plain_str = char_ptr_cast(plain_data.GetCurrentLoc());
		string_t ret_str;
		if (scr.ascii_page) {
			MakeString(plain_str, str_len, plain_str + plain_data.GetRemaining(), ret_str);
		} else {
			ret_str = scr.VerifyString(plain_str, str_len);
		}
		plain_data.Inc(str_len);
		return ret_str;
	}
	template <bool CHECKED>
	static void PlainSkip(ByteBuffer &plain_data, ColumnReader &reader) {
		auto &scr = reader.Cast<StringColumnReader>();
		uint32_t str_len =
		    scr.fixed_width_string_length == 0 ? plain_data.Read<uint32_t>() : scr.fixed_width_string_length;
		plain_data.Inc(str_len);
	}
	static bool PlainAvailable(const ByteBuffer &plain_data, const idx_t count) {
		return false;
	}

	static idx_t PlainConstantSize() {
		return 0;
	}
};

} // namespace duckdb

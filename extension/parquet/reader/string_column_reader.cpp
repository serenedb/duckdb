#include "reader/string_column_reader.hpp"

#include <stddef.h>
#include <utility>

#include "duckdb/common/json_document.hpp"
#include "duckdb/formats/utf8_validation.hpp"
#include "utf8proc_wrapper.hpp"
#include "parquet_reader.hpp"
#include "duckdb/common/types/blob.hpp"
#include "duckdb/common/helper.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/vector_buffer.hpp"
#include "duckdb/common/unique_ptr.hpp"
#include "duckdb/common/vector/string_vector.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "parquet_column_schema.hpp"
#include "parquet_types.h"
#include "parquet_timestamp.hpp"

namespace duckdb {
class Vector;
struct SelectionVector;

//===--------------------------------------------------------------------===//
// String Column Reader
//===--------------------------------------------------------------------===//
StringColumnReader::StringColumnReader(const ParquetReader &reader, const ParquetColumnSchema &schema)
    : ColumnReader(reader, schema), string_column_type(GetStringColumnType(Type())) {
	fixed_width_string_length = 0;
	if (schema.parquet_type == Type::FIXED_LEN_BYTE_ARRAY) {
		fixed_width_string_length = schema.type_length;
	}
	if (schema.parquet_type == Type::INT96) {
		// INT96 is read as a raw 12-byte blob for int96_as='struct' (which converts it to STRUCT(date, time))
		fixed_width_string_length = sizeof(Int96);
	}
	if (string_column_type == StringColumnType::JSON) {
		json_parser = make_uniq<JSONTreeParser>(JSON_TYPE_READ_FLAGS, reader.allocator);
	}
}

StringColumnReader::~StringColumnReader() = default;

bool StringColumnReader::IsValid(const char *str_data, uint32_t str_len, const bool is_varchar) {
	if (!is_varchar) {
		return true;
	}
	return Utf8Proc::IsValid(str_data, str_len);
}

string_t StringColumnReader::VerifyString(const char *str_data, uint32_t str_len, const bool is_varchar) const {
	if (!is_varchar) {
		return string_t(str_data, str_len);
	}
	string_t repaired;
	switch (ValidateOrRepairUtf8(reader.parquet_options.utf8_validation_option, current_plain_result.get(), str_data,
	                             str_len, repaired)) {
	case Utf8Checked::VALID:
		return string_t(str_data, str_len);
	case Utf8Checked::REPAIRED:
		return repaired;
	case Utf8Checked::INVALID:
		break;
	}
	throw InvalidInputException("Invalid string encoding found in Parquet file \"%s\": value \"%s\" is not valid UTF8!",
	                            reader.GetFileName(), Blob::ToString(string_t(str_data, str_len)));
}

string_t StringColumnReader::VerifyString(const char *str_data, uint32_t str_len) const {
	switch (string_column_type) {
	case StringColumnType::VARCHAR:
		return VerifyString(str_data, str_len, true);
	case StringColumnType::JSON: {
		const auto error = StringUtil::ValidateJSON(*json_parser, str_data, str_len);
		if (!error.empty()) {
			throw InvalidInputException("Invalid JSON found in Parquet file: %s", error);
		}
		return string_t(str_data, str_len);
	}
	case StringColumnType::OTHER:
		return string_t(str_data, str_len);
	default:
		throw InternalException("Unimplemented StringColumnType");
	}
}

class ParquetStringVectorBuffer : public AuxiliaryDataHolder {
public:
	explicit ParquetStringVectorBuffer(shared_ptr<ResizeableBuffer> buffer_p, BufferHandle handle_p)
	    : buffer(std::move(buffer_p)), handle(std::move(handle_p)) {
	}

	bool CertifiesImmutablePayloads() const override {
		return true;
	}

private:
	shared_ptr<ResizeableBuffer> buffer;
	BufferHandle handle;
};

void StringColumnReader::ReferenceBlock(Vector &result, shared_ptr<ResizeableBuffer> &block,
                                        BufferManager &buffer_manager) {
	auto &block_handle = block->GetBlockHandle();
	BufferHandle buffer_handle;
	if (block_handle) {
		buffer_handle = buffer_manager.Pin(block_handle);
	}
	StringVector::AddAuxiliaryData(result, make_uniq<ParquetStringVectorBuffer>(block, std::move(buffer_handle)));
}

void StringColumnReader::Plain(shared_ptr<ResizeableBuffer> &plain_data, uint8_t *defines, idx_t num_values,
                               idx_t result_offset, Vector &result) {
	ReferenceBlock(result, plain_data, GetBufferManager());
	current_plain_result = &result;
	PlainTemplated<string_t, StringParquetValueConversion>(*plain_data, defines, num_values, result_offset, result);
	current_plain_result = nullptr;
}

void StringColumnReader::PlainSelect(shared_ptr<ResizeableBuffer> &plain_data, uint8_t *defines, idx_t num_values,
                                     Vector &result, const SelectionVector &sel, idx_t count, idx_t result_offset) {
	ReferenceBlock(result, plain_data, GetBufferManager());
	current_plain_result = &result;
	PlainSelectTemplated<string_t, StringParquetValueConversion>(*plain_data, defines, num_values, result, sel, count,
	                                                             result_offset);
	current_plain_result = nullptr;
}

void StringColumnReader::PlainSkip(ByteBuffer &plain_data, uint8_t *defines, idx_t num_values) {
	PlainSkipTemplated<StringParquetValueConversion>(plain_data, defines, num_values);
}

void StringColumnReader::PlainPage(const ByteBuffer &values) {
	ascii_page = false;
	if (string_column_type != StringColumnType::VARCHAR) {
		return;
	}
	const auto data = const_char_ptr_cast(values.GetCurrentLoc());
	const idx_t size = values.GetRemaining();
	if (Utf8Proc::IsAscii(data, size)) {
		ascii_page = true;
		return;
	}
	if (fixed_width_string_length != 0) {
		return;
	}
	idx_t prefix = 0;
	bool ascii = true;
	const auto next_value = [&]() {
		if (size - prefix < sizeof(uint32_t)) {
			return false;
		}
		const auto length = Load<uint32_t>(const_data_ptr_cast(data + prefix));
		if (length > size - prefix - sizeof(uint32_t)) {
			return false;
		}
		prefix += sizeof(uint32_t) + length;
		return true;
	};
	ForEachNonAscii(std::string_view(data, size), [&](idx_t at) -> idx_t {
		while (ascii && at >= prefix + sizeof(uint32_t)) {
			if (!next_value() || at < prefix) {
				ascii = false;
			}
		}
		return ascii ? at + 1 : size;
	});
	while (ascii && prefix < size) {
		ascii = next_value();
	}
	ascii_page = ascii && prefix == size;
}

bool StringColumnReader::PlainFilters(const TableFilter &filter) {
	if (raw_filter.get() != &filter) {
		raw_filter = &filter;
		raw_predicates.clear();
		auto &expression_filter = ExpressionFilter::GetExpressionFilter(filter, "read_parquet");
		const bool string_column = string_column_type == StringColumnType::VARCHAR && !Type().HasAlias();
		if (!expression_filter.column_indexes.empty() || fixed_width_string_length != 0 ||
		    !CollectRawPredicates(*expression_filter.expr, string_column, raw_predicates)) {
			raw_predicates.clear();
		}
		raw_contains = RawContains::TryCreate(raw_predicates);
	}
	return !raw_predicates.empty();
}

void StringColumnReader::PlainFilterContains(ByteBuffer &values, uint8_t *defines, idx_t num_values, Vector &result,
                                             SelectionVector &passed, idx_t &count) {
	const auto max_define = MaxDefine();
	auto data = FlatVector::GetDataMutable<string_t>(result);
	auto &validity = FlatVector::ValidityMutable(result);
	memset(data, 0, num_values * sizeof(string_t));
	const auto base = const_char_ptr_cast(values.GetCurrentLoc());
	uint32_t starts[STANDARD_VECTOR_SIZE];
	uint32_t ends[STANDARD_VECTOR_SIZE];
	sel_t rows[STANDARD_VECTOR_SIZE];
	idx_t value_count = 0;
	for (idx_t row = 0; row < num_values; row++) {
		if (defines && defines[row] != max_define) {
			validity.SetInvalid(row);
			continue;
		}
		const auto length = values.Read<uint32_t>();
		values.Available(length);
		starts[value_count] = UnsafeNumericCast<uint32_t>(const_char_ptr_cast(values.GetCurrentLoc()) - base);
		ends[value_count] = starts[value_count] + length;
		rows[value_count] = UnsafeNumericCast<sel_t>(row);
		value_count++;
		values.UnsafeInc(length);
	}
	uint32_t matches[STANDARD_VECTOR_SIZE];
	count = raw_contains->Find(base, starts, ends, value_count, matches);
	for (idx_t i = 0; i < count; i++) {
		const auto value = matches[i];
		passed.set_index(i, rows[value]);
		data[rows[value]] = string_t(base + starts[value], ends[value] - starts[value]);
	}
}

void StringColumnReader::PlainFilter(shared_ptr<ResizeableBuffer> &plain_data, uint8_t *defines, idx_t num_values,
                                     Vector &result, SelectionVector &sel, idx_t &approved_tuple_count) {
	const auto max_define = MaxDefine();
	ReferenceBlock(result, plain_data, GetBufferManager());
	auto &values = *plain_data;
	SelectionVector passed(num_values);
	idx_t count = 0;
	if (raw_contains && ascii_page) {
		PlainFilterContains(values, defines, num_values, result, passed, count);
	} else {
		current_plain_result = &result;
		auto data = FlatVector::GetDataMutable<string_t>(result);
		auto &validity = FlatVector::ValidityMutable(result);
		for (idx_t row = 0; row < num_values; row++) {
			passed.set_index(count, row);
			if (defines && defines[row] != max_define) {
				validity.SetInvalid(row);
				count += RawPasses(raw_predicates, nullptr, 0, true);
				continue;
			}
			const auto length = values.Read<uint32_t>();
			values.Available(length);
			const auto text = const_char_ptr_cast(values.GetCurrentLoc());
			if (ascii_page) {
				MakeString(text, length, text + values.GetRemaining(), data[row]);
			} else {
				data[row] = VerifyString(text, length);
			}
			values.UnsafeInc(length);
			count += RawPasses(raw_predicates, data[row].GetData(), data[row].GetSize(), false);
		}
		current_plain_result = nullptr;
	}
	approved_tuple_count = count;
	if (count < num_values) {
		sel.Initialize(passed);
	}
}

} // namespace duckdb

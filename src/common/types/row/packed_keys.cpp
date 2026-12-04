#include "duckdb/common/types/row/packed_keys.hpp"

#include "duckdb/common/enum_util.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/hash.hpp"
#include "duckdb/common/types/null_value.hpp"

#include <algorithm>

namespace duckdb {

namespace {

enum PackStep : uint8_t {
	STORE_KEY = 1,
	HASH_FIRST = 2,
	HASH_COMBINE = 4,
	STORE_HASH = 8,
	INIT_VALIDITY = 16,
};

bool ComparesByBytes(const PhysicalType type) {
	switch (type) {
	case PhysicalType::BOOL:
	case PhysicalType::INT8:
	case PhysicalType::INT16:
	case PhysicalType::INT32:
	case PhysicalType::INT64:
	case PhysicalType::INT128:
	case PhysicalType::UINT8:
	case PhysicalType::UINT16:
	case PhysicalType::UINT32:
	case PhysicalType::UINT64:
	case PhysicalType::UINT128:
		return true;
	default:
		return false;
	}
}

struct PackColumnInput {
	const UnifiedVectorFormat &format;
	const sel_t *index;
	idx_t count;
	data_ptr_t image;
	idx_t stride;
	idx_t value_offset;
	idx_t hash_offset;
	hash_t *hashes;
	data_ptr_t validity;
	idx_t validity_stride;
	uint8_t invalid;
};

template <class T, uint8_t STEP, bool INDEXED, bool NULLS>
DUCKDB_NOINLINE void PackColumn(const UnifiedVectorFormat &format, const sel_t *const index, const idx_t count,
                                data_ptr_t image, const idx_t stride, const idx_t value_offset, const idx_t hash_offset,
                                hash_t *const hashes, data_ptr_t validity, const idx_t validity_stride,
                                const uint8_t invalid) {
	const auto data = UnifiedVectorFormat::GetData<T>(format);
	const auto validity_mask = format.validity.GetData();
	const auto null_value = NullValue<T>();
	for (idx_t i = 0; i < count; i++) {
		const idx_t idx = INDEXED ? index[i] : i;
		auto key = data[idx];
		bool valid = true;
		if constexpr ((STEP & INIT_VALIDITY) != 0) {
			Store<uint64_t>(~uint64_t(0), image + i * stride);
		}
		if constexpr (NULLS) {
			valid = ValidityMask::RowIsValid(validity_mask[idx / ValidityMask::BITS_PER_VALUE],
			                                 idx % ValidityMask::BITS_PER_VALUE);
			key = valid ? key : null_value;
			validity[i * validity_stride] &= valid ? uint8_t(0xFF) : invalid;
		}
		if constexpr ((STEP & STORE_KEY) != 0) {
			Store<T>(key, image + i * stride + value_offset);
		}
		if constexpr ((STEP & (HASH_FIRST | HASH_COMBINE)) != 0) {
			const auto key_hash = valid ? Hash<T>(key) : NULL_VALUE_HASH;
			const auto hash = (STEP & HASH_FIRST) != 0 ? key_hash : CombineHashScalar(hashes[i], key_hash);
			hashes[i] = hash;
			if constexpr ((STEP & STORE_HASH) != 0) {
				Store<hash_t>(hash, image + i * stride + hash_offset);
			}
		}
	}
}

template <class T, uint8_t STEP>
void PackColumnFormat(const PackColumnInput &input) {
	const auto nulls = input.validity && !input.format.validity.AllValid();
	if (input.index) {
		return nulls
		           ? PackColumn<T, STEP, true, true>(input.format, input.index, input.count, input.image, input.stride,
		                                             input.value_offset, input.hash_offset, input.hashes,
		                                             input.validity, input.validity_stride, input.invalid)
		           : PackColumn<T, STEP, true, false>(input.format, input.index, input.count, input.image, input.stride,
		                                              input.value_offset, input.hash_offset, input.hashes,
		                                              input.validity, input.validity_stride, input.invalid);
	}
	return nulls ? PackColumn<T, STEP, false, true>(input.format, input.index, input.count, input.image, input.stride,
	                                                input.value_offset, input.hash_offset, input.hashes, input.validity,
	                                                input.validity_stride, input.invalid)
	             : PackColumn<T, STEP, false, false>(input.format, input.index, input.count, input.image, input.stride,
	                                                 input.value_offset, input.hash_offset, input.hashes,
	                                                 input.validity, input.validity_stride, input.invalid);
}

template <uint8_t STEP>
void PackColumnType(const PhysicalType type, const PackColumnInput &input) {
	switch (type) {
	case PhysicalType::BOOL:
		return PackColumnFormat<bool, STEP>(input);
	case PhysicalType::INT8:
		return PackColumnFormat<int8_t, STEP>(input);
	case PhysicalType::INT16:
		return PackColumnFormat<int16_t, STEP>(input);
	case PhysicalType::INT32:
		return PackColumnFormat<int32_t, STEP>(input);
	case PhysicalType::INT64:
		return PackColumnFormat<int64_t, STEP>(input);
	case PhysicalType::INT128:
		return PackColumnFormat<hugeint_t, STEP>(input);
	case PhysicalType::UINT8:
		return PackColumnFormat<uint8_t, STEP>(input);
	case PhysicalType::UINT16:
		return PackColumnFormat<uint16_t, STEP>(input);
	case PhysicalType::UINT32:
		return PackColumnFormat<uint32_t, STEP>(input);
	case PhysicalType::UINT64:
		return PackColumnFormat<uint64_t, STEP>(input);
	case PhysicalType::UINT128:
		return PackColumnFormat<uhugeint_t, STEP>(input);
	default:
		throw InternalException("Unsupported packed key type %s", EnumUtil::ToString(type));
	}
}

const sel_t *KeyRowIndex(const UnifiedVectorFormat &format, const sel_t *rows, const idx_t count, sel_t *index) {
	if (!format.sel->IsSet()) {
		return rows;
	}
	if (!rows) {
		return format.sel->data();
	}
	for (idx_t i = 0; i < count; i++) {
		index[i] = format.sel->get_index_unsafe(rows[i]);
	}
	return index;
}

void PackColumnStep(const uint8_t step, const PhysicalType type, const PackColumnInput &input) {
	switch (step) {
	case STORE_KEY:
		return PackColumnType<STORE_KEY>(type, input);
	case STORE_KEY | INIT_VALIDITY:
		return PackColumnType<STORE_KEY | INIT_VALIDITY>(type, input);
	case HASH_FIRST:
		return PackColumnType<HASH_FIRST>(type, input);
	case STORE_KEY | HASH_FIRST:
		return PackColumnType<STORE_KEY | HASH_FIRST>(type, input);
	case STORE_KEY | HASH_FIRST | INIT_VALIDITY:
		return PackColumnType<STORE_KEY | HASH_FIRST | INIT_VALIDITY>(type, input);
	case STORE_KEY | HASH_FIRST | STORE_HASH:
		return PackColumnType<STORE_KEY | HASH_FIRST | STORE_HASH>(type, input);
	case STORE_KEY | HASH_FIRST | STORE_HASH | INIT_VALIDITY:
		return PackColumnType<STORE_KEY | HASH_FIRST | STORE_HASH | INIT_VALIDITY>(type, input);
	case STORE_KEY | HASH_COMBINE:
		return PackColumnType<STORE_KEY | HASH_COMBINE>(type, input);
	case STORE_KEY | HASH_COMBINE | STORE_HASH:
		return PackColumnType<STORE_KEY | HASH_COMBINE | STORE_HASH>(type, input);
	default:
		throw InternalException("Unsupported packed key step %d", step);
	}
}

} // namespace

bool PackedKeys::Supported(const TupleDataLayout &layout, const idx_t key_count, const idx_t begin, const idx_t end) {
	if (key_count == 0 || end <= begin || end - begin > MAXIMUM_WORDS * sizeof(uint64_t)) {
		return false;
	}
	for (idx_t col_idx = 0; col_idx < key_count; col_idx++) {
		if (!ComparesByBytes(layout.GetTypes()[col_idx].InternalType())) {
			return false;
		}
	}
	return true;
}

PackedKeys::PackedKeys(const TupleDataLayout &layout, const idx_t key_count, const idx_t begin, const idx_t end,
                       const optional_idx hash_offset_p, const bool validity_words_p)
    : begin(begin), width(end - begin), stride(MaxValue<idx_t>(width, sizeof(uint64_t))),
      validity_in_images(begin == 0 && layout.CanHaveNull()), validity_words(validity_words_p && layout.CanHaveNull()),
      validity_mask(key_count >= 64 ? ~uint64_t(0) : (uint64_t(1) << key_count) - 1) {
	D_ASSERT(Supported(layout, key_count, begin, end));
	D_ASSERT(!(validity_in_images && validity_words));
	const auto compared = (hash_offset_p.IsValid() ? hash_offset_p.GetIndex() : end) - begin;
	words = (compared + sizeof(uint64_t) - 1) / sizeof(uint64_t);
	tail = compared - MinValue<idx_t>(compared, sizeof(uint64_t));
	first_word_mask = compared >= sizeof(uint64_t) ? ~uint64_t(0) : (uint64_t(1) << (compared * 8)) - 1;
	types.reserve(key_count);
	offsets.reserve(key_count);
	for (idx_t col_idx = 0; col_idx < key_count; col_idx++) {
		types.push_back(layout.GetTypes()[col_idx].InternalType());
		offsets.push_back(layout.GetOffsets()[col_idx] - begin);
		D_ASSERT(offsets.back() + GetTypeIdSize(types.back()) <= width);
	}
	if (hash_offset_p.IsValid()) {
		D_ASSERT(hash_offset_p.GetIndex() >= begin && hash_offset_p.GetIndex() + sizeof(hash_t) <= end);
		hash_offset = hash_offset_p.GetIndex() - begin;
	}
}

const_data_ptr_t PackedKeys::Pack(const vector<TupleDataVectorFormat> &formats, const sel_t *rows, const idx_t count,
                                  data_ptr_t buffer, uint64_t validity[], hash_t hashes[],
                                  const bool compute_hashes) const {
	const auto key_count = types.size();
	const auto column_images = ColumnHoldsImages(formats, rows);
	if (validity_words) {
		std::fill_n(validity, count, ~uint64_t(0));
	}
	if (column_images && !compute_hashes) {
		return formats[0].unified.data;
	}
	sel_t index[STANDARD_VECTOR_SIZE];
	for (idx_t col_idx = 0; col_idx < key_count; col_idx++) {
		const auto &format = formats[col_idx].unified;
		idx_t entry_idx;
		idx_t idx_in_entry;
		TupleDataLayout::ValidityBytes::GetEntryIndex(col_idx, entry_idx, idx_in_entry);
		data_ptr_t validity_bytes = nullptr;
		idx_t validity_stride = 0;
		if (validity_in_images) {
			validity_bytes = buffer + entry_idx;
			validity_stride = stride;
		} else if (validity_words) {
			validity_bytes = reinterpret_cast<data_ptr_t>(validity) + entry_idx;
			validity_stride = sizeof(uint64_t);
		}
		uint8_t step = column_images ? 0 : STORE_KEY;
		if (compute_hashes) {
			step |= col_idx == 0 ? HASH_FIRST : HASH_COMBINE;
			if (col_idx + 1 == key_count && hash_offset.IsValid()) {
				step |= STORE_HASH;
			}
		}
		if (col_idx == 0 && validity_in_images) {
			step |= INIT_VALIDITY;
		}
		const PackColumnInput input {format,
		                             KeyRowIndex(format, rows, count, index),
		                             count,
		                             column_images ? nullptr : buffer,
		                             stride,
		                             offsets[col_idx],
		                             hash_offset.IsValid() ? hash_offset.GetIndex() : 0,
		                             hashes,
		                             validity_bytes,
		                             validity_stride,
		                             static_cast<uint8_t>(~(1U << idx_in_entry))};
		PackColumnStep(step, types[col_idx], input);
	}
	if (hash_offset.IsValid() && !compute_hashes) {
		const auto &format = formats[key_count].unified;
		const PackColumnInput input {format,  KeyRowIndex(format, rows, count, index),
		                             count,   buffer,
		                             stride,  hash_offset.GetIndex(),
		                             0,       hashes,
		                             nullptr, 0,
		                             0};
		PackColumnStep(STORE_KEY, PhysicalType::UINT64, input);
	}
	if (column_images) {
		return formats[0].unified.data;
	}
	return buffer;
}

bool PackedKeys::ColumnHoldsImages(const vector<TupleDataVectorFormat> &formats, const sel_t *rows) const {
	return types.size() == 1 && !hash_offset.IsValid() && !rows &&
	       (width == sizeof(uint64_t) || width == sizeof(hugeint_t)) && !formats[0].unified.sel->IsSet() &&
	       (!validity_words || formats[0].unified.validity.AllValid());
}

} // namespace duckdb

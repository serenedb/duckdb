//===----------------------------------------------------------------------===//
//                         DuckDB
//
// decode_utils.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/serializer/encoding_util.hpp"

#include "duckdb/common/helper.hpp"
#include "duckdb/common/bitpacking.hpp"
#include "resizable_buffer.hpp"

namespace duckdb {

class ParquetDecodeUtils {
	//===--------------------------------------------------------------------===//
	// Bitpacking
	//===--------------------------------------------------------------------===//
private:
	static const uint64_t BITPACK_MASKS[];
	static const uint64_t BITPACK_MASKS_SIZE;
	static const uint8_t BITPACK_DLEN;

	static void CheckWidth(const uint8_t width) {
		if (width >= BITPACK_MASKS_SIZE) {
			throw InvalidInputException("The width (%d) of the bitpacked data exceeds the supported max width (%d), "
			                            "the file might be corrupted.",
			                            width, BITPACK_MASKS_SIZE);
		}
	}

public:
	template <class T>
	static void BitUnpack(ByteBuffer &src, bitpacking_width_t &bitpack_pos, T *dst, idx_t count,
	                      const bitpacking_width_t width) {
		CheckWidth(width);
		if (width > sizeof(T) * BITPACK_DLEN) {
			throw IOException("The width (%d) of the bitpacked data exceeds the maximum width (%d) for "
			                  "the target type, the file might be corrupted.",
			                  width, sizeof(T) * BITPACK_DLEN);
		}
		const auto mask = BITPACK_MASKS[width];
		// check once that every byte touched from the current bit position is available
		src.Available((bitpack_pos + count * width + BITPACK_DLEN - 1) / BITPACK_DLEN);
		if (bitpack_pos == 0 && count >= BitpackingPrimitives::BITPACKING_ALGORITHM_GROUP_SIZE) {
			idx_t remainder = count % BitpackingPrimitives::BITPACKING_ALGORITHM_GROUP_SIZE;
			idx_t aligned_count = count - remainder;
			BitUnpackAlignedInternal(src, dst, aligned_count, width);
			dst += aligned_count;
			count = remainder;
		}
		for (idx_t i = 0; i < count; i++) {
			auto val = (src.UnsafeGet<uint8_t>() >> bitpack_pos) & mask;
			bitpack_pos += width;
			while (bitpack_pos > BITPACK_DLEN) {
				src.UnsafeInc(1);
				val |=
				    (static_cast<T>(src.UnsafeGet<uint8_t>()) << static_cast<T>(BITPACK_DLEN - (bitpack_pos - width))) &
				    mask;
				bitpack_pos -= BITPACK_DLEN;
			}
			dst[i] = val;
		}
	}

	static void Skip(ByteBuffer &src, bitpacking_width_t &bitpack_pos, idx_t count, const bitpacking_width_t width) {
		CheckWidth(width);
		// check once that every byte touched from the current bit position is available
		src.Available((bitpack_pos + count * width + BITPACK_DLEN - 1) / BITPACK_DLEN);
		if (bitpack_pos == 0 && count >= BitpackingPrimitives::BITPACKING_ALGORITHM_GROUP_SIZE) {
			idx_t remainder = count % BitpackingPrimitives::BITPACKING_ALGORITHM_GROUP_SIZE;
			idx_t aligned_count = count - remainder;
			SkipAligned(src, aligned_count, width);
			count = remainder;
		}
		const idx_t total_bits = bitpack_pos + count * width;
		if (total_bits <= BITPACK_DLEN) {
			bitpack_pos = UnsafeNumericCast<bitpacking_width_t>(total_bits);
		} else {
			const idx_t bytes_to_advance = (total_bits - 1) / BITPACK_DLEN;
			src.UnsafeInc(bytes_to_advance);
			bitpack_pos = UnsafeNumericCast<bitpacking_width_t>(total_bits - bytes_to_advance * BITPACK_DLEN);
		}
	}

	template <class T>
	static void BitPackAligned(T *src, data_ptr_t dst, const idx_t count, const bitpacking_width_t width) {
		D_ASSERT(width < BITPACK_MASKS_SIZE);
		D_ASSERT(count % BitpackingPrimitives::BITPACKING_ALGORITHM_GROUP_SIZE == 0);
		BitpackingPrimitives::PackBuffer<T, true>(dst, src, count, width);
	}

	template <class T>
	static void BitUnpackAlignedInternal(ByteBuffer &src, T *dst, const idx_t count, const bitpacking_width_t width) {
		D_ASSERT(count % BitpackingPrimitives::BITPACKING_ALGORITHM_GROUP_SIZE == 0);
		if (width > sizeof(T) * BITPACK_DLEN) {
			throw IOException("The width (%d) of the bitpacked data exceeds the maximum width (%d) for "
			                  "the target type, the file might be corrupted.",
			                  width, sizeof(T) * BITPACK_DLEN);
		}

		if constexpr (std::is_unsigned<T>::value && (sizeof(T) == 4 || sizeof(T) == 8)) {
			if (count >= 128) {
				if (cast_pointer_to_uint64(src.GetCurrentLoc()) % sizeof(uint32_t) == 0) {
					BitpackingPrimitives::UnPackBufferWithFrame<T>(data_ptr_cast(dst), src.GetCurrentLoc(), count,
					                                               width, 0);
					src.UnsafeInc(count * width / BITPACK_DLEN);
					return;
				}
				T aligned_data[1024];
				for (idx_t i = 0; i < count; i += 1024) {
					const auto batch_count = MinValue<idx_t>(count - i, 1024);
					const auto read_size = batch_count * width / BITPACK_DLEN;
					memcpy(aligned_data, src.GetCurrentLoc(), read_size);
					BitpackingPrimitives::UnPackBufferWithFrame<T>(data_ptr_cast(dst + i), data_ptr_cast(aligned_data),
					                                               batch_count, width, 0);
					src.UnsafeInc(read_size);
				}
				return;
			}
		}

		if (cast_pointer_to_uint64(src.GetCurrentLoc()) % sizeof(T) == 0) {
			// Fast path: aligned
			BitpackingPrimitives::UnPackBuffer<T>(data_ptr_cast(dst), src.GetCurrentLoc(), count, width);
			src.UnsafeInc(count * width / BITPACK_DLEN);
			return;
		}

		for (idx_t i = 0; i < count; i += BitpackingPrimitives::BITPACKING_ALGORITHM_GROUP_SIZE) {
			const auto next_read = BitpackingPrimitives::BITPACKING_ALGORITHM_GROUP_SIZE * width / BITPACK_DLEN;

			// Buffer for alignment
			T aligned_data[BitpackingPrimitives::BITPACKING_ALGORITHM_GROUP_SIZE];

			// Copy over to aligned buffer
			memcpy(aligned_data, src.GetCurrentLoc(), next_read);

			// Unpack
			BitpackingPrimitives::UnPackBlock<T>(data_ptr_cast(dst), data_ptr_cast(aligned_data), width, true);

			src.UnsafeInc(next_read);
			dst += BitpackingPrimitives::BITPACKING_ALGORITHM_GROUP_SIZE;
		}
	}

	template <class T>
	static void BitUnpackAligned(ByteBuffer &src, T *dst, const idx_t count, const bitpacking_width_t width) {
		CheckWidth(width);
		if (count % BitpackingPrimitives::BITPACKING_ALGORITHM_GROUP_SIZE != 0) {
			throw InvalidInputException("Aligned bitpacking count must be a multiple of %llu",
			                            BitpackingPrimitives::BITPACKING_ALGORITHM_GROUP_SIZE);
		}
		const auto read_size = count * width / BITPACK_DLEN;
		src.Available(read_size); // check if buffer has enough space available once
		BitUnpackAlignedInternal(src, dst, count, width);
	}

	static void SkipAligned(ByteBuffer &src, const idx_t count, const bitpacking_width_t width) {
		CheckWidth(width);
		if (count % BitpackingPrimitives::BITPACKING_ALGORITHM_GROUP_SIZE != 0) {
			throw InvalidInputException("Aligned bitpacking count must be a multiple of %llu",
			                            BitpackingPrimitives::BITPACKING_ALGORITHM_GROUP_SIZE);
		}
		const auto read_size = count * width / BITPACK_DLEN;
		src.Inc(read_size);
	}

	//===--------------------------------------------------------------------===//
	// Zigzag and varint, through EncodingUtil
	//===--------------------------------------------------------------------===//
public:
	template <class UNSIGNED>
	static typename std::enable_if<std::is_unsigned<UNSIGNED>::value, typename std::make_signed<UNSIGNED>::type>::type
	ZigzagToInt(UNSIGNED x) {
		return EncodingUtil::ZigZagDecode(x);
	}

	template <typename SIGNED>
	static typename std::enable_if<std::is_signed<SIGNED>::value, typename std::make_unsigned<SIGNED>::type>::type
	IntToZigzag(SIGNED x) {
		return EncodingUtil::ZigZagEncode(x);
	}

	template <class T>
	static T VarintDecode(ByteBuffer &buf) {
		buf.Available(1);
		const auto data = buf.GetCurrentLoc();
		if (!(*data & 0x80)) {
			const T result = *data;
			buf.UnsafeInc(1);
			return result;
		}
		T result;
		const auto size = EncodingUtil::TryDecodeUnsignedLEB128(data, buf.GetRemaining(), result);
		if (size == 0) {
			buf.Available(EncodingUtil::MaxLEB128Size<T>());
			throw std::runtime_error("Varint-decoding found too large number");
		}
		buf.UnsafeInc(size);
		return result;
	}
};
} // namespace duckdb

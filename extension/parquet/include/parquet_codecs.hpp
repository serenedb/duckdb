//===----------------------------------------------------------------------===//
//                         DuckDB
//
// parquet_codecs.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/formats/block_codecs.hpp"
#include "parquet_types.h"

namespace duckdb {

inline bool TryGetParquetBlockCodec(duckdb_parquet::CompressionCodec::type codec, BlockCodec &result) {
	switch (codec) {
	case duckdb_parquet::CompressionCodec::GZIP:
		result = BlockCodec::GZIP;
		return true;
	case duckdb_parquet::CompressionCodec::LZ4_RAW:
		result = BlockCodec::LZ4;
		return true;
	case duckdb_parquet::CompressionCodec::LZ4:
		result = BlockCodec::LZ4_HADOOP;
		return true;
	case duckdb_parquet::CompressionCodec::SNAPPY:
		result = BlockCodec::SNAPPY;
		return true;
	case duckdb_parquet::CompressionCodec::ZSTD:
		result = BlockCodec::ZSTD;
		return true;
	case duckdb_parquet::CompressionCodec::BROTLI:
		result = BlockCodec::BROTLI;
		return true;
	default:
		return false;
	}
}

inline const char *ParquetCodecName(BlockCodec codec) {
	switch (codec) {
	case BlockCodec::GZIP:
		return "GZIP";
	case BlockCodec::LZ4:
	case BlockCodec::LZ4_HADOOP:
		return "LZ4";
	case BlockCodec::SNAPPY:
		return "Snappy";
	case BlockCodec::ZSTD:
		return "ZSTD";
	case BlockCodec::BROTLI:
		return "Brotli";
	default:
		throw InternalException("Parquet stores no blocks with this codec");
	}
}

inline duckdb_parquet::CompressionCodec::type ParquetCompressionCodec(BlockCodec codec) {
	switch (codec) {
	case BlockCodec::GZIP:
		return duckdb_parquet::CompressionCodec::GZIP;
	case BlockCodec::LZ4:
		return duckdb_parquet::CompressionCodec::LZ4_RAW;
	case BlockCodec::SNAPPY:
		return duckdb_parquet::CompressionCodec::SNAPPY;
	case BlockCodec::ZSTD:
		return duckdb_parquet::CompressionCodec::ZSTD;
	case BlockCodec::BROTLI:
		return duckdb_parquet::CompressionCodec::BROTLI;
	default:
		throw InternalException("Parquet writes no blocks with this codec");
	}
}

} // namespace duckdb

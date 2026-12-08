//===----------------------------------------------------------------------===//
//                         DuckDB
//
// parser_packrat.hpp
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/common.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/arena_containers/arena_vector.hpp"

namespace duckdb {
class ParseResult;

struct ParserPackratEntry {
	bool success = false;
	idx_t token_index_after = 0;
	idx_t max_token_index_seen = 0;
	optional_ptr<ParseResult> result;
};

class ParserPackratCache {
public:
	ParserPackratCache(ArenaAllocator &arena, idx_t first_token, idx_t slot_count);

	optional_ptr<const ParserPackratEntry> Lookup(idx_t slot, idx_t token_index) const {
		if (token_index < first_token || slot >= slot_count) {
			return nullptr;
		}
		auto offset = token_index - first_token;
		auto row = offset / BLOCK_TOKENS;
		if (row >= row_count) {
			return nullptr;
		}
		auto block = blocks[row * slot_count + slot];
		auto index = offset % BLOCK_TOKENS;
		if (!block || !((block->cached >> index) & 1)) {
			return nullptr;
		}
		return block->Entry(index);
	}
	void Store(idx_t slot, idx_t token_index, const ParserPackratEntry &entry);

private:
	static constexpr idx_t BLOCK_TOKENS = 32;

	struct Block {
		Block() : cached(0) {
		}

		uint32_t cached;
		alignas(ParserPackratEntry) data_t entries[BLOCK_TOKENS * sizeof(ParserPackratEntry)];

		ParserPackratEntry &Entry(idx_t index) {
			return reinterpret_cast<ParserPackratEntry *>(entries)[index];
		}
		const ParserPackratEntry &Entry(idx_t index) const {
			return reinterpret_cast<const ParserPackratEntry *>(entries)[index];
		}
	};
	static_assert(BLOCK_TOKENS == 32, "Block::cached holds one bit per token");

private:
	ArenaAllocator &arena;
	arena_vector<optional_ptr<Block>> blocks;
	idx_t first_token;
	idx_t slot_count;
	idx_t row_count = 0;
};

} // namespace duckdb

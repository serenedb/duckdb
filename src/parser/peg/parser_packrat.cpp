#include "duckdb/parser/peg/parser_packrat.hpp"

namespace duckdb {

ParserPackratCache::ParserPackratCache(ArenaAllocator &arena_p, idx_t first_token_p, idx_t slot_count_p)
    : arena(arena_p), blocks(arena_p), first_token(first_token_p), slot_count(slot_count_p) {
}

void ParserPackratCache::Store(idx_t slot, idx_t token_index, const ParserPackratEntry &entry) {
	if (token_index < first_token || slot >= slot_count) {
		return;
	}
	auto offset = token_index - first_token;
	auto row = offset / BLOCK_TOKENS;
	if (row >= row_count) {
		row_count = row + 1;
		blocks.resize(row_count * slot_count);
	}
	auto &block = blocks[row * slot_count + slot];
	if (!block) {
		block = arena.Make<Block>();
	}
	auto index = offset % BLOCK_TOKENS;
	auto bit = uint32_t(1) << index;
	if (block->cached & bit) {
		return;
	}
	new (&block->Entry(index)) ParserPackratEntry(entry);
	block->cached |= bit;
}

} // namespace duckdb

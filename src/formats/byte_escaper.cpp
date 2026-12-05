#include "duckdb/formats/byte_escaper.hpp"

namespace duckdb {

idx_t ByteSet::Find(std::string_view field, idx_t from) const {
	return FindSpecial(field, from, *this);
}

} // namespace duckdb

#pragma once

namespace duckdb {
struct TruncateOptions {
	bool restart_identity = false;
	bool cascade = false;
};
} // namespace duckdb

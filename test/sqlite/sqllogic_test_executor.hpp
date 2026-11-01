//===----------------------------------------------------------------------===//
//                         DuckDB
//
// sqllogic_test_executor.hpp
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/file_system.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/string.hpp"
#include "duckdb/common/vector.hpp"

#include <functional>
#include <istream>

namespace duckdb {

struct SQLLogicTestStats {
	idx_t skip_mode = 0;
	vector<string> partial_skip_reasons;
};

void ListFilesRecursive(FileSystem &fs, const string &path, const std::function<void(const string &)> &callback);
bool IsSQLLogicTest(const string &path);
string SQLTestTags(const string &path);
bool IsExcludedSQLiteLogicTest(const string &path);

SQLLogicTestStats RunSQLLogicTestFile(const string &name, bool auto_switch_test_dir, bool output_sql,
                                      optional_ptr<std::istream> input = nullptr);

} // namespace duckdb

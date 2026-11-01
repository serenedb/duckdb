#define CATCH_CONFIG_RUNNER
#include "catch.hpp"

#include "debug_fs_extension.hpp"
#include "duckdb/common/string_util.hpp"
#include "sqlite/sqllogic_test_executor.hpp"
#include "sqlite/sqllogic_test_runner.hpp"
#include "test_config.hpp"
#include "test_helpers.hpp"
#include "test_reporter.hpp"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <unordered_set>

using namespace duckdb;

namespace {

class CatchTestReporter : public TestReporter {
public:
	void Fail(const string &message, const string &file, idx_t line) override {
		if (file.empty()) {
			FAIL(message);
		}
		FAIL_LINE(file, NumericCast<int>(line), message);
	}
	using TestReporter::Fail;

	void Skip(const string &reason) override {
		TestReporter::Skip(reason);
		Catch::getResultCapture().skipTestDuringRun(reason);
	}

	void Assertion() override {
		TestReporter::Assertion();
		REQUIRE(true);
	}

	string CurrentTestName() override {
		return Catch::getResultCapture().getCurrentTestName();
	}
};

struct TempDirReclaimer {
	~TempDirReclaimer() {
		DestroyTempDir(success);
	}

	bool success = false;
};

enum class SQLLogicTestRoot : uint8_t { SQLITE, CORE, EXTENSION };

constexpr const char *STDIN_TEST_NAME = "<stdin>";

string NormalizeTestPath(const string &path) {
	return StringUtil::Replace(path, "\\", "/");
}

bool PathStartsWith(const string &path, const string &prefix) {
	if (prefix.empty() || !StringUtil::StartsWith(path, prefix)) {
		return false;
	}
	return path.size() == prefix.size() || path[prefix.size()] == '/';
}

string SQLiteTestRoot(FileSystem &fs) {
	return fs.JoinPath("third_party", "sqllogictest", "test");
}

bool OutputSQL() {
	return Catch::getCurrentContext().getConfig()->outputSQL();
}

template <bool AUTO_SWITCH_TEST_DIR>
void RunSQLLogicTestCase() {
	RunSQLLogicTestFile(Catch::getResultCapture().getCurrentTestName(), AUTO_SWITCH_TEST_DIR, OutputSQL());
}

void RunSQLLogicTestFromStdin() {
	RunSQLLogicTestFile(STDIN_TEST_NAME, false, OutputSQL(), &std::cin);
}

void RegisterSQLLogicTest(const string &path, SQLLogicTestRoot root) {
	auto name = NormalizeTestPath(path);
	if (TestConfiguration::Get().ShouldSkipTest(name)) {
		return;
	}
	if (root == SQLLogicTestRoot::SQLITE && IsExcludedSQLiteLogicTest(name)) {
		return;
	}
	auto tags = root == SQLLogicTestRoot::SQLITE ? string("[sqlitelogic][.]") : SQLTestTags(name);
	void (*test_function)() =
	    root == SQLLogicTestRoot::EXTENSION ? &RunSQLLogicTestCase<true> : &RunSQLLogicTestCase<false>;
	REGISTER_TEST_CASE(test_function, name, tags);
}

void RegisterSQLLogicTests(FileSystem &fs, const string &directory, SQLLogicTestRoot root) {
	if (!fs.DirectoryExists(directory)) {
		return;
	}
	ListFilesRecursive(fs, directory, [&](const string &path) {
		if (IsSQLLogicTest(path)) {
			RegisterSQLLogicTest(path, root);
		}
	});
}

bool TryReadExactSQLLogicTestFilter(const vector<string> &input_files, vector<string> &test_paths, string &error) {
	if (input_files.empty()) {
		return false;
	}
	auto &fs = TestLocalFileSystem();
	unordered_set<string> seen_paths;
	for (auto &input_file : input_files) {
		std::ifstream file(input_file.c_str());
		if (!file.is_open()) {
			return false;
		}
		string line;
		while (std::getline(file, line)) {
			StringUtil::Trim(line);
			if (line.empty() || line[0] == '#') {
				continue;
			}
			if (!IsSQLLogicTest(line)) {
				return false;
			}
			if (!fs.FileExists(line)) {
				error = "Unable to find sqllogictest file from -f/--input-file: " + line;
				return true;
			}
			if (seen_paths.insert(line).second) {
				test_paths.push_back(line);
			}
		}
	}
	return !test_paths.empty();
}

} // namespace

namespace duckdb {

void RegisterSqllogictests() {
	auto &fs = TestLocalFileSystem();
	RegisterSQLLogicTests(fs, SQLiteTestRoot(fs), SQLLogicTestRoot::SQLITE);
	RegisterSQLLogicTests(fs, "test", SQLLogicTestRoot::CORE);
	for (auto &directory : LoadedExtensionTestPaths()) {
		RegisterSQLLogicTests(fs, directory, SQLLogicTestRoot::EXTENSION);
	}
}

void RegisterSqllogictests(const vector<string> &test_paths) {
	auto &fs = TestLocalFileSystem();
	auto sqlite_root = NormalizeTestPath(SQLiteTestRoot(fs));
	vector<string> extension_roots;
	for (auto &directory : LoadedExtensionTestPaths()) {
		extension_roots.push_back(NormalizeTestPath(directory));
	}
	for (auto &path : test_paths) {
		auto name = NormalizeTestPath(path);
		auto root = SQLLogicTestRoot::CORE;
		if (PathStartsWith(name, sqlite_root)) {
			root = SQLLogicTestRoot::SQLITE;
		} else {
			for (auto &extension_root : extension_roots) {
				if (PathStartsWith(name, extension_root)) {
					root = SQLLogicTestRoot::EXTENSION;
					break;
				}
			}
		}
		RegisterSQLLogicTest(path, root);
	}
}

void RegisterSqllogictestStdin() {
	REGISTER_TEST_CASE(RunSQLLogicTestFromStdin, STDIN_TEST_NAME, "[sqlitelogic][stdin]");
}

} // namespace duckdb

int main(int argc_in, char *argv[]) {
	string test_directory = TestRootDirectory();

	static CatchTestReporter catch_reporter;
	TestReporter::Set(catch_reporter);
	SetStaticExtensionLoader([](DuckDB &db) { db.LoadStaticExtension<DebugFsExtension>(); });

	auto &test_config = TestConfiguration::Get();
	try {
		test_config.Initialize();
	} catch (std::exception &ex) {
		fprintf(stderr, "%s\n", ex.what());
		return 1;
	}
	bool use_stdin = false;
	vector<string> input_files;
	unordered_set<idx_t> input_file_arg_indices;

	idx_t argc = NumericCast<idx_t>(argc_in);
	int new_argc = 0;
	auto new_argv = duckdb::unique_ptr<char *[]>(new char *[argc]);
	for (idx_t i = 0; i < argc; i++) {
		string argument(argv[i]);
		if (argument == "--test-dir") {
			if (i + 1 >= argc) {
				fprintf(stderr, "--test-dir expected a directory\n");
				return 1;
			}
			test_directory = string(argv[++i]);
		} else if (argument == "--stdin") {
			use_stdin = true;
		} else {
			try {
				if (!test_config.ParseArgument(argument, argc, argv, i)) {
					if ((argument == "-f" || argument == "--input-file") && i + 1 < argc) {
						input_files.push_back(TestMakeAbsolute(argv[i + 1], TestGetCurrentDirectory()));
						input_file_arg_indices.insert(NumericCast<idx_t>(new_argc));
						input_file_arg_indices.insert(NumericCast<idx_t>(new_argc + 1));
					}
					new_argv[new_argc] = argv[i];
					new_argc++;
				}
			} catch (std::exception &ex) {
				fprintf(stderr, "%s\n", ex.what());
				return 1;
			}
		}
	}

	string env_error;
	if (!ValidateEnvPassthrough(env_error) || !test_config.ValidateTestEnv(env_error)) {
		fprintf(stderr, "%s\n", env_error.c_str());
		return 1;
	}

	idx_t input_file_index = 0;
	for (int i = 0; i < new_argc; i++) {
		if (input_file_arg_indices.find(NumericCast<idx_t>(i)) != input_file_arg_indices.end()) {
			new_argv[++i] = &input_files[input_file_index++][0];
		}
	}
	test_config.ChangeWorkingDirectory(test_directory);

	vector<string> exact_sqllogic_tests;
	string exact_sqllogic_error;
	bool exact_sqllogic_filter =
	    TryReadExactSQLLogicTestFilter(input_files, exact_sqllogic_tests, exact_sqllogic_error);
	if (!exact_sqllogic_error.empty()) {
		fprintf(stderr, "%s\n", exact_sqllogic_error.c_str());
		return 1;
	}
	string exact_sqllogic_test_filter = "*";
	if (exact_sqllogic_filter) {
		int filtered_argc = 0;
		for (int i = 0; i < new_argc; i++) {
			if (input_file_arg_indices.find(NumericCast<idx_t>(i)) != input_file_arg_indices.end()) {
				continue;
			}
			new_argv[filtered_argc++] = new_argv[i];
		}
		new_argv[filtered_argc++] = &exact_sqllogic_test_filter[0];
		new_argc = filtered_argc;
	}

	string prep_error;
	if (!PrepareTempDir(prep_error)) {
		fprintf(stderr, "Failed to prepare temp directory: %s\n", prep_error.c_str());
		return 1;
	}
	TempDirReclaimer temp_dir_reclaimer;

	test_config.UpdateEnvironment();

	string data_dir_error;
	if (!test_config.ValidateDataDirs(data_dir_error)) {
		fprintf(stderr, "%s\n", data_dir_error.c_str());
		return 1;
	}

	if (!test_config.GetKeepHome()) {
		auto home_dir = TestMakeAbsolute(GetTempDirHome(), TestGetCurrentDirectory());
#ifdef DUCKDB_WINDOWS
		if (_putenv_s("USERPROFILE", home_dir.c_str()) != 0) {
			fprintf(stderr, "Failed to set USERPROFILE environment variable\n");
			return 1;
		}
#else
		if (setenv("HOME", home_dir.c_str(), 1) != 0) {
			fprintf(stderr, "Failed to set HOME environment variable\n");
			return 1;
		}
#endif
	}

	if (use_stdin || exact_sqllogic_filter || test_config.GetSkipCompiledTests()) {
		Catch::getMutableRegistryHub().clearTests();
	}
	if (use_stdin) {
		RegisterSqllogictestStdin();
	} else if (exact_sqllogic_filter) {
		RegisterSqllogictests(exact_sqllogic_tests);
	} else {
		RegisterSqllogictests();
	}
	int result = Catch::Session().run(new_argc, new_argv.get());

	auto failures_summary = FailureSummary::GetFailureSummary();
	if (!failures_summary.empty()) {
		auto description = test_config.GetDescription();
		if (!description.empty()) {
			std::cerr << "\n====================================================" << std::endl;
			std::cerr << "====================  TEST INFO  ===================" << std::endl;
			std::cerr << "====================================================\n" << std::endl;
			std::cerr << description << std::endl;
		}
		std::cerr << "\n====================================================" << std::endl;
		std::cerr << "================  FAILURES SUMMARY  ================" << std::endl;
		std::cerr << "====================================================\n" << std::endl;
		std::cerr << failures_summary;
	}
	auto skip_reason_summary = SQLLogicTestRunner::GetSkipReasonSummary();
	if (!skip_reason_summary.empty()) {
		std::cerr << "\n"
		          << "Skipped tests for the following reasons:" << std::endl;
		std::cerr << skip_reason_summary;
	}

	temp_dir_reclaimer.success = result == 0;
	return result;
}

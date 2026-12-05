#include "catch.hpp"
#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/virtual_file_system.hpp"
#include "test_helpers.hpp"

#include <fstream>

using namespace duckdb;

namespace {

constexpr const char *SHORT_READ_PATH = "short-read://rows.csv";
constexpr int64_t SHORT_READ_BYTES = 7;

class ShortReadFileSystem : public LocalFileSystem {
public:
	explicit ShortReadFileSystem(string local_path_p) : local_path(std::move(local_path_p)) {
	}

	string GetName() const override {
		return "ShortReadFileSystem";
	}

	bool CanHandleFile(const string &path) override {
		return path == SHORT_READ_PATH;
	}

	FileExistence TryFileExists(Context &context, const string &, optional_ptr<ErrorData> error) override {
		return LocalFileSystem::TryFileExists(context, local_path, error);
	}

	vector<OpenFileInfo> Glob(Context &, const string &path) override {
		return {OpenFileInfo(path)};
	}

	unique_ptr<FileHandle> OpenFile(Context &context, const string &, FileOpenFlags flags) override {
		return LocalFileSystem::OpenFile(context, local_path, flags);
	}

	int64_t Read(FileHandle &handle, void *buffer, int64_t nr_bytes) override {
		return LocalFileSystem::Read(handle, buffer, MinValue(nr_bytes, SHORT_READ_BYTES));
	}

private:
	const string local_path;
};

void AppendUtf16Le(string &out, const std::u16string &text) {
	for (const char16_t unit : text) {
		out += static_cast<char>(unit & 0xFF);
		out += static_cast<char>(unit >> 8);
	}
}

} // namespace

TEST_CASE("A UTF-16 CSV read in short pieces decodes characters split across reads", "[csv]") {
	DuckDB db(nullptr);
	Connection con(db);
	const auto local_path = TestCreatePath("short_reads.csv");
	string bytes;
	AppendUtf16Le(bytes, u"\uFEFFi,s\n");
	for (idx_t i = 0; i < 1000; i++) {
		AppendUtf16Le(bytes, std::u16string(u"") + static_cast<char16_t>(u'0' + i % 10) + u",é\U0001F600x\n");
	}
	{
		std::ofstream file(local_path, std::ios::binary);
		file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
	}
	VirtualFileSystem::Get(*con.context).RegisterSubSystem(make_uniq<ShortReadFileSystem>(local_path));
	for (const string encoding : {"utf-16le", "utf-16"}) {
		auto result = con.Query(StringUtil::Format(
		    "SELECT count(*), count(*) FILTER (WHERE s = 'é\U0001F600x') FROM read_csv('%s', encoding = '%s', "
		    "header = true, columns = {'i': 'INTEGER', 's': 'VARCHAR'})",
		    SHORT_READ_PATH, encoding));
		REQUIRE(CHECK_COLUMN(result, 0, {1000}));
		REQUIRE(CHECK_COLUMN(result, 1, {1000}));
	}
}

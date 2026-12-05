#pragma once

#include "duckdb.hpp"

namespace duckdb {

class MarkdownExtension : public Extension {
public:
	void Load(ExtensionLoader &loader) override;
	std::string Name() override;
	std::string Version() const override;
};

// Register Markdown copy functions
void RegisterMarkdownCopyFunctions(ExtensionLoader &loader);

} // namespace duckdb

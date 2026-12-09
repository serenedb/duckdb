//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/function/replacement_scan.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/common.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/common/file_name_extensions.hpp"
#include "duckdb/catalog/catalog_entry_retriever.hpp"

namespace duckdb {

class ClientContext;
class TableRef;

struct ReplacementScanData {
public:
	virtual ~ReplacementScanData() {
	}

public:
	template <class TARGET>
	TARGET &Cast() {
		DynamicCastCheck<TARGET>(this);
		return reinterpret_cast<TARGET &>(*this);
	}
	template <class TARGET>
	const TARGET &Cast() const {
		DynamicCastCheck<TARGET>(this);
		return reinterpret_cast<const TARGET &>(*this);
	}
};

struct ReplacementScanInput {
public:
	ReplacementScanInput(QualifiedName name_p, CatalogEntryRetriever &retriever_p)
	    : name(std::move(name_p)), catalog_name(name.Catalog().GetIdentifierName()),
	      schema_name(name.Schema().GetIdentifierName()), table_name(name.Name().GetIdentifierName()),
	      retriever(retriever_p) {
	}

public:
	//! The (optionally qualified) name being looked up
	QualifiedName name;
	//! Backwards-compatible accessors pointing into the QualifiedName above
	const string &catalog_name;
	const string &schema_name;
	const string &table_name;
	CatalogEntryRetriever &retriever;
};

typedef unique_ptr<TableRef> (*replacement_scan_t)(ClientContext &context, ReplacementScanInput &input,
                                                   optional_ptr<ReplacementScanData> data);

//! Replacement table scans are automatically attempted when a table name cannot be found in the schema
//! This allows you to do e.g. SELECT * FROM 'filename.csv', and automatically convert this into a CSV scan
struct ReplacementScan {
	explicit ReplacementScan(replacement_scan_t function, unique_ptr<ReplacementScanData> data_p = nullptr)
	    : function(function), data(std::move(data_p)) {
	}

	static bool CanReplace(const string &table_name, const vector<string> &extensions) {
		auto format = ParseFileNameExtensions(table_name).format;
		for (auto &extension : extensions) {
			if (format == extension) {
				return true;
			}
		}

		return false;
	}

	static string GetFullPath(const string &catalog, const string &schema, const string &table) {
		string table_name = catalog;
		if (!schema.empty()) {
			table_name += (!table_name.empty() ? "." : "") + schema;
		}
		table_name += (!table_name.empty() ? "." : "") + table;
		return table_name;
	}

	//! Joins every component of the name, which can be qualified deeper than [catalog, schema]
	static string GetFullPath(const QualifiedName &name) {
		string table_name;
		for (auto &component : name.Path()) {
			if (component.empty()) {
				continue;
			}
			table_name += (!table_name.empty() ? "." : "") + component.GetIdentifierName();
		}
		return table_name;
	}

	static string GetFullPath(ReplacementScanInput &input) {
		return GetFullPath(input.name);
	}

	replacement_scan_t function;
	unique_ptr<ReplacementScanData> data;
};

} // namespace duckdb

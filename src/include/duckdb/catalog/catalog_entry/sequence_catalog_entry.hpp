//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/catalog/catalog_entry/sequence_catalog_entry.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/catalog/standard_entry.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/parser/parsed_data/create_sequence_info.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/alter_sequence_info.hpp"
#include "duckdb/common/optional.hpp"
#include "duckdb/common/unordered_map.hpp"

namespace duckdb {
class DuckTransaction;
class SequenceCatalogEntry;

struct SequenceValue {
	SequenceCatalogEntry *entry;
	uint64_t usage_count;
	int64_t counter;
	optional<int64_t> last_value;
};

struct SequenceRun {
	int64_t At(idx_t offset) const {
		return static_cast<int64_t>(static_cast<uint64_t>(first) + offset * static_cast<uint64_t>(increment));
	}

	int64_t first = 0;
	int64_t increment = 0;
	idx_t count = 0;
};

struct SequenceData {
	explicit SequenceData(const CreateSequenceInfo &info);

	int64_t Successor(int64_t value) const;
	int64_t ExhaustedCounter() const;
	bool IsExhausted() const;
	uint64_t BlockSize() const;
	uint64_t ValuesAfter(int64_t value) const;

	//! The amount of times the sequence has been used
	uint64_t usage_count;
	//! The sequence counter
	int64_t counter;
	//! The most recently returned value
	optional<int64_t> last_value;
	//! The increment value
	int64_t increment;
	//! The start_value of the sequence
	int64_t start_value;
	//! The minimum value of the sequence
	int64_t min_value;
	//! The maximum value of the sequence
	int64_t max_value;
	//! Whether or not the sequence cycles
	bool cycle;
	uint64_t cache;
};

//! The state of a sequence: shared by all versions of the catalog entry, so that altering the entry (e.g. setting a
//! comment) does not fork the counter
struct SequenceState {
	explicit SequenceState(const SequenceData &data_p) : data(data_p), reserved_usage_count(data_p.usage_count) {
	}

	//! Lock for getting a value on the sequence
	mutable mutex lock;
	mutex log_lock;
	//! Sequence data
	SequenceData data;
	uint64_t reserved_usage_count;
	idx_t generation = 0;
};

struct SequenceBlock {
	SequenceBlock() = default;
	explicit SequenceBlock(const SequenceData &data)
	    : usage_count(data.usage_count), counter(data.counter), last_value(data.last_value) {
	}

	SequenceRun unused;
	uint64_t usage_count = 0;
	int64_t counter = 0;
	optional<int64_t> last_value;
};

struct SequenceSessionValue {
	shared_ptr<SequenceState> state;
	SequenceBlock block;
	optional<int64_t> last;
};

struct SequenceSession {
	static SequenceSession &Get(ClientContext &context);

	mutex lock;
	unordered_map<idx_t, SequenceSessionValue> values;
	optional_idx last_used;
};

//! A sequence catalog entry
class SequenceCatalogEntry : public StandardEntry {
public:
	static constexpr const CatalogType Type = CatalogType::SEQUENCE_ENTRY;
	static constexpr const char *Name = "sequence";

public:
	//! Create a real TableCatalogEntry and initialize storage for it
	SequenceCatalogEntry(Catalog &catalog, SchemaCatalogEntry &schema, CreateSequenceInfo &info);
	~SequenceCatalogEntry() override;

public:
	unique_ptr<CatalogEntry> Copy(ClientContext &context) const override;
	unique_ptr<CreateInfo> GetInfo() const override;
	unique_ptr<CatalogEntry> AlterEntry(ClientContext &context, AlterInfo &info) override;
	void SetAsRoot(optional_ptr<CatalogTransaction> transaction, optional_ptr<CatalogEntry> previous) override;
	void Rollback(CatalogEntry &prev_entry) override;

	SequenceData GetData() const;
	int64_t CurrentValue(SequenceSession &session) const;
	SequenceRun NextValues(optional_ptr<DuckTransaction> transaction, SequenceSession &session, idx_t count);
	int64_t SetValue(optional_ptr<DuckTransaction> transaction, SequenceSession &session, int64_t value,
	                 bool is_called);
	void ReplayValue(uint64_t usage_count, int64_t counter, optional<int64_t> last_value);
	//! Derive the last value from the counter - storage versions prior to v2.0.0 do not store it
	void DeriveLastValue();

	string ToSQL() const override;

	optional_idx owner_column;

private:
	bool IsPerSession() const;
	bool IsCommitted() const;
	bool LogsValues() const;
	idx_t LogAheadCount() const;
	void ThrowIfSuperseded() const;
	[[noreturn]] void ThrowLimitReached() const;
	SequenceData Restarted(RestartSequenceInfo &info) const;
	optional<int64_t> CounterAfter(const SequenceData &data, int64_t value) const;
	SequenceRun Take(SequenceData &data, idx_t count) const;
	SequenceData Ahead(SequenceData data, idx_t count) const;
	SequenceBlock Fetch(idx_t count);
	SequenceBlock FetchLocked(idx_t count);
	void Cover(uint64_t usage_count);
	void AppendReservation(const SequenceData &target);
	void PushUsage(optional_ptr<DuckTransaction> transaction, const SequenceBlock &block);

private:
	//! The sequence state (shared with the other versions of this entry)
	shared_ptr<SequenceState> state;
	idx_t generation = 0;
	shared_ptr<SequenceState> replaced;
	idx_t replaced_generation = 0;
};
} // namespace duckdb

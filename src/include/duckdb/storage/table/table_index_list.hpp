//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/storage/table/table_index_list.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/enums/index_removal_type.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/shared_ptr_ipp.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/storage/table/index_entry.hpp"
#include "duckdb/execution/index/bound_index.hpp"
#include "duckdb/execution/index/index_type_set.hpp"
#include "duckdb/storage/index.hpp"

namespace duckdb {

enum class ForeignKeyType : uint8_t;

class ConflictManager;
class ConflictInfo;
class IndexEntry;
class TableIndexList;
template <class TARGET>
class IndexReadHandle;
template <class TARGET>
class IndexWriteHandle;
class IndexBinder;
struct IndexStorageInfo;
struct DataTableInfo;
struct IndexCheckpointResult;
template <class T>
class TableIndexIterationHelper;
class TableIndexWriter;

struct IndexCheckpointInfos {
	vector<shared_ptr<const IndexStorageInfo>> storage_infos;
	vector<shared_ptr<IndexEntry>> entries;
};

class TableIndexList {
public:
	~TableIndexList();

	//! Iterates over shared ownership of stable index entries while holding the entry-list lock.
	TableIndexIterationHelper<shared_ptr<IndexEntry>> IndexEntries() const;
	//! Same as IndexEntries(), skipping the entries of indexes that are being built.
	TableIndexIterationHelper<shared_ptr<IndexEntry>> BuiltIndexEntries() const;
	//! Adds an index entry to the list of index entries, and returns it.
	shared_ptr<IndexEntry> AddIndex(unique_ptr<Index> index, idx_t index_oid, ConstraintCheckMode check_mode);
	//! Adds the entry of an index being built (requires the commit lock)
	shared_ptr<IndexEntry> AddBuildingIndex(const BoundIndex &index_template, transaction_t build_commit,
	                                        transaction_t build_transaction);
	//! Returns the entry being built by the transaction, if any
	shared_ptr<IndexEntry> FindBuildingIndex(transaction_t build_transaction) const;
	//! Removes the entry if it is still being built
	void RemoveBuildingIndex(const IndexEntry &entry);
	//! Returns the number of indexes that are not being built
	idx_t CountBuiltIndexes() const;
	//! Initializes the transaction-local delete and append indexes.
	void InitializeLocalIndexes(TableIndexList &delete_indexes, TableIndexList &append_indexes,
	                            optional_ptr<const unordered_set<idx_t>> dropped_indexes) const;
	//! Appends a chunk to all index entries.
	void Append(DataChunk &chunk, Vector &row_ids);
	//! Appends a table chunk with generated row IDs, using delete and checkpoint indexes where required.
	ErrorData Append(optional_ptr<TableIndexList> delete_indexes, DataChunk &chunk, row_t row_start,
	                 IndexAppendMode append_mode, optional_idx active_checkpoint,
	                 optional_ptr<const unordered_set<idx_t>> dropped_indexes);
	ErrorData FinishAppend(optional_ptr<const unordered_set<idx_t>> dropped_indexes);
	//! Reverts an append to the index entries that are not dropped.
	void RevertAppend(DataChunk &chunk, Vector &row_ids, optional_ptr<const unordered_set<idx_t>> dropped_indexes);
	//! Reverts an append with generated row IDs starting at row_start.
	void RevertAppend(DataChunk &chunk, row_t row_start, optional_ptr<const unordered_set<idx_t>> dropped_indexes);
	//! Appends deleted rows to all unique indexes.
	void AppendToDeleteIndexes(DataChunk &chunk, Vector &row_ids);
	//! Applies a removal or removal rollback to the index entries added before the bound.
	void RemoveFromIndexes(DataChunk &chunk, Vector &row_ids, IndexRemovalType removal_type,
	                       optional_idx active_checkpoint, VisibilityBound bound,
	                       optional_ptr<const unordered_set<idx_t>> dropped_indexes);
	//! Removes an index entry from the list of index entries and release any storage the index owns.
	void RemoveIndex(idx_t index_oid);
	void RemoveIndexesOnColumn(column_t column_id, const unordered_set<idx_t> &dropped_with_column);
	void SyncColumnLayout(IndexTypeSet &index_types, const vector<idx_t> &old_column_oids,
	                      const vector<idx_t> &new_column_oids);
	void RenameIndex(idx_t index_oid, const Identifier &new_name);
	//! Returns the entry matching the index OID.
	shared_ptr<IndexEntry> FindEntry(const IndexEntry &index) const;
	shared_ptr<IndexEntry> FindEntry(idx_t index_oid) const;
	//! Binds unbound indexes possibly present after loading an extension. An index whose stored keys bind to other
	//! types here is refused, or left unbound when skip_mismatched_keys is set, for a read that can do without it.
	//! An index is bound from its catalog entry as the transaction of the context sees it, which renames keep current;
	//! an index whose entry the transaction does not see stays unbound.
	void Bind(ClientContext &context, DataTableInfo &table_info, const optional<string> &index_type = {},
	          bool skip_mismatched_keys = false);
	void Bind(ClientContext &context, TableCatalogEntry &table, const optional<string> &index_type = {},
	          bool skip_mismatched_keys = false);
	//! Returns true, if there are no index entries.
	bool Empty() const {
		return Count() == 0;
	}
	//! Returns the number of index entries.
	idx_t Count() const {
		annotated_lock_guard lock(index_entries_lock);
		return index_entries.size();
	}
	//! Returns true, if there are unbound indexes.
	bool HasUnbound() const {
		annotated_lock_guard lock(index_entries_lock);
		return unbound_count != 0;
	}
	//! Returns true if an unbound index has buffered WAL operations.
	bool HasBufferedReplays() const;
	//! Returns true, if there are unique indexes.
	bool HasUniqueIndexes() const;
	bool HasDeleteIndexes(optional_ptr<const unordered_set<idx_t>> dropped_indexes) const;
	//! Verifies all unique ART indexes that are not deferred, optionally recording conflicts.
	void VerifyUniqueIndexes(optional_ptr<const TableIndexList> delete_indexes, DataChunk &chunk,
	                         optional_ptr<ConflictManager> manager,
	                         optional_ptr<const unordered_set<idx_t>> dropped_indexes) const;
	//! Vacuums all bound indexes.
	void Vacuum();
	//! Rebuilds all indexes with chunks supplied by the scan callback.
	void Rebuild(const IndexRebuildScan &scan);
	//! Verifies the buffers of all bound indexes and their delete deltas.
	void VerifyBuffers() const;
	//! Verifies that no index is updated by the given columns.
	void VerifyUpdate(std::span<const PhysicalIndex> column_ids,
	                  optional_ptr<const unordered_set<idx_t>> dropped_indexes) const;
	//! Returns table storage metadata for the indexes that are not dropped.
	vector<IndexInfo> GetStorageInfo(optional_ptr<const unordered_set<idx_t>> dropped_indexes) const;
	//! Returns the combined in-memory size of all bound indexes.
	idx_t GetInMemorySize() const;
	//! Returns the set of distinct index types across all bound indexes.
	unordered_set<string> DistinctIndexTypes() const;
	//! Returns true if every index is bound and has the given type (vacuously true for an empty list).
	bool AllIndexesBoundOfType(const string &index_type) const;
	//! Overwrite this list with the other list.
	void Move(TableIndexList &other) DUCKDB_NO_THREAD_SAFETY_ANALYSIS {
		D_ASSERT(this != &other);
		annotated_unique_lock lock(index_entries_lock, std::defer_lock);
		annotated_unique_lock other_lock(other.index_entries_lock, std::defer_lock);
		std::lock(lock, other_lock);
		D_ASSERT(index_entries.empty());
		index_entries = std::move(other.index_entries);
		detached_entries = std::move(other.detached_entries);
		unbound_count = other.unbound_count;
		other.unbound_count = 0;
	}
	//! Merge any changes added to deltas during a checkpoint back into the main indexes
	void MergeCheckpointDeltas(optional_idx checkpoint_id) const;
	//! Returns true, if all indexes
	//! Find the foreign key matching the keys.
	shared_ptr<IndexEntry> FindForeignKeyIndex(std::span<const PhysicalIndex> fk_keys, const ForeignKeyType fk_type);
	//! Verify a foreign key constraint.
	void VerifyForeignKey(optional_ptr<const TableIndexList> delete_indexes, std::span<const PhysicalIndex> fk_keys,
	                      DataChunk &chunk, ConflictManager &conflict_manager);
	//! Persist index buffers and install replacements before returning their metadata.
	IndexCheckpointInfos Checkpoint(TableIndexWriter &writer);
	//! Returns the physical table columns of the indexes added before the bound (by default all).
	unordered_set<column_t> GetIndexedColumns(optional_ptr<const unordered_set<idx_t>> dropped_indexes,
	                                          VisibilityBound bound = VisibilityBound::IncludingUncommitted()) const;
	optional<unordered_set<column_t>> GetRemovalColumns(VisibilityBound bound,
	                                                    optional_ptr<const unordered_set<idx_t>> dropped_indexes) const;
	//! Returns the column sets of unique indexes matching the conflict target.
	vector<unordered_set<column_t>>
	GetConflictTargetColumns(const ConflictInfo &conflict_info,
	                         optional_ptr<const unordered_set<idx_t>> dropped_indexes) const;
	unordered_set<column_t> GetDeleteIndexColumns(optional_ptr<const unordered_set<idx_t>> dropped_indexes) const;
	//! Serializes the index matching the OID for the write-ahead log, if it exists.
	unique_ptr<IndexStorageInfo> SerializeToWAL(idx_t index_oid, const StorageVersion version);

public:
	//! Initialize an index_chunk from a table.
	static void InitializeIndexChunk(DataChunk &index_chunk, const vector<LogicalType> &table_types,
	                                 vector<StorageIndex> &mapped_column_ids, DataTableInfo &data_table_info);
	//! Reference the indexed columns of a table chunk.
	static void ReferenceIndexChunk(DataChunk &table_chunk, DataChunk &index_chunk,
	                                vector<StorageIndex> &mapped_column_ids);

private:
	template <class>
	friend class TableIndexIterationHelper;

	void Bind(ClientContext &context, SchemaCatalogEntry &schema, const optional<string> &index_type,
	          bool skip_mismatched_keys);
	static bool IsDropped(const IndexEntry &entry, optional_ptr<const unordered_set<idx_t>> dropped_indexes);

	//! A lock to prevent any concurrent changes to the index entries.
	mutable annotated_mutex index_entries_lock;
	//! The index entries of the table.
	vector<shared_ptr<IndexEntry>> index_entries DUCKDB_GUARDED_BY(index_entries_lock);
	vector<shared_ptr<IndexEntry>> detached_entries DUCKDB_GUARDED_BY(index_entries_lock);
	//! Contains the number of unbound indexes.
	idx_t unbound_count DUCKDB_GUARDED_BY(index_entries_lock) = 0;
};

template <class T>
class TableIndexIterationHelper {
public:
	TableIndexIterationHelper(const TableIndexList &index_list, bool skip_building_p);

private:
	annotated_unique_lock<annotated_mutex> lock;
	const vector<shared_ptr<IndexEntry>> &index_entries;
	bool skip_building;

private:
	class TableIndexIterator {
	public:
		TableIndexIterator(optional_ptr<const vector<shared_ptr<IndexEntry>>> index_entries, bool skip_building_p);

		optional_ptr<const vector<shared_ptr<IndexEntry>>> index_entries;
		optional_idx index;
		bool skip_building;

	public:
		TableIndexIterator &operator++();
		bool operator!=(const TableIndexIterator &other) const;
		T operator*() const;

	private:
		void Advance();
		void SkipBuilding();
	};

public:
	TableIndexIterator begin() { // NOLINT: match stl API
		return TableIndexIterator(&index_entries, skip_building);
	}
	TableIndexIterator end() { // NOLINT: match stl API
		return TableIndexIterator(nullptr, skip_building);
	}
};

template <>
shared_ptr<IndexEntry> TableIndexIterationHelper<shared_ptr<IndexEntry>>::TableIndexIterator::operator*() const;

} // namespace duckdb

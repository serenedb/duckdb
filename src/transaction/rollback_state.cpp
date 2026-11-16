#include "duckdb/transaction/rollback_state.hpp"
#include "duckdb/transaction/append_info.hpp"
#include "duckdb/transaction/delete_info.hpp"
#include "duckdb/transaction/update_info.hpp"

#include "duckdb/storage/table/chunk_info.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/catalog/catalog_set.hpp"
#include "duckdb/transaction/duck_transaction.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/table/update_segment.hpp"
#include "duckdb/storage/table/row_version_manager.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/external_resources_manager.hpp"
#include "duckdb/main/database_manager.hpp"

namespace duckdb {

RollbackState::RollbackState(DuckTransaction &transaction_p, ClientContext &context)
    : transaction(transaction_p), context(context) {
}

void RollbackState::RollbackEntry(UndoFlags type, data_ptr_t data) {
	switch (type) {
	case UndoFlags::CATALOG_ENTRY: {
		// Load and undo the catalog entry.
		auto catalog_entry = Load<CatalogEntry *>(data);
		D_ASSERT(catalog_entry->set);
		auto view = transaction.GetSnapshotView();
		CatalogTransaction catalog_transaction(catalog_entry->ParentCatalog().GetDatabase(), view.transaction_id,
		                                       view.visibility_bound);
		catalog_entry->set->Undo(catalog_transaction, *catalog_entry);
		break;
	}
	case UndoFlags::INSERT_TUPLE: {
		auto info = reinterpret_cast<AppendInfo *>(data);
		// revert the append in the base table
		info->table->GetStorage().RevertAppend(transaction, info->start_row, info->count);
		break;
	}
	case UndoFlags::DELETE_TUPLE:
	case UndoFlags::UPDATE_ROWS: {
		auto info = reinterpret_cast<DeleteInfo *>(data);
		// the rows fall back to the ids they held before the delete or update
		info->version_info->RollbackWrite(info->vector_idx, info->GetStoredRows(), info->count, info->GetPreviousIds(),
		                                  info->previous_id_count);
		break;
	}
	case UndoFlags::UPDATE_TUPLE: {
		auto info = reinterpret_cast<UpdateInfo *>(data);
		info->segment->RollbackUpdate(*info);
		break;
	}
	case UndoFlags::ATTACHED_DATABASE: {
		auto db = Load<AttachedDatabase *>(data);
		DatabaseManager::Get(db->GetDatabase()).RollbackAttach(context, *db);
		break;
	}
	case UndoFlags::SEQUENCE_VALUE:
		break;
	default: // LCOV_EXCL_START
		D_ASSERT(type == UndoFlags::EMPTY_ENTRY);
		break;
	} // LCOV_EXCL_STOP
}

} // namespace duckdb

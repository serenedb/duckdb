#include "duckdb/main/client_data.hpp"
#include "duckdb/common/multi_file/multi_file_list.hpp"

#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/catalog/catalog_entry/sequence_catalog_entry.hpp"
#include "duckdb/common/constants.hpp"
#include "duckdb/common/enums/identifier_case_mode.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/random_engine.hpp"
#include "duckdb/common/serializer/buffered_file_writer.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/query_profiler.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/optimizer/expression_rewriter.hpp"

namespace duckdb {

ClientData::ClientData(ClientContext &context, shared_ptr<AttachedDatabase> shared_temporary_objects)
    : temporary_objects(std::move(shared_temporary_objects)),
      catalog_search_path(make_uniq<CatalogSearchPath>(context)) {
	auto &db = DatabaseInstance::GetDatabase(context);

	default_database = DatabaseManager::Get(db).GetDefaultDatabase();
	if (Settings::Get<PreserveIdentifierCaseSetting>(context) != IdentifierCaseMode::PRESERVE_CASE) {
		prepared_statements = identifier_map_t<shared_ptr<PreparedStatementEntry>>(0, IdentifierHashFunction(true),
		                                                                           IdentifierEquality(true));
	}
	random_engine = make_uniq<RandomEngine>();
	sequence_session = make_uniq<SequenceSession>();

	if (!temporary_objects) {
		temporary_objects = make_shared_ptr<AttachedDatabase>(db, AttachedDatabaseType::TEMP_DATABASE);
		temporary_objects->oid = DatabaseManager::Get(db).NextOid();
		temporary_objects->Initialize();
	}
}

ClientData::~ClientData() {
	// This needs to be destroyed first because PreparedStatementData holds a PhysicalPlan,
	// and the PhysicalPlan holds objects that might rely on the client file system/buffer manager
	prepared_statements.clear();
	if (temporary_objects.use_count() == 1) {
		// otherwise a shared transaction still uses it and the last reference closes it
		temporary_objects->Close(DatabaseCloseAction::SKIP_CHECKPOINT);
	}
}

ClientData &ClientData::Get(ClientContext &context) {
	return *context.client_data;
}

const ClientData &ClientData::Get(const ClientContext &context) {
	return *context.client_data;
}

RandomEngine &RandomEngine::Get(ClientContext &context) {
	return *ClientData::Get(context).random_engine;
}

} // namespace duckdb

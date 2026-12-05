#include "duckdb/main/extension_callback_manager.hpp"
#include "duckdb/parser/parser_extension.hpp"
#include "duckdb/parser/grammar_extension.hpp"
#include "duckdb/parser/peg/compiled_grammar.hpp"
#include "duckdb/parser/peg/dialect_extension.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/planner/operator_extension.hpp"
#include "duckdb/planner/planner_extension.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/planner/extension_callback.hpp"
#include "duckdb/main/profiler_extension.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database.hpp"

namespace duckdb {

struct ExtensionCallbackRegistry {
	//! SQL dialects made available to the PEG parser
	vector<shared_ptr<DialectExtension>> dialect_extensions;
	//! Extensions made to the parser
	vector<ParserExtension> parser_extensions;
	//! Extensions made to the grammar of the main (PEG) parser
	case_insensitive_map_t<shared_ptr<GrammarExtension>> grammar_extensions;
	//! Extensions made to the planner
	vector<PlannerExtension> planner_extensions;
	//! Extensions made to the optimizer
	vector<OptimizerExtension> optimizer_extensions;
	//! Extensions made to binder
	vector<shared_ptr<OperatorExtension>> operator_extensions;
	//! Extensions made to storage
	case_insensitive_map_t<shared_ptr<StorageExtension>> storage_extensions;
	//! Set of callbacks that can be installed by extensions
	vector<shared_ptr<ExtensionCallback>> extension_callbacks;
	//! Pluggable profiler / EXPLAIN tree renderers, keyed by format name
	case_insensitive_map_t<shared_ptr<ProfilerExtension>> profiler_extensions;
};

ExtensionCallbackManager &ExtensionCallbackManager::Get(ClientContext &context) {
	return DBConfig::GetConfig(context).GetCallbackManager();
}

const ExtensionCallbackManager &ExtensionCallbackManager::Get(const ClientContext &context) {
	return DBConfig::GetConfig(context).GetCallbackManager();
}

ExtensionCallbackManager &ExtensionCallbackManager::Get(DatabaseInstance &db) {
	return DBConfig::GetConfig(db).GetCallbackManager();
}

ExtensionCallbackManager::ExtensionCallbackManager() {
	PublishRegistry(make_uniq<ExtensionCallbackRegistry>());
}
ExtensionCallbackManager::~ExtensionCallbackManager() {
}

void ExtensionCallbackManager::AddExtensionSchema(const Identifier &schema) {
	lock_guard<mutex> guard(registry_lock);
	extension_schemas.push_back(schema.GetIdentifierName());
}

vector<string> ExtensionCallbackManager::GetExtensionSchemas() const {
	lock_guard<mutex> guard(registry_lock);
	return extension_schemas;
}

unique_ptr<ExtensionCallbackRegistry> ExtensionCallbackManager::CopyRegistry() const {
	return make_uniq<ExtensionCallbackRegistry>(Current());
}

void ExtensionCallbackManager::PublishRegistry(unique_ptr<ExtensionCallbackRegistry> new_registry) {
	auto &registry = *new_registry;
	registry_versions.push_back(std::move(new_registry));
	callback_registry.store(&registry, std::memory_order_release);
}

const ExtensionCallbackRegistry &ExtensionCallbackManager::Current() const {
	return *callback_registry.load(std::memory_order_acquire);
}

void ExtensionCallbackManager::Register(ParserExtension extension) {
	lock_guard<mutex> guard(registry_lock);
	auto new_registry = CopyRegistry();
	new_registry->parser_extensions.push_back(std::move(extension));
	PublishRegistry(std::move(new_registry));
}

void ExtensionCallbackManager::Register(shared_ptr<GrammarExtension> extension) {
	if (!extension) {
		throw InvalidInputException("Cannot register a null parser extension");
	}
	lock_guard<mutex> guard(registry_lock);
	auto new_registry = CopyRegistry();
	auto name = extension->Name();
	auto res = new_registry->grammar_extensions.emplace(name, std::move(extension));
	if (!res.second) {
		//! FIXME: we'll want to namespace the GrammarExtension with the extension that added it
		throw InvalidInputException(
		    "Can't add GrammarExtension \"%s\", a GrammarExtension by that name already exists");
	}
	PublishRegistry(std::move(new_registry));
	// sessions compare this against their cached grammar's version and recompose when it moved
	++grammar_registry_version;
}

void ExtensionCallbackManager::Register(shared_ptr<DialectExtension> extension) {
	if (!extension) {
		throw InvalidInputException("Cannot register a NULL dialect extension");
	}
	if (extension->Name().empty()) {
		throw InvalidInputException("Dialect name cannot be empty");
	}
	lock_guard<mutex> guard(registry_lock);
	auto new_registry = CopyRegistry();
	for (auto &existing : new_registry->dialect_extensions) {
		if (StringUtil::CIEquals(existing->Name(), extension->Name())) {
			throw InvalidInputException("Dialect \"%s\" is already registered", extension->Name());
		}
	}
	new_registry->dialect_extensions.push_back(std::move(extension));
	PublishRegistry(std::move(new_registry));
}

void ExtensionCallbackManager::Register(PlannerExtension extension) {
	lock_guard<mutex> guard(registry_lock);
	auto new_registry = CopyRegistry();
	new_registry->planner_extensions.push_back(std::move(extension));
	PublishRegistry(std::move(new_registry));
}

void ExtensionCallbackManager::Register(OptimizerExtension extension) {
	lock_guard<mutex> guard(registry_lock);
	auto new_registry = CopyRegistry();
	new_registry->optimizer_extensions.push_back(std::move(extension));
	PublishRegistry(std::move(new_registry));
}

void ExtensionCallbackManager::Register(shared_ptr<OperatorExtension> extension) {
	lock_guard<mutex> guard(registry_lock);
	auto new_registry = CopyRegistry();
	new_registry->operator_extensions.push_back(std::move(extension));
	PublishRegistry(std::move(new_registry));
}

void ExtensionCallbackManager::Register(const string &name, shared_ptr<StorageExtension> extension) {
	lock_guard<mutex> guard(registry_lock);
	auto new_registry = CopyRegistry();
	new_registry->storage_extensions[name] = std::move(extension);
	PublishRegistry(std::move(new_registry));
}

void ExtensionCallbackManager::Register(shared_ptr<ExtensionCallback> extension) {
	lock_guard<mutex> guard(registry_lock);
	auto new_registry = CopyRegistry();
	new_registry->extension_callbacks.push_back(std::move(extension));
	PublishRegistry(std::move(new_registry));
}

void ExtensionCallbackManager::Register(const string &name, shared_ptr<ProfilerExtension> extension) {
	lock_guard<mutex> guard(registry_lock);
	auto new_registry = CopyRegistry();
	new_registry->profiler_extensions[name] = std::move(extension);
	PublishRegistry(std::move(new_registry));
}

template <class T>
ExtensionCallbackIteratorHelper<T>::ExtensionCallbackIteratorHelper(const vector<T> &vec) : vec(vec) {
}

template <class T>
ExtensionCallbackIteratorHelper<T>::~ExtensionCallbackIteratorHelper() {
}

ExtensionCallbackIteratorHelper<shared_ptr<OperatorExtension>> ExtensionCallbackManager::OperatorExtensions() const {
	return ExtensionCallbackIteratorHelper<shared_ptr<OperatorExtension>>(Current().operator_extensions);
}

case_insensitive_map_t<shared_ptr<GrammarExtension>> ExtensionCallbackManager::GrammarExtensions() const {
	return Current().grammar_extensions;
}

ExtensionCallbackIteratorHelper<OptimizerExtension> ExtensionCallbackManager::OptimizerExtensions() const {
	return ExtensionCallbackIteratorHelper<OptimizerExtension>(Current().optimizer_extensions);
}

ExtensionCallbackIteratorHelper<ParserExtension> ExtensionCallbackManager::ParserExtensions() const {
	return ExtensionCallbackIteratorHelper<ParserExtension>(Current().parser_extensions);
}

ExtensionCallbackIteratorHelper<shared_ptr<DialectExtension>> ExtensionCallbackManager::DialectExtensions() const {
	return ExtensionCallbackIteratorHelper<shared_ptr<DialectExtension>>(Current().dialect_extensions);
}

ExtensionCallbackIteratorHelper<PlannerExtension> ExtensionCallbackManager::PlannerExtensions() const {
	return ExtensionCallbackIteratorHelper<PlannerExtension>(Current().planner_extensions);
}

ExtensionCallbackIteratorHelper<shared_ptr<ExtensionCallback>> ExtensionCallbackManager::ExtensionCallbacks() const {
	return ExtensionCallbackIteratorHelper<shared_ptr<ExtensionCallback>>(Current().extension_callbacks);
}

optional_ptr<GrammarExtension> ExtensionCallbackManager::FindGrammarExtension(const string &name) const {
	auto &registry = Current();
	auto entry = registry.grammar_extensions.find(name);
	if (entry == registry.grammar_extensions.end()) {
		return nullptr;
	}
	return entry->second.get();
}

optional_ptr<StorageExtension> ExtensionCallbackManager::FindStorageExtension(const string &name) const {
	auto &registry = Current();
	auto entry = registry.storage_extensions.find(name);
	if (entry == registry.storage_extensions.end()) {
		return nullptr;
	}
	return entry->second.get();
}

optional_ptr<ProfilerExtension> ExtensionCallbackManager::FindProfilerExtension(const string &name) const {
	auto &registry = Current();
	auto entry = registry.profiler_extensions.find(name);
	if (entry == registry.profiler_extensions.end()) {
		return nullptr;
	}
	return entry->second.get();
}

bool ExtensionCallbackManager::HasParserExtensions() const {
	return !Current().parser_extensions.empty();
}

optional_ptr<DialectExtension> ExtensionCallbackManager::GetDialectExtension(const string &name) const {
	auto &registry = Current();
	for (auto &dialect : registry.dialect_extensions) {
		if (StringUtil::CIEquals(dialect->Name(), name)) {
			return dialect.get();
		}
	}
	return nullptr;
}

void OptimizerExtension::Register(DBConfig &config, OptimizerExtension extension) {
	config.GetCallbackManager().Register(std::move(extension));
}

void ParserExtension::Register(DBConfig &config, ParserExtension extension) {
	config.GetCallbackManager().Register(std::move(extension));
}

void GrammarExtension::Register(DatabaseInstance &db, shared_ptr<GrammarExtension> extension) {
	DBConfig::GetConfig(db).GetCallbackManager().Register(std::move(extension));
}

void DialectExtension::Register(DBConfig &config, shared_ptr<DialectExtension> extension) {
	config.GetCallbackManager().Register(std::move(extension));
}

void PlannerExtension::Register(DBConfig &config, PlannerExtension extension) {
	config.GetCallbackManager().Register(std::move(extension));
}

void OperatorExtension::Register(DBConfig &config, shared_ptr<OperatorExtension> extension) {
	config.GetCallbackManager().Register(std::move(extension));
}

optional_ptr<StorageExtension> StorageExtension::Find(const DBConfig &config, const string &extension_name) {
	return config.GetCallbackManager().FindStorageExtension(extension_name);
}

void ExtensionCallback::Register(DBConfig &config, shared_ptr<ExtensionCallback> extension) {
	config.GetCallbackManager().Register(std::move(extension));
}

void StorageExtension::Register(DBConfig &config, const string &extension_name,
                                shared_ptr<StorageExtension> extension) {
	config.GetCallbackManager().Register(extension_name, std::move(extension));
}

void ProfilerExtension::Register(DBConfig &config, const string &format_name, shared_ptr<ProfilerExtension> extension) {
	config.GetCallbackManager().Register(format_name, std::move(extension));
}

optional_ptr<ProfilerExtension> ProfilerExtension::Find(const ClientContext &context, const string &format_name) {
	return ExtensionCallbackManager::Get(context).FindProfilerExtension(format_name);
}

template class ExtensionCallbackIteratorHelper<shared_ptr<ExtensionCallback>>;
template class ExtensionCallbackIteratorHelper<shared_ptr<OperatorExtension>>;
template class ExtensionCallbackIteratorHelper<OptimizerExtension>;
template class ExtensionCallbackIteratorHelper<ParserExtension>;
template class ExtensionCallbackIteratorHelper<shared_ptr<GrammarExtension>>;
template class ExtensionCallbackIteratorHelper<shared_ptr<DialectExtension>>;
template class ExtensionCallbackIteratorHelper<PlannerExtension>;

} // namespace duckdb

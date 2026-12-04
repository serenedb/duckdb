#include "duckdb/catalog/catalog_entry/sequence_catalog_entry.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/exception/transaction_exception.hpp"
#include "duckdb/parser/parsed_data/create_sequence_info.hpp"
#include "duckdb/catalog/dependency_manager.hpp"
#include "duckdb/common/operator/add.hpp"
#include "duckdb/common/operator/subtract.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/storage/storage_manager.hpp"
#include "duckdb/transaction/duck_transaction.hpp"

#include <algorithm>
#include <sstream>

namespace duckdb {

constexpr const char *SequenceCatalogEntry::Name;

SequenceSession &SequenceSession::Get(ClientContext &context) {
	return *ClientData::Get(context).sequence_session;
}

SequenceData::SequenceData(const CreateSequenceInfo &info)
    : usage_count(info.usage_count), counter(info.start_value), last_value(info.last_value), increment(info.increment),
      start_value(info.recorded_start.value_or(info.start_value)), min_value(info.min_value), max_value(info.max_value),
      cycle(info.cycle), cache(MaxValue<uint64_t>(info.cache, 1)) {
}

int64_t SequenceData::Successor(int64_t value) const {
	int64_t next;
	const bool overflow = !TryAddOperator::Operation(value, increment, next);
	if (cycle && (overflow || next < min_value || next > max_value)) {
		return increment > 0 ? min_value : max_value;
	}
	return overflow ? ExhaustedCounter() : next;
}

int64_t SequenceData::ExhaustedCounter() const {
	if (max_value < NumericLimits<int64_t>::Maximum()) {
		return NumericLimits<int64_t>::Maximum();
	}
	if (min_value > NumericLimits<int64_t>::Minimum()) {
		return NumericLimits<int64_t>::Minimum();
	}
	return increment > 0 ? max_value : min_value;
}

bool SequenceData::IsExhausted() const {
	if (cycle) {
		return false;
	}
	// an exhausted sequence keeps a counter outside of its range
	if (counter < min_value || counter > max_value) {
		return true;
	}
	int64_t next;
	return counter == ExhaustedCounter() && last_value && !TryAddOperator::Operation(*last_value, increment, next);
}

uint64_t SequenceData::BlockSize() const {
	static constexpr uint64_t MAX_BLOCK_SIZE = 1ULL << 32;
	return MinValue(cache, MAX_BLOCK_SIZE);
}

uint64_t SequenceData::ValuesAfter(int64_t value) const {
	if (increment > 0) {
		return value < max_value ? (static_cast<uint64_t>(max_value) - static_cast<uint64_t>(value)) /
		                               static_cast<uint64_t>(increment)
		                         : 0;
	}
	return value > min_value ? (static_cast<uint64_t>(value) - static_cast<uint64_t>(min_value)) /
	                               (0 - static_cast<uint64_t>(increment))
	                         : 0;
}

SequenceCatalogEntry::SequenceCatalogEntry(Catalog &catalog, SchemaCatalogEntry &schema, CreateSequenceInfo &info)
    : StandardEntry(CatalogType::SEQUENCE_ENTRY, schema, catalog, info.GetSequenceName(), info.oid),
      state(make_shared_ptr<SequenceState>(SequenceData(info))) {
	this->temporary = info.temporary;
	this->dependencies = info.dependencies;
	this->comment = info.comment;
	this->tags = info.tags;
	this->owner_column = info.owner_column;
	this->permissions = info.permissions;
}

SequenceCatalogEntry::~SequenceCatalogEntry() {
	if (replaced) {
		lock_guard<mutex> seqlock(replaced->lock);
		replaced->generation = replaced_generation;
	}
}

unique_ptr<CatalogEntry> SequenceCatalogEntry::Copy(ClientContext &context) const {
	auto info_copy = GetInfo();
	auto &cast_info = info_copy->Cast<CreateSequenceInfo>();

	auto result = make_uniq<SequenceCatalogEntry>(catalog, ParentSchema(context), cast_info);
	// all versions of the entry share the sequence state
	result->state = state;
	result->generation = generation;

	return std::move(result);
}

unique_ptr<CatalogEntry> SequenceCatalogEntry::AlterEntry(ClientContext &context, AlterInfo &info) {
	if (info.type == AlterType::CHANGE_OWNERSHIP) {
		return Copy(context);
	}
	const bool restart = info.type == AlterType::ALTER_SEQUENCE &&
	                     info.Cast<AlterSequenceInfo>().alter_sequence_type == AlterSequenceType::RESTART_SEQUENCE;
	if (!restart && !info.GetNewName() && !info.GetNewSchema()) {
		return CatalogEntry::AlterEntry(context, info);
	}
	auto result = unique_ptr_cast<CatalogEntry, SequenceCatalogEntry>(
	    restart ? Copy(context) : CatalogEntry::AlterEntry(context, info));
	lock_guard<mutex> writer(state->log_lock);
	lock_guard<mutex> seqlock(state->lock);
	ThrowIfSuperseded();
	if (restart) {
		result->state = make_shared_ptr<SequenceState>(Restarted(info.Cast<RestartSequenceInfo>()));
		result->generation = 0;
	} else {
		result->generation = state->generation + 1;
	}
	result->replaced = state;
	result->replaced_generation = state->generation;
	state->generation++;
	return std::move(result);
}

void SequenceCatalogEntry::SetAsRoot(optional_ptr<CatalogTransaction> transaction,
                                     optional_ptr<CatalogEntry> previous) {
	replaced.reset();
	lock_guard<mutex> seqlock(state->lock);
	state->generation = generation;
}

void SequenceCatalogEntry::Rollback(CatalogEntry &prev_entry) {
	if (prev_entry.type != CatalogType::SEQUENCE_ENTRY) {
		return;
	}
	auto &previous = prev_entry.Cast<SequenceCatalogEntry>();
	lock_guard<mutex> seqlock(previous.state->lock);
	previous.state->generation = previous.generation;
}

SequenceData SequenceCatalogEntry::Restarted(RestartSequenceInfo &info) const {
	auto result = state->data;
	const auto counter = info.restart_with.value_or(result.start_value);
	if (counter < result.min_value) {
		throw InvalidInputException("RESTART value (%lld) cannot be less than MINVALUE (%lld)", counter,
		                            result.min_value);
	}
	if (counter > result.max_value) {
		throw InvalidInputException("RESTART value (%lld) cannot be greater than MAXVALUE (%lld)", counter,
		                            result.max_value);
	}
	if (info.bind_mode != AlterBindMode::SKIP_BINDING) {
		info.usage_count = MaxValue<uint64_t>(result.usage_count + LogAheadCount(), state->reserved_usage_count) + 1;
	}
	result.usage_count = info.usage_count;
	result.counter = counter;
	result.last_value.reset();
	return result;
}

void SequenceCatalogEntry::ThrowIfSuperseded() const {
	if (generation != state->generation) {
		throw TransactionException("Transaction conflict: sequence %s was altered by another transaction", name);
	}
}

void SequenceCatalogEntry::ThrowLimitReached() const {
	if (state->data.increment < 0) {
		throw SequenceException::LimitReached(name, false, state->data.min_value);
	}
	throw SequenceException::LimitReached(name, true, state->data.max_value);
}

SequenceData SequenceCatalogEntry::GetData() const {
	lock_guard<mutex> seqlock(state->lock);
	return state->data;
}

bool SequenceCatalogEntry::IsPerSession() const {
	return catalog.Compatibility() == SqlCompatibility::POSTGRES;
}

bool SequenceCatalogEntry::IsCommitted() const {
	return timestamp < TRANSACTION_ID_START;
}

bool SequenceCatalogEntry::LogsValues() const {
	return !temporary && IsCommitted() && catalog.LogsSequences();
}

idx_t SequenceCatalogEntry::LogAheadCount() const {
	static constexpr idx_t MIN_LOG_AHEAD_VALUES = 32;
	static constexpr idx_t MAX_LOG_AHEAD_VALUES = 4096;
	const auto grown = NextPowerOfTwo(state->data.usage_count / 16);
	const auto count = MinValue<idx_t>(MaxValue<idx_t>(MIN_LOG_AHEAD_VALUES, grown), MAX_LOG_AHEAD_VALUES);
	return MaxValue<idx_t>(count, state->data.BlockSize());
}

optional<int64_t> SequenceCatalogEntry::CounterAfter(const SequenceData &data, int64_t value) const {
	int64_t next;
	if (!data.cycle && !TryAddOperator::Operation(value, data.increment, next) && !temporary &&
	    catalog.IsDuckCatalog()) {
		// storage versions prior to v2.0.0 derive the last value from the counter, which the counter of an exhausted
		// sequence does not allow
		auto &storage_manager = StorageManager::Get(catalog);
		if (storage_manager.HasStorageVersion() &&
		    StorageManager::IsPriorToVersion(StorageVersion::V2_0_0, storage_manager.GetStorageVersion())) {
			return nullopt;
		}
	}
	return data.Successor(value);
}

SequenceRun SequenceCatalogEntry::Take(SequenceData &data, idx_t count) const {
	SequenceRun run {data.counter, data.increment, 0};
	if (data.IsExhausted()) {
		return run;
	}
	run.count = MinValue<idx_t>(data.ValuesAfter(run.first), count - 1) + 1;
	auto next = CounterAfter(data, run.At(run.count - 1));
	if (!next) {
		run.count--;
		if (run.count == 0) {
			return run;
		}
		next = run.At(run.count);
	}
	data.counter = *next;
	data.last_value = run.At(run.count - 1);
	data.usage_count += run.count;
	return run;
}

SequenceData SequenceCatalogEntry::Ahead(SequenceData data, idx_t count) const {
	const auto run = Take(data, count);
	if (data.cycle && run.count < count) {
		const SequenceRun cycle {data.counter, data.increment, count - run.count};
		const auto following = data.ValuesAfter(cycle.first);
		const auto offset = cycle.count - 1;
		data.last_value = cycle.At(offset > following ? offset % (following + 1) : offset);
		data.counter = data.Successor(*data.last_value);
		data.usage_count += cycle.count;
	}
	return data;
}

void SequenceCatalogEntry::AppendReservation(const SequenceData &target) {
	catalog.LogSequenceValue(SequenceValue {this, target.usage_count, target.counter, target.last_value});
	lock_guard<mutex> seqlock(state->lock);
	state->reserved_usage_count = MaxValue(state->reserved_usage_count, target.usage_count);
}

void SequenceCatalogEntry::Cover(uint64_t usage_count) {
	unique_lock<mutex> seqlock(state->lock);
	while (usage_count > state->reserved_usage_count) {
		seqlock.unlock();
		lock_guard<mutex> writer(state->log_lock);
		seqlock.lock();
		if (usage_count > state->reserved_usage_count) {
			const auto target = Ahead(state->data, LogAheadCount());
			seqlock.unlock();
			AppendReservation(target);
			seqlock.lock();
		}
	}
}

SequenceBlock SequenceCatalogEntry::Fetch(idx_t count) {
	if (!LogsValues()) {
		lock_guard<mutex> seqlock(state->lock);
		return FetchLocked(count);
	}
	SequenceBlock block;
	{
		unique_lock<mutex> writer(state->log_lock, std::defer_lock);
		unique_lock<mutex> seqlock(state->lock);
		block = FetchLocked(count);
		const auto ahead = LogAheadCount();
		if (block.usage_count + ahead / 2 > state->reserved_usage_count && writer.try_lock()) {
			const auto target = Ahead(state->data, ahead);
			const bool advances = target.usage_count > state->reserved_usage_count;
			seqlock.unlock();
			if (advances) {
				AppendReservation(target);
			}
		}
	}
	Cover(block.usage_count);
	return block;
}

SequenceBlock SequenceCatalogEntry::FetchLocked(idx_t count) {
	ThrowIfSuperseded();
	auto &data = state->data;
	if (IsPerSession()) {
		const auto block_size = data.BlockSize();
		count = (count + block_size - 1) / block_size * block_size;
	}
	const auto run = Take(data, count);
	if (run.count == 0) {
		ThrowLimitReached();
	}
	SequenceBlock block(data);
	block.unused = run;
	return block;
}

int64_t SequenceCatalogEntry::CurrentValue(SequenceSession &session) const {
	optional<int64_t> result;
	if (IsPerSession()) {
		lock_guard<mutex> guard(session.lock);
		auto value = session.values.find(oid);
		if (value != session.values.end()) {
			result = value->second.last;
		}
	} else {
		lock_guard<mutex> seqlock(state->lock);
		result = state->data.last_value;
	}
	if (!result) {
		throw SequenceException::NotYetDefined();
	}
	return *result;
}

SequenceRun SequenceCatalogEntry::NextValues(optional_ptr<DuckTransaction> transaction, SequenceSession &session,
                                             idx_t count) {
	if (!IsPerSession()) {
		const auto block = Fetch(count);
		PushUsage(transaction, block);
		lock_guard<mutex> guard(session.lock);
		session.values[oid].last = block.unused.At(block.unused.count - 1);
		session.last_used = oid;
		return block.unused;
	}
	lock_guard<mutex> guard(session.lock);
	auto &value = session.values[oid];
	if (value.state != state) {
		value.state = state;
		value.block = SequenceBlock();
	}
	auto &block = value.block;
	if (block.unused.count == 0) {
		block = Fetch(count);
	}
	auto run = block.unused;
	run.count = MinValue<idx_t>(run.count, count);
	block.unused.first = run.At(run.count);
	block.unused.count -= run.count;
	value.last = run.At(run.count - 1);
	session.last_used = oid;
	return run;
}

int64_t SequenceCatalogEntry::SetValue(optional_ptr<DuckTransaction> transaction, SequenceSession &session,
                                       int64_t value, bool is_called) {
	const bool logs_values = LogsValues();
	unique_lock<mutex> writer(state->log_lock, std::defer_lock);
	if (logs_values) {
		writer.lock();
	}
	unique_lock<mutex> seqlock(state->lock);
	ThrowIfSuperseded();
	auto target = state->data;
	if (value < target.min_value || value > target.max_value) {
		throw SequenceException::OutOfBounds(name, value, target.min_value, target.max_value);
	}
	if (is_called) {
		// behave as if nextval() was just invoked and returned `value`
		const auto next = CounterAfter(target, value);
		if (!next) {
			ThrowLimitReached();
		}
		target.counter = *next;
		target.last_value = value;
	} else {
		target.counter = value;
		if (IsPerSession() || target.IsExhausted()) {
			target.last_value.reset();
		}
	}
	target.usage_count = MaxValue(target.usage_count, state->reserved_usage_count) + 1;
	if (logs_values) {
		catalog.LogSequenceValue(SequenceValue {this, target.usage_count, target.counter, target.last_value});
		state->reserved_usage_count = target.usage_count;
	}
	state->data = target;
	seqlock.unlock();
	if (logs_values) {
		writer.unlock();
	} else {
		PushUsage(transaction, SequenceBlock(target));
	}
	lock_guard<mutex> guard(session.lock);
	auto &session_value = session.values[oid];
	session_value.block = SequenceBlock();
	if (is_called) {
		session_value.last = value;
	}
	return value;
}

void SequenceCatalogEntry::PushUsage(optional_ptr<DuckTransaction> transaction, const SequenceBlock &block) {
	if (transaction && !temporary) {
		transaction->PushSequenceUsage(SequenceValue {this, block.usage_count, block.counter, block.last_value});
	}
}

void SequenceCatalogEntry::ReplayValue(uint64_t v_usage_count, int64_t v_counter, optional<int64_t> last_value) {
	if (v_usage_count > state->data.usage_count) {
		state->data.usage_count = v_usage_count;
		state->data.counter = v_counter;
		state->data.last_value = last_value;
		state->reserved_usage_count = MaxValue(state->reserved_usage_count, v_usage_count);
	}
}

void SequenceCatalogEntry::DeriveLastValue() {
	lock_guard<mutex> seqlock(state->lock);
	if (state->data.last_value || state->data.usage_count == 0) {
		return;
	}
	int64_t last_value;
	if (!TrySubtractOperator::Operation(state->data.counter, state->data.increment, last_value)) {
		return;
	}
	// a counter that wrapped around in a cycle does not tell us the last value
	if (last_value < state->data.min_value || last_value > state->data.max_value) {
		return;
	}
	state->data.last_value = last_value;
}

unique_ptr<CreateInfo> SequenceCatalogEntry::GetInfo() const {
	auto seq_data = GetData();

	auto result = make_uniq<CreateSequenceInfo>();
	result->SetQualifiedName(GetQualifiedName(name));
	result->temporary = temporary;
	result->usage_count = seq_data.usage_count;
	result->increment = seq_data.increment;
	result->min_value = seq_data.min_value;
	result->max_value = seq_data.max_value;
	result->start_value = seq_data.counter;
	result->recorded_start = seq_data.start_value;
	result->cycle = seq_data.cycle;
	result->cache = seq_data.cache;
	result->last_value = seq_data.last_value;
	result->dependencies = dependencies;
	result->comment = comment;
	result->tags = tags;
	result->owner_column = owner_column;
	result->permissions = permissions;
	return std::move(result);
}

string SequenceCatalogEntry::ToSQL() const {
	auto seq_data = GetData();

	duckdb::stringstream ss;
	ss << "CREATE SEQUENCE ";
	ss << name.GetIdentifierName();
	ss << " INCREMENT BY " << seq_data.increment;
	ss << " MINVALUE " << seq_data.min_value;
	ss << " MAXVALUE " << seq_data.max_value;
	ss << " START " << seq_data.counter;
	if (seq_data.cache != 1) {
		ss << " CACHE " << seq_data.cache;
	}
	ss << " " << (seq_data.cycle ? "CYCLE" : "NO CYCLE") << ";";
	return ss.str();
}
} // namespace duckdb

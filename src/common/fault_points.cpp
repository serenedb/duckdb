#include "duckdb/common/fault_points.hpp"

#ifdef SDB_FAULT_INJECTION

#include "absl/container/flat_hash_map.h"
#include "absl/strings/numbers.h"
#include "absl/synchronization/mutex.h"

#include <algorithm>
#include <atomic>

namespace duckdb {

namespace {

struct Registry {
	absl::Mutex lock;
	absl::flat_hash_map<string, uint64_t> armed ABSL_GUARDED_BY(lock);
	uint64_t clears ABSL_GUARDED_BY(lock) = 0;
	std::atomic<bool> any {false};

	void Refresh() ABSL_EXCLUSIVE_LOCKS_REQUIRED(lock) {
		any.store(!armed.empty(), std::memory_order_relaxed);
	}
};

Registry &GetRegistry() {
	static Registry registry;
	return registry;
}

struct Spec {
	std::string_view name;
	uint64_t hit = 0;
};

Spec ParseSpec(std::string_view spec) noexcept {
	const auto at = spec.rfind('@');
	uint64_t hit = 0;
	if (at == std::string_view::npos || !absl::SimpleAtoi(spec.substr(at + 1), &hit) || hit == 0) {
		return {.name = spec};
	}
	return {.name = spec.substr(0, at), .hit = hit};
}

} // namespace

bool FaultPoints::Armed(std::string_view name) noexcept {
	auto &registry = GetRegistry();
	if (!registry.any.load(std::memory_order_relaxed)) {
		return false;
	}
	const absl::ReaderMutexLock guard(&registry.lock);
	return registry.armed.contains(name);
}

bool FaultPoints::Fires(std::string_view name) noexcept {
	auto &registry = GetRegistry();
	if (!registry.any.load(std::memory_order_relaxed)) {
		return false;
	}
	{
		const absl::ReaderMutexLock guard(&registry.lock);
		const auto it = registry.armed.find(name);
		if (it == registry.armed.end() || it->second == 0) {
			return it != registry.armed.end();
		}
	}
	const absl::MutexLock guard(&registry.lock);
	const auto it = registry.armed.find(name);
	if (it == registry.armed.end() || it->second == 0) {
		return it != registry.armed.end();
	}
	if (--it->second != 0) {
		return false;
	}
	registry.armed.erase(it);
	registry.Refresh();
	return true;
}

bool FaultPoints::Arm(std::string_view spec) {
	const auto [name, hit] = ParseSpec(spec);
	auto &registry = GetRegistry();
	const absl::MutexLock guard(&registry.lock);
	const bool added = registry.armed.try_emplace(name, hit).second;
	registry.Refresh();
	return added;
}

bool FaultPoints::Disarm(std::string_view spec) {
	auto &registry = GetRegistry();
	const absl::MutexLock guard(&registry.lock);
	const bool removed = registry.armed.erase(ParseSpec(spec).name) != 0;
	registry.Refresh();
	return removed;
}

void FaultPoints::Clear() noexcept {
	auto &registry = GetRegistry();
	const absl::MutexLock guard(&registry.lock);
	registry.armed.clear();
	registry.clears++;
	registry.Refresh();
}

vector<string> FaultPoints::List() {
	auto &registry = GetRegistry();
	vector<string> names;
	{
		const absl::ReaderMutexLock guard(&registry.lock);
		names.reserve(registry.armed.size());
		for (const auto &[name, hit] : registry.armed) {
			names.push_back(name);
		}
	}
	std::sort(names.begin(), names.end());
	return names;
}

void FaultPoints::WaitWhileArmed(std::string_view name) {
	if (!Armed(name)) {
		return;
	}
	auto &registry = GetRegistry();
	const absl::MutexLock guard(&registry.lock);
	const auto disarmed = [&]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(registry.lock) {
		return !registry.armed.contains(name);
	};
	registry.lock.Await(absl::Condition(&disarmed));
}

void FaultPoints::ParkOnce(std::string_view name) {
	if (!Armed(name)) {
		return;
	}
	auto &registry = GetRegistry();
	const absl::MutexLock guard(&registry.lock);
	if (registry.armed.erase(name) == 0) {
		return;
	}
	registry.armed.try_emplace(string(name) + ":parked", 0);
	const auto release = string(name) + ":release";
	const auto clears = registry.clears;
	const auto released = [&]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(registry.lock) {
		return registry.clears != clears || registry.armed.contains(release);
	};
	registry.lock.Await(absl::Condition(&released));
	registry.armed.erase(release);
	registry.Refresh();
}

} // namespace duckdb

#endif

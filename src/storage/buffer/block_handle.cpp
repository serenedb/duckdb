#include "duckdb/main/database.hpp"
#include "duckdb/storage/buffer/block_handle.hpp"

#include "duckdb/common/fault_points.hpp"
#include "duckdb/common/file_buffer.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/storage/block.hpp"
#include "duckdb/storage/block_allocator.hpp"
#include "duckdb/storage/block_manager.hpp"
#include "duckdb/storage/buffer/buffer_handle.hpp"
#include "duckdb/storage/buffer/buffer_pool.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/parallel/task_scheduler.hpp"

#include <absl/cleanup/cleanup.h>

namespace duckdb {

string BlockCopyName::ToString() const {
	static constexpr char DIGITS[] = "0123456789abcdef";
	string result(32, '0');
	for (idx_t i = 0; i < 16; i++) {
		result[i] = DIGITS[(high >> (60 - 4 * i)) & 0xF];
		result[16 + i] = DIGITS[(low >> (60 - 4 * i)) & 0xF];
	}
	return result;
}

bool BlockCopyName::TryParse(const string &text, BlockCopyName &result) {
	if (text.size() != 32) {
		return false;
	}
	BlockCopyName parsed;
	for (idx_t i = 0; i < 32; i++) {
		const auto c = text[i];
		uint64_t digit;
		if (c >= '0' && c <= '9') {
			digit = uint64_t(c - '0');
		} else if (c >= 'a' && c <= 'f') {
			digit = uint64_t(c - 'a' + 10);
		} else {
			return false;
		}
		auto &half = i < 16 ? parsed.high : parsed.low;
		half = (half << 4) | digit;
	}
	if (!parsed.IsSet()) {
		return false;
	}
	result = parsed;
	return true;
}

BlockMemory::BlockMemory(BufferManager &buffer_manager, block_id_t block_id_p, MemoryTag tag_p,
                         idx_t block_alloc_size_p)
    : BlockMemory(buffer_manager, block_id_p, tag_p, block_alloc_size_p, FileBufferType::BLOCK,
                  DestroyBufferUpon::BLOCK) {
}

BlockMemory::BlockMemory(BufferManager &buffer_manager, block_id_t block_id_p, MemoryTag tag_p,
                         idx_t block_alloc_size_p, FileBufferType buffer_type_p,
                         DestroyBufferUpon destroy_buffer_upon_p)
    : buffer_manager(buffer_manager), block_id(block_id_p), state(BlockState::BLOCK_UNLOADED), readers(0),
      buffer_type(buffer_type_p), destroy_buffer_upon(destroy_buffer_upon_p),
      buffer_pool(buffer_manager.GetBufferPool()), tag(tag_p), buffer(nullptr), memory_usage(block_alloc_size_p),
      memory_charge(tag, buffer_pool), eviction_queue_idx(DConstants::INVALID_INDEX) {
}

void BlockMemory::MarkAwaited() {
	auto current = loading.load(std::memory_order_relaxed);
	while (current == CLAIMED && !loading.compare_exchange_weak(current, AWAITED, std::memory_order_relaxed)) {
	}
}

void BlockMemory::WaitWhileAwaited() {
	if (!IsAwaited()) {
		return;
	}
	TaskScheduler::BlockingScope blocking;
	loading.wait(AWAITED, std::memory_order_acquire);
}

void BlockMemory::WaitForLoad() {
	MarkAwaited();
	WaitWhileAwaited();
}

void BlockMemory::WakeWaiters() {
	if (!IsAwaited()) {
		return;
	}
	loading.store(CLAIMED, std::memory_order_relaxed);
	loading.notify_all();
}

void BlockMemory::FinishLoad() {
	if (loading.exchange(0, std::memory_order_release) == AWAITED) {
		loading.notify_all();
	}
}

void BlockMemory::RecordLoadShard() {
	const auto &allocator = BlockAllocator::Get(buffer_manager.GetDatabase());
	load_shard = UnsafeNumericCast<uint32_t>(BlockAllocator::GetLocalShard(allocator.GetFallbackShardCount()));
}

BlockMemory::BlockMemory(BufferManager &buffer_manager, block_id_t block_id_p, MemoryTag tag_p,
                         unique_ptr<FileBuffer> buffer_p, DestroyBufferUpon destroy_buffer_upon_p, idx_t size_p,
                         BufferPoolReservation &&reservation)
    : buffer_manager(buffer_manager), block_id(block_id_p), state(BlockState::BLOCK_LOADED), readers(LOADED),
      buffer_type(buffer_p->GetBufferType()), destroy_buffer_upon(destroy_buffer_upon_p),
      buffer_pool(buffer_manager.GetBufferPool()), tag(tag_p), buffer(std::move(buffer_p)), memory_usage(size_p),
      memory_charge(tag, buffer_pool), eviction_queue_idx(DConstants::INVALID_INDEX) {
	memory_charge = std::move(reservation); // Moved to constructor body due to tidy check.
	SetLoadedBuffer();
}

BlockMemory::~BlockMemory() { // NOLINT: allow internal exceptions
	// Leave the eviction queue first: eviction reads the queued block until then.
	buffer_pool.RemoveBlock(*this);
	if (readers.load(std::memory_order_relaxed) & DISCARDED) {
		buffer_pool.ForgetDiscarded(*this);
	}
	D_ASSERT(!GetBuffer() || GetBuffer()->GetBufferType() == GetBufferType());

	// Erase the block memory, if it is still loaded.
	if (GetBuffer() && GetState() == BlockState::BLOCK_LOADED) {
		D_ASSERT(GetMemoryCharge().size > 0 || GetMemoryUsage() == 0);
		SetBuffer(nullptr);
		GetMemoryCharge().Resize(0);
	} else {
		D_ASSERT(GetMemoryCharge().size == 0);
	}

	try {
		if (has_temporary_file) {
			// The memory buffer lives in memory.
			// Thus, it could've been offloaded to disk, and we should remove the file.
			GetBufferManager().DeleteTemporaryFile(*this);
		}
	} catch (...) { // NOLINT
		            // FIXME: log silent exceptions.
	}
}

void BlockMemory::ReleaseLast(BlockMemory *memory, BufferPool &pool, int32_t before) {
	if ((before & ORPHANED) == 0) {
		pool.FreeDiscarded(memory);
		return;
	}
	shared_ptr<BlockMemory> owner;
	auto lock = memory->GetLock();
	// the buffer goes with the block: acquire what the other readers released
	static_cast<void>(memory->readers.load(std::memory_order_acquire));
	owner = memory->TakeOrphanOwner(lock);
}

void BlockMemory::ChangeMemoryUsage(BlockLock &l, int64_t delta) {
	VerifyMutex(l);
	// FIXME: Too clever ATM. The crux here is that the unsigned overflow is defined.
	// FIXME: It overflows twice to lead to the correct subtraction.
	D_ASSERT(delta < 0);
	memory_usage += static_cast<idx_t>(delta);
	GetMemoryCharge().Resize(GetMemoryUsage());
}

void BlockMemory::ConvertToPersistent(BlockLock &l, BlockHandle &new_block, unique_ptr<FileBuffer> new_buffer) {
	VerifyMutex(l);

	auto &new_block_memory = new_block.GetMemory();
	D_ASSERT(GetMemoryTag() == memory_charge.tag);
	if (GetMemoryTag() != new_block_memory.GetMemoryTag()) {
		const auto memory_charge_size = memory_charge.size;
		memory_charge.Resize(0);
		memory_charge.tag = new_block_memory.tag;
		memory_charge.Resize(memory_charge_size);
	}

	// Move the old block memory to the new block memory.
	new_block_memory.GetBuffer() = std::move(new_buffer);
	new_block_memory.SetState(BlockState::BLOCK_LOADED);
	new_block_memory.memory_usage = memory_usage.load();
	new_block_memory.memory_charge = std::move(memory_charge);

	// Clear the buffered data of this block.
	buffer_pool.RemoveBlock(*this);
	buffer.reset();
	SetState(BlockState::BLOCK_UNLOADED);
	memory_usage = 0;
}

void BlockMemory::SetEvictionQueueIndex(const idx_t index) {
	// The index can only be set once.
	D_ASSERT(eviction_queue_idx == DConstants::INVALID_INDEX);
	// It can only be set for managed buffers (for now).
	D_ASSERT(GetBufferType() == FileBufferType::MANAGED_BUFFER);
	auto l = GetLock();
	const bool queued = queue != nullptr;
	buffer_pool.RemoveBlock(*this);
	eviction_queue_idx = index;
	if (queued) {
		buffer_pool.AddBlock(*this);
	}
}

bool BlockMemory::IsEvictable() const {
	return !MustWriteToTemporaryFile() || GetBufferManager().HasTemporaryDirectory();
}

bool BlockMemory::CanUnload() const {
	if (GetState() == BlockState::BLOCK_UNLOADED) {
		// The block has already been unloaded.
		return false;
	}
	if (GetReaders() > 0) {
		// There are active readers.
		return false;
	}
	// The block memory cannot be destroyed upon eviction/unpinning.
	// In order to unload this block we need to write it to a temporary buffer.
	// However, without a temporary directory, we cannot unload.
	return IsEvictable();
}

unique_ptr<FileBuffer> BlockMemory::UnloadAndTakeBlock(BlockLock &l, Context &context) {
	VerifyMutex(l);

	if (GetState() == BlockState::BLOCK_UNLOADED) {
		// The block was already unloaded: nothing to do.
		return nullptr;
	}
	if (!TryMarkUnloaded()) {
		// A reader pinned the block without the block lock.
		return nullptr;
	}

	if (MustWriteToTemporaryFile() || (KeepsCopy() && !has_temporary_file)) {
		// A block that cannot be destroyed upon evict/unpin is written to a temporary file, and one that keeps a copy
		// gets one while the copies have room.
		absl::Cleanup restore = [&] {
			SetState(BlockState::BLOCK_LOADED);
		};
		SDB_PARK_ONCE_ON_FAILURE("block_unload_before_temporary_write");
		if (MustWriteToTemporaryFile()) {
			buffer_manager.WriteTemporaryBuffer(context, GetMemoryTag(), BlockId(), *GetBuffer());
			has_temporary_file = true;
		} else {
			has_temporary_file =
			    buffer_manager.TryWriteTemporaryCopy(context, GetMemoryTag(), BlockId(), copy_name, *GetBuffer());
		}
		std::move(restore).Cancel();
	}
	memory_charge.Resize(0);
	buffer_pool.RemoveBlock(*this);
	return std::move(GetBuffer());
}

void BlockMemory::Unload(BlockLock &l) {
	Unload(l, buffer_manager.GetDatabase().GetContext());
}

unique_ptr<FileBuffer> BlockMemory::UnloadAndTakeBlock(BlockLock &l) {
	return UnloadAndTakeBlock(l, buffer_manager.GetDatabase().GetContext());
}

void BlockMemory::Unload(BlockLock &l, Context &context) {
	auto block = UnloadAndTakeBlock(l, context);
	block.reset();
}

BlockHandle::BlockHandle(BlockManager &block_manager, block_id_t block_id_p, MemoryTag tag_p, idx_t block_alloc_size_p)
    : block_manager(block_manager), block_alloc_size(block_alloc_size_p),
      block_header_size(block_manager.GetBlockHeaderSize()), block_id(block_id_p),
      memory_p(make_shared_ptr<BlockMemory>(block_manager.GetBufferManager(), block_id_p, tag_p, block_alloc_size)),
      memory(*memory_p) {
}

BlockHandle::BlockHandle(BlockManager &block_manager, block_id_t block_id_p, MemoryTag tag_p,
                         FileBufferType buffer_type_p, DestroyBufferUpon destroy_buffer_upon_p, idx_t size_p)
    : block_manager(block_manager), block_alloc_size(block_manager.GetBlockAllocSize()),
      block_header_size(block_manager.GetBlockHeaderSize()), block_id(block_id_p),
      memory_p(make_shared_ptr<BlockMemory>(block_manager.GetBufferManager(), block_id_p, tag_p, size_p, buffer_type_p,
                                            destroy_buffer_upon_p)),
      memory(*memory_p) {
}

BlockHandle::BlockHandle(BlockManager &block_manager, block_id_t block_id_p, MemoryTag tag_p,
                         unique_ptr<FileBuffer> buffer_p, DestroyBufferUpon destroy_buffer_upon_p, idx_t size_p,
                         BufferPoolReservation &&reservation)
    : block_manager(block_manager), block_alloc_size(block_manager.GetBlockAllocSize()),
      block_header_size(block_manager.GetBlockHeaderSize()), block_id(block_id_p),
      memory_p(make_shared_ptr<BlockMemory>(block_manager.GetBufferManager(), block_id_p, tag_p, std::move(buffer_p),
                                            destroy_buffer_upon_p, size_p, std::move(reservation))),
      memory(*memory_p) {
}

BlockHandle::~BlockHandle() { // NOLINT: allow internal exceptions
	{
		auto lock = memory.GetLock();
		memory.Orphan(lock, memory_p);
	}
	// Early-out for temporary blocks.
	if (block_id >= MAXIMUM_BLOCK) {
		return;
	}
	try {
		block_manager.UnregisterPersistentBlock(*this);
	} catch (...) { // NOLINT
		            // FIXME: log silent exceptions.
	}
}

unique_ptr<Block> AllocateBlock(BlockManager &block_manager, unique_ptr<FileBuffer> reusable_buffer,
                                block_id_t block_id) {
	// A buffer that doesn't own its memory (e.g. it adopted a pointer into a memory-mapped
	// region) cannot be reused for a different block: rewriting its bytes would clobber the
	// original block on disk through the mapping.
	if (reusable_buffer && reusable_buffer->OwnsInternalBuffer() &&
	    reusable_buffer->GetHeaderSize() == block_manager.GetBlockHeaderSize()) {
		// Reusable buffer: reuse it.
		if (reusable_buffer->GetBufferType() == FileBufferType::BLOCK) {
			// Reuse the entire buffer.
			auto &block = reinterpret_cast<Block &>(*reusable_buffer);
			block.id = block_id;
			return unique_ptr_cast<FileBuffer, Block>(std::move(reusable_buffer));
		}
		auto block = block_manager.CreateBlock(block_id, reusable_buffer.get());
		reusable_buffer.reset();
		return block;
	}

	// Not a reusable buffer: allocate a new block.
	return block_manager.CreateBlock(block_id, nullptr);
}

BufferHandle BlockHandle::LoadFromBuffer(BlockLock &l, data_ptr_t data, unique_ptr<FileBuffer> reusable_buffer,
                                         BufferPoolReservation reservation) {
	memory.VerifyMutex(l);
	// Copy the data of the file buffer into the block.
	D_ASSERT(memory.GetState() != BlockState::BLOCK_LOADED);
	auto block = AllocateBlock(block_manager, std::move(reusable_buffer), block_id);
	memcpy(block->InternalBuffer(), data, block->AllocSize());
	memory.GetBuffer() = std::move(block);
	memory.SetState(BlockState::BLOCK_LOADED);
	memory.IncrementReaders();
	memory.GetMemoryCharge() = std::move(reservation);
	memory.GetBufferManager().GetBufferPool().AddBlock(memory);
	return BufferHandle(shared_from_this(), memory.GetBuffer());
}

BufferHandle BlockHandle::Load(BlockLock &l, Context &context, unique_ptr<FileBuffer> reusable_buffer) {
	memory.VerifyMutex(l);
	if (memory.GetState() == BlockState::BLOCK_LOADED) {
		// The block has already been loaded.
		D_ASSERT(memory.GetBuffer());
		memory.IncrementReaders();
		return BufferHandle(shared_from_this(), memory.GetBuffer());
	}

	if (!memory.CanReload()) {
		// the buffer was destroyed upon unpin/evict, or the handle was replaced and its disk block
		// may be rewritten in place - the caller must re-resolve the block id
		return BufferHandle();
	}

	if (BlockId() < MAXIMUM_BLOCK) {
		auto block = AllocateBlock(block_manager, std::move(reusable_buffer), block_id);
		block_manager.Read(context, *block);
		memory.GetBuffer() = std::move(block);
	} else {
		auto &buffer_manager = memory.GetBufferManager();
		auto &buffer = memory.GetBuffer();
		buffer = buffer_manager.ReadTemporaryBuffer(context, memory.GetMemoryTag(), *this, std::move(reusable_buffer));
		if (!buffer) {
			// the copy of a block that keeps one is gone: its owner reads the bytes again
			memory.SetHasTemporaryFile(false);
			return BufferHandle();
		}
		memory.SetHasTemporaryFile(memory.KeepsCopy());
		if (memory.GetBufferType() == FileBufferType::EXTERNAL_FILE) {
			memory.RecordLoadShard();
		}
		SDB_PARK_ONCE_ON_FAILURE("block_load_before_loaded");
	}
	memory.SetState(BlockState::BLOCK_LOADED);
	memory.IncrementReaders();
	memory.GetBufferManager().GetBufferPool().AddBlock(memory);
	return BufferHandle(shared_from_this(), memory.GetBuffer());
}

} // namespace duckdb

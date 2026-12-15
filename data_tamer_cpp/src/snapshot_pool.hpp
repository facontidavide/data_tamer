#pragma once

#include "data_tamer_v2/data_sink.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace DataTamer2
{

/// One pre-allocated snapshot plus its reference count (0 means free). Only a snapshot
/// holding the channel's write mutex moves refs from 0 to 1 and writes the snapshot,
/// while it holds the only reference; sinks read it and release. refs has its own cache
/// line, so sink traffic does not touch the snapshot data.
struct PoolSlot
{
  Snapshot snapshot;
  alignas(64) std::atomic<uint32_t> refs{ 0 };
  PoolSlot* next_free = nullptr;  // in the pool's free list, while refs is 0
  SnapshotPool* pool = nullptr;
};

/**
 * @brief The PoolSlots of a LogChannel, shared with every SnapshotRef handed to a sink.
 * Allocates only in the constructor and in reserve(), never while taking a snapshot.
 *
 * The free slots are a lock-free stack. Any thread pushes: the last release() of a slot,
 * and reserve(). One thread at a time pops, tryAcquire() under the channel's write mutex,
 * so the slot at the top cannot leave and come back meanwhile (no ABA). The slot released
 * last is the next one used: it is the most likely to be in the cache.
 */
class SnapshotPool
{
public:
  /// How many snapshots each sink may hold when LogChannel::setPoolCapacity() was not
  /// called: the slots that fit in kDefaultBytes, at least kDefaultMinCapacity and at
  /// most kDefaultMaxCapacity (one second at 1 kHz), which bounds the memory that
  /// small payloads take.
  static constexpr size_t kDefaultBytes = size_t(8) << 20;
  static constexpr size_t kDefaultMinCapacity = 64;
  static constexpr size_t kDefaultMaxCapacity = 1024;

  static constexpr size_t defaultCapacity(size_t payload_capacity, size_t mask_bytes)
  {
    const size_t slot_bytes = sizeof(PoolSlot) + payload_capacity + mask_bytes;
    return std::clamp(kDefaultBytes / slot_bytes, kDefaultMinCapacity,
                      kDefaultMaxCapacity);
  }

  SnapshotPool(size_t capacity, size_t payload_capacity, size_t mask_bytes)
    : payload_capacity_(payload_capacity), mask_bytes_(mask_bytes)
  {
    reserve(capacity);
  }

  SnapshotPool(const SnapshotPool&) = delete;
  SnapshotPool& operator=(const SnapshotPool&) = delete;

  /// Adds slots until there are `capacity` of them. Allocates; a throw changes nothing.
  /// Snapshots may go on meanwhile, other calls of reserve() may not.
  void reserve(size_t capacity)
  {
    if(capacity <= capacity_)
    {
      return;
    }
    const size_t added = capacity - capacity_;
    std::unique_ptr<PoolSlot[]> slots(new PoolSlot[added]);
    for(size_t i = 0; i < added; i++)
    {
      slots[i].snapshot.payload.reserve(payload_capacity_);
      slots[i].snapshot.active_mask.resize(mask_bytes_);
      slots[i].pool = this;
    }
    blocks_.push_back(std::move(slots));
    capacity_ = capacity;
    for(size_t i = 0; i < added; i++)
    {
      pushFree(&blocks_.back()[i]);
    }
  }

  /**
   * @brief Takes a free slot with one reference. The caller holds the channel's write
   * mutex; real-time safe.
   * @return the slot, or nullptr if every slot is in use.
   */
  [[nodiscard]] PoolSlot* tryAcquire()
  {
    // acquire: pairs with pushFree(), so a sink's reads of the slot precede our writes.
    PoolSlot* slot = free_.load(std::memory_order_acquire);
    while(slot &&
          !free_.compare_exchange_weak(slot, slot->next_free, std::memory_order_acquire))
    {
    }
    if(slot)
    {
      in_use_.fetch_add(1, std::memory_order_relaxed);
      slot->refs.store(1, std::memory_order_relaxed);
    }
    return slot;
  }

  /// Wraps a reference already taken on `slot` in a SnapshotRef. Library internal.
  [[nodiscard]] static SnapshotRef adopt(std::shared_ptr<SnapshotPool> pool,
                                         PoolSlot* slot)
  {
    return SnapshotRef(std::move(pool), slot);
  }

  static void addRef(PoolSlot* slot)
  {
    slot->refs.fetch_add(1, std::memory_order_relaxed);
  }

  /// Drops one reference; the last one frees the slot. Lock-free.
  static void release(PoolSlot* slot)
  {
    // acq_rel: the last release follows the reads of every other holder.
    if(slot->refs.fetch_sub(1, std::memory_order_acq_rel) == 1)
    {
      SnapshotPool* pool = slot->pool;
      pool->pushFree(slot);
      // After the push (release: whoever reads this count finds the slot free), so that
      // a thread preempted in between leaves the slot counted, not missing.
      pool->in_use_.fetch_sub(1, std::memory_order_release);
    }
  }

  size_t capacity() const { return capacity_; }

  /// Number of slots that tryAcquire() gave and that are not free again, those that a
  /// release() is freeing included.
  size_t inUse() const { return in_use_.load(std::memory_order_acquire); }

private:
  void pushFree(PoolSlot* slot)
  {
    slot->next_free = free_.load(std::memory_order_relaxed);
    while(!free_.compare_exchange_weak(slot->next_free, slot, std::memory_order_release,
                                       std::memory_order_relaxed))
    {
    }
  }

  const size_t payload_capacity_;
  const size_t mask_bytes_;
  size_t capacity_ = 0;
  std::vector<std::unique_ptr<PoolSlot[]>> blocks_;
  alignas(64) std::atomic<PoolSlot*> free_{ nullptr };
  std::atomic<size_t> in_use_{ 0 };  // same cache line: changed along with free_
};

}  // namespace DataTamer2

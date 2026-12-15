#pragma once

// The queue between a channel and one of its sinks. Private to the library.

#include "data_tamer_v2/data_sink.hpp"

#include <atomic>
#include <cstddef>
#include <memory>
#include <utility>

namespace DataTamer2
{

/// Single-producer single-consumer ring of one channel on one worker. The
/// producer is the thread taking a snapshot of the channel (tryPush), one at a time
/// under the channel's write mutex; the consumer is whoever holds store_mutex (the
/// worker thread or drain()).
struct SinkWorker::Attachment
{
  // One entry more than the capacity: an empty entry tells a full ring from an
  // empty one, without a division on the push path.
  explicit Attachment(size_t capacity)
    : size(capacity + 1), entries(std::make_unique<SnapshotRef[]>(capacity + 1))
  {}

  [[nodiscard]] size_t advance(size_t index) const
  {
    return index + 1 == size ? 0 : index + 1;
  }

  // Producer only. True if the sink has fallen behind by the whole queue. A queue with
  // room keeps it until the next push.
  [[nodiscard]] bool full()
  {
    const size_t after = advance(tail.load(std::memory_order_relaxed));
    if(after == cached_head)
    {
      cached_head = head.load(std::memory_order_acquire);
    }
    return after == cached_head;
  }

  // Producer only. The snapshot path asked full() before; this check only repeats it.
  bool push(SnapshotRef&& snapshot)
  {
    if(full())
    {
      return false;
    }
    const size_t at = tail.load(std::memory_order_relaxed);
    entries[at] = std::move(snapshot);  // the entry is empty: nothing is freed
    tail.store(advance(at), std::memory_order_release);
    return true;
  }

  // Consumer only. `depth` is the number of entries queued before this pop, as
  // far as the cached producer position shows.
  bool pop(SnapshotRef& out, size_t& depth)
  {
    const size_t at = head.load(std::memory_order_relaxed);
    if(at == cached_tail)
    {
      cached_tail = tail.load(std::memory_order_acquire);
      if(at == cached_tail)
      {
        return false;
      }
    }
    // From the cached tail, refreshed whenever the ring ran empty: no extra
    // atomic load, and it sees every batch the producer left.
    depth = cached_tail >= at ? cached_tail - at : cached_tail + size - at;
    out = std::move(entries[at]);
    head.store(advance(at), std::memory_order_release);
    return true;
  }

  [[nodiscard]] bool empty() const
  {
    return head.load(std::memory_order_acquire) == tail.load(std::memory_order_acquire);
  }

  // Read-mostly line: written once, or once by detach().
  const size_t size;
  std::unique_ptr<SnapshotRef[]> entries;
  // Set by detach(), after the channel's last push.
  std::atomic<bool> detached{ false };
  // Consumer line: what the deliverer writes on every pop.
  alignas(64) std::atomic<size_t> head{ 0 };
  size_t cached_tail = 0;
  // Producer line, alone (the alignment pads the struct to whole lines).
  alignas(64) std::atomic<size_t> tail{ 0 };
  size_t cached_head = 0;
};

}  // namespace DataTamer2

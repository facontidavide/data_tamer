#pragma once

#include "data_tamer_v2/fwd.hpp"
#include "data_tamer_v2/logged_value.hpp"
#include "data_tamer_v2/types.hpp"
#include "data_tamer_v2/details/abi.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>
#include <utility>

namespace DataTamer2
{

namespace details
{
/// Called by a snapshot, under the channel's write mutex, for a value that has one:
/// returns the object to serialize, of the type that was registered. It must not
/// block, allocate or throw. The signature is part of the 2.x ABI: consumers compile
/// the function, the library calls it.
using ValueSourceFn = const void* (*)(void* source) noexcept;

/// Size and alignment of the cache line that separates the writer's buffer from the
/// snapshot's. A constant, not std::hardware_destructive_interference_size, so that the
/// layout of PublishedValue does not depend on compiler flags.
inline constexpr std::size_t kPublishedValueCacheLine = 64;
}  // namespace details

/**
 * @brief A variable that one thread writes and that a snapshot never waits for.
 * Create it with LogChannel::createPublishedValue() (channel.hpp, which also defines
 * the constructor and the destructor). Like LoggedValue, it registers itself when
 * created and unregisters when destroyed.
 *
 * It holds three copies of T. The writer fills the copy that only it can see and
 * publishes it with one atomic exchange; a snapshot takes the newest published copy
 * with another exchange and serializes it. Neither side locks, waits or retries: set()
 * never takes the channel's write mutex, so a writer cannot make tryTakeSnapshot()
 * return `blocked`, not even one that is preempted in the middle of a write. A
 * snapshot records the value that was complete when it ran, never a torn one, and the
 * same value again while nothing new was published.
 *
 * Use it for what a thread other than the snapshot thread writes: a struct with a
 * TypeDefinition, a std::array, a std::vector or a text. Fields that must be captured
 * together belong in one T, which replaces a LogChannel::scopedWrite() around several
 * values. For a single number prefer LoggedValue, which is one atomic.
 *
 * One thread at a time may write (set() and publish()): serialize several writers
 * yourself. The value cannot be read back: keep your own copy if you need one.
 *
 * The destructor unregisters, which waits for a snapshot in progress: never release
 * the last shared_ptr on a real-time thread.
 */
template <typename T>
class PublishedValue
{
protected:
  PublishedValue(const std::shared_ptr<LogChannel>& channel, const T& initial_value);

  friend LogChannel;

public:
  ~PublishedValue();

  PublishedValue(PublishedValue const& other) = delete;
  PublishedValue& operator=(PublishedValue const& other) = delete;

  // The channel holds a pointer to this object; moving would leave it dangling.
  PublishedValue(PublishedValue&& other) = delete;
  PublishedValue& operator=(PublishedValue&& other) = delete;

  /**
   * @brief Copies `value` into the writer's buffer and publishes it: the next snapshot
   * records it. Wait-free: the copy and one atomic exchange. It allocates only if the
   * copy assignment of T does (a std::vector that outgrows the buffer's capacity; each
   * of the three buffers grows on its own, so reserve in the initial value). Does not
   * re-enable a value disabled with setEnabled(false). Clang infers
   * [[clang::nonblocking]] when the copy assignment of T is.
   */
  void set(const T& value) noexcept(std::is_nothrow_copy_assignable_v<T>);

  /**
   * @brief Calls `writer(T&)` on the writer's buffer, then publishes it. For a value
   * that is filled in place, a std::vector without a temporary for one.
   *
   * The buffer holds an older value, not the last one published (one of the two
   * before it, or the initial value): assign every part of it. If `writer` throws,
   * nothing is published.
   */
  template <typename Writer>
  void publish(Writer&& writer);

  /// Includes or excludes the value from the snapshots. Lock-free; callable from any
  /// thread, even after the channel is destroyed.
  void setEnabled(bool enabled) noexcept DATA_TAMER_NONBLOCKING;

  [[nodiscard]] bool isEnabled() const noexcept DATA_TAMER_NONBLOCKING;

private:
  static_assert(std::is_copy_constructible_v<T> && std::is_copy_assignable_v<T>, "Publish"
                                                                                 "edValue"
                                                                                 "<T> "
                                                                                 "keeps "
                                                                                 "three "
                                                                                 "copies "
                                                                                 "of T: "
                                                                                 "it "
                                                                                 "must "
                                                                                 "be "
                                                                                 "copyabl"
                                                                                 "e");

  // A buffer of its own cache lines: the writer and the snapshot work on different
  // buffers at the same time.
  struct alignas(alignof(T) > details::kPublishedValueCacheLine ?
                     alignof(T) :
                     details::kPublishedValueCacheLine) Buffer
  {
    explicit Buffer(const T& initial) : value(initial) {}
    T value;
  };

  static constexpr uint8_t kIndexMask = 3;
  static constexpr uint8_t kFresh = 4;  // the middle buffer was published, not yet read

  /// The ValueSourceFn of this value. Snapshot side, under the channel's write mutex:
  /// takes the middle buffer if the writer published one, and returns the buffer to
  /// serialize.
  static const void* acquire(void* source) noexcept
  {
    auto& self = *static_cast<PublishedValue*>(source);
    if(self.middle_.load(std::memory_order_relaxed) & kFresh)
    {
      // acquire: the writer's writes to the buffer precede the serialization. release:
      // the snapshot's reads of the buffer handed back precede the writer's next use.
      self.front_ =
          self.middle_.exchange(self.front_, std::memory_order_acq_rel) & kIndexMask;
    }
    return &self.buffers_[self.front_].value;
  }

  /// Writer side: hands the written buffer over and takes the middle one instead.
  void commit() noexcept
  {
    back_ =
        middle_.exchange(uint8_t(back_ | kFresh), std::memory_order_acq_rel) & kIndexMask;
  }

  Buffer buffers_[3];
  // The buffer neither side holds, and whether it is newer than the snapshot's.
  alignas(details::kPublishedValueCacheLine) std::atomic<uint8_t> middle_{ 1 };
  uint8_t front_ = 0;  // the snapshot's buffer; under the channel's write mutex
  alignas(details::kPublishedValueCacheLine) uint8_t back_ = 2;  // the writer's buffer
  RegistrationID id_;
  std::shared_ptr<ChannelSharedState> state_;
  std::weak_ptr<LogChannel> channel_;  // destructor only
};

template <typename T>
inline void
PublishedValue<T>::set(const T& value) noexcept(std::is_nothrow_copy_assignable_v<T>)
{
  buffers_[back_].value = value;
  commit();
}

template <typename T>
template <typename Writer>
inline void PublishedValue<T>::publish(Writer&& writer)
{
  std::forward<Writer>(writer)(buffers_[back_].value);
  commit();
}

template <typename T>
inline void PublishedValue<T>::setEnabled(bool enabled) noexcept DATA_TAMER_NONBLOCKING
{
  details::setSeriesEnabled(*state_, id_.index_, enabled);
}

template <typename T>
inline bool PublishedValue<T>::isEnabled() const noexcept DATA_TAMER_NONBLOCKING
{
  return details::isSeriesEnabled(*state_, id_.index_);
}

}  // namespace DataTamer2

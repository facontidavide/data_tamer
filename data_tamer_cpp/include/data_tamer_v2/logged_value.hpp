#pragma once

#include "data_tamer_v2/fwd.hpp"
#include "data_tamer_v2/types.hpp"
#include "data_tamer_v2/details/abi.hpp"
#include "data_tamer_v2/details/locked_reference.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <type_traits>

namespace DataTamer2
{

namespace details
{
// std::atomic<T> hard-fails for a T that is not trivially copyable, even inside a
// short-circuited "&&". So the checks that rule T out run first, as a defaulted
// non-type parameter, and std::atomic<T> is only named for a T that qualifies.
template <typename T,
          bool = std::is_trivially_copyable_v<T> && IsNumericType<T>() && sizeof(T) <= 8>
struct is_atomic_scalar : std::false_type
{
};

template <typename T>
struct is_atomic_scalar<T, true> : std::bool_constant<std::atomic<T>::is_always_lock_free>
{
};

/// The enabled flag of the series in slot `index`, for LoggedValue::setEnabled() and
/// isEnabled(). Defined in the library, which owns the flag encoding. Lock-free; no
/// staleness check, a LoggedValue's own registration is always current.
void setSeriesEnabled(ChannelSharedState& state, uint32_t index,
                      bool enable) noexcept DATA_TAMER_NONBLOCKING;
[[nodiscard]] bool isSeriesEnabled(const ChannelSharedState& state,
                                   uint32_t index) noexcept DATA_TAMER_NONBLOCKING;
}  // namespace details

/// True for the scalars (numbers, bool, char, enums) of at most 8 bytes that have a
/// lock-free std::atomic. LoggedValue stores them atomically: set() and get() are
/// single relaxed stores and loads.
template <typename T>
inline constexpr bool is_atomic_scalar_v = details::is_atomic_scalar<T>::value;

/**
 * @brief A variable that registers itself in a LogChannel when created and
 * unregisters when destroyed. Create it with LogChannel::createLoggedValue()
 * (channel.hpp, which also defines the constructor and the destructor).
 *
 * Scalars (see is_atomic_scalar_v) are stored in a std::atomic: set() and get() are
 * wait-free. Other types are accessed under the channel's write mutex, like
 * LogChannel::scopedWrite(): they block while a snapshot serializes, and a snapshot
 * taken while they hold it returns `blocked`. For those prefer a PublishedValue, which
 * takes no lock.
 *
 * A lone set() is never torn. Values that must be captured together belong in one
 * struct, or inside a LogChannel::scopedWrite() transaction.
 *
 * The destructor unregisters, which waits for a snapshot in progress: never release
 * the last shared_ptr on a real-time thread.
 */
template <typename T>
class LoggedValue
{
protected:
  LoggedValue(const std::shared_ptr<LogChannel>& channel, T initial_value);

  friend LogChannel;

public:
  static constexpr bool kAtomic = is_atomic_scalar_v<T>;
  using Storage = std::conditional_t<kAtomic, std::atomic<T>, T>;

  ~LoggedValue();

  LoggedValue(LoggedValue const& other) = delete;
  LoggedValue& operator=(LoggedValue const& other) = delete;

  // The channel holds a pointer to value_; moving would leave it dangling.
  LoggedValue(LoggedValue&& other) = delete;
  LoggedValue& operator=(LoggedValue&& other) = delete;

  /// Stores the value. Wait-free for scalars; other types lock the channel's write
  /// mutex (no-op inside scopedWrite() on the same thread). Does not re-enable a
  /// value disabled with setEnabled(false). Clang infers [[clang::nonblocking]] for
  /// scalars, not for the other types.
  void set(const T& value);

  /// Returns a copy of the value. Locks like set().
  [[nodiscard]] T get() const;

  /**
   * Read/write access to a non-scalar value (scalars: use set() and get()). The
   * guard holds the channel's write mutex while it lives, and nests inside
   * scopedWrite(). A snapshot taken while it lives returns `blocked`: keep the scope
   * short and free of blocking calls.
   */
  [[nodiscard]] MutablePtr<T> getMutablePtr();

  /// Read-only counterpart of getMutablePtr(), for non-scalar values.
  [[nodiscard]] ConstPtr<T> getConstPtr() const;

  /// Includes or excludes the value from the snapshots. Lock-free; callable from any
  /// thread, even after the channel is destroyed.
  void setEnabled(bool enabled) noexcept DATA_TAMER_NONBLOCKING;

  [[nodiscard]] bool isEnabled() const noexcept DATA_TAMER_NONBLOCKING;

private:
  std::shared_ptr<ChannelSharedState> state_;
  std::weak_ptr<LogChannel> channel_;  // destructor only
  Storage value_;
  RegistrationID id_;
};

template <typename T>
inline void LoggedValue<T>::setEnabled(bool enabled) noexcept DATA_TAMER_NONBLOCKING
{
  details::setSeriesEnabled(*state_, id_.index_, enabled);
}

template <typename T>
inline bool LoggedValue<T>::isEnabled() const noexcept DATA_TAMER_NONBLOCKING
{
  return details::isSeriesEnabled(*state_, id_.index_);
}

template <typename T>
inline void LoggedValue<T>::set(const T& val)
{
  if constexpr(kAtomic)
  {
    value_.store(val, std::memory_order_relaxed);
  }
  else
  {
    WriteTransaction transaction(*state_);
    value_ = val;
  }
}

template <typename T>
inline T LoggedValue<T>::get() const
{
  if constexpr(kAtomic)
  {
    return value_.load(std::memory_order_relaxed);
  }
  else
  {
    WriteTransaction transaction(*state_);
    return value_;
  }
}

template <typename T>
inline MutablePtr<T> LoggedValue<T>::getMutablePtr()
{
  static_assert(!kAtomic, "scalar LoggedValues are atomic: use set()/get()");
  return MutablePtr<T>(&value_, *state_);
}

template <typename T>
inline ConstPtr<T> LoggedValue<T>::getConstPtr() const
{
  static_assert(!kAtomic, "scalar LoggedValues are atomic: use set()/get()");
  return ConstPtr<T>(&value_, *state_);
}

}  // namespace DataTamer2

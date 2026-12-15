#include "data_tamer_v2/channel.hpp"
#include "data_tamer_v2/contrib/SerializeMe.hpp"
#include "data_tamer_v2/sinks/dummy_sink.hpp"

#include "alloc_counter.hpp"
#include "gate.hpp"
#include "test_sinks.hpp"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

using namespace DataTamer2;
using DataTamerTest::AllocCounter;
using DataTamerTest::Recording;

namespace PublishedTest
{
// Three fields that only one write sets together: a torn value is visible.
struct State
{
  uint64_t counter = 0;
  uint64_t twice = 0;
  uint64_t thrice = 0;
};

template <typename AddField>
std::string_view TypeDefinition(State& state, AddField& add)
{
  add("counter", &state.counter);
  add("twice", &state.twice);
  add("thrice", &state.thrice);
  return "PublishedState";
}

State stateOf(uint64_t counter)
{
  return { counter, 2 * counter, 3 * counter };
}

/// Reads the next T of `in`, or throws if it is too short.
template <typename T>
T next(SerializeMe::SpanBytesConst& in)
{
  T value{};
  SerializeMe::DeserializeFromBuffer(in, value);
  return value;
}

/// The State at the front of a payload.
State decode(const PayloadVector& payload)
{
  SerializeMe::SpanBytesConst in(payload);
  return next<State>(in);
}

bool consistent(const State& state)
{
  return state.twice == 2 * state.counter && state.thrice == 3 * state.counter;
}
}  // namespace PublishedTest

using PublishedTest::decode;
using PublishedTest::next;
using PublishedTest::State;
using PublishedTest::stateOf;

TEST(PublishedValue, IsNotMovableOrCopyable)
{
  static_assert(!std::is_copy_constructible_v<PublishedValue<State>>);
  static_assert(!std::is_copy_assignable_v<PublishedValue<State>>);
  static_assert(!std::is_move_constructible_v<PublishedValue<State>>);
  static_assert(!std::is_move_assignable_v<PublishedValue<State>>);
  static_assert(noexcept(std::declval<PublishedValue<State>&>().set(State{})));
  static_assert(!noexcept(std::declval<PublishedValue<std::vector<double>>&>().set({})));
}

TEST(PublishedValue, RecordsTheInitialValueThenTheLatestPublished)
{
  Recording rec;
  auto value = rec.channel->createPublishedValue<State>("state", stateOf(1));
  ASSERT_EQ(rec.field().type_name, "PublishedState");
  ASSERT_EQ(decode(rec.payload()).counter, 1u);

  value->set(stateOf(2));
  value->set(stateOf(3));  // the latest wins
  ASSERT_EQ(decode(rec.payload()).counter, 3u);
  // Nothing new: the same value again.
  ASSERT_EQ(decode(rec.payload()).counter, 3u);
  ASSERT_EQ(decode(rec.payload()).counter, 3u);

  // Every buffer comes round to the writer.
  for(uint64_t i = 4; i < 20; i++)
  {
    value->set(stateOf(i));
    const auto state = decode(rec.payload());
    ASSERT_EQ(state.counter, i);
    ASSERT_TRUE(PublishedTest::consistent(state));
  }
}

TEST(PublishedValue, RecordsLikeARegisteredVariableOfTheSameType)
{
  Recording plain;
  State variable = stateOf(7);
  plain.channel->registerValue("state", &variable);

  Recording published;
  auto value = published.channel->createPublishedValue<State>("state", stateOf(7));

  ASSERT_EQ(published.channel->getSchema().hash, plain.channel->getSchema().hash);
  ASSERT_EQ(published.payload(), plain.payload());
}

TEST(PublishedValue, SetAndSnapshotDoNotAllocate)
{
  Recording rec;
  auto& channel = rec.channel;
  auto& sink = rec.sink;
  auto value = channel->createPublishedValue<State>("state");
  auto pair = channel->createPublishedValue<std::array<double, 2>>("pair");
  channel->startLogging();
  bool all_ok = true;
  {
    AllocCounter::Scope scope;
    for(uint64_t i = 0; i < 32; i++)
    {
      value->set(stateOf(i));
      pair->set({ double(i), double(i) });
      value->setEnabled(value->isEnabled());
      all_ok = all_ok && channel->tryTakeSnapshot() == SnapshotResult::ok;
    }
    ASSERT_EQ(scope.allocations(), 0u);
  }
  ASSERT_TRUE(all_ok);
  sink.drain();
  ASSERT_EQ(decode(sink->latestSnapshot().payload).counter, 31u);
}

TEST(PublishedValue, PublishFillsAVectorInPlaceWithoutAllocating)
{
  Recording rec;
  // Each of the three buffers is a copy of the initial value: 8 elements of capacity.
  auto value = rec.channel->createPublishedValue<std::vector<uint32_t>>(
      "numbers", std::vector<uint32_t>(8, 0));
  ASSERT_TRUE(rec.field().is_vector);
  ASSERT_EQ(rec.payloadSize(), sizeof(uint32_t) + 8 * sizeof(uint32_t));
  {
    AllocCounter::Scope scope;
    for(uint32_t round = 1; round <= 6; round++)
    {
      value->publish([round](std::vector<uint32_t>& numbers) {
        numbers.assign(round, round);  // an older value is in it: replace all of it
      });
    }
    ASSERT_EQ(scope.allocations(), 0u);
  }
  const auto payload = rec.payload();
  SerializeMe::SpanBytesConst in(payload);
  ASSERT_EQ(next<std::vector<uint32_t>>(in), std::vector<uint32_t>(6, 6));
  ASSERT_EQ(in.size(), 0u);
}

TEST(PublishedValue, AWriterThatThrowsPublishesNothing)
{
  Recording rec;
  auto value = rec.channel->createPublishedValue<State>("state", stateOf(1));
  ASSERT_THROW(value->publish([](State& state) {
    state.counter = 99;  // half a write
    throw std::runtime_error("writer failed");
  }),
               std::runtime_error);
  ASSERT_EQ(decode(rec.payload()).counter, 1u);
  value->set(stateOf(2));
  ASSERT_EQ(decode(rec.payload()).counter, 2u);
}

TEST(PublishedValue, RecordsTextsAndArrays)
{
  Recording rec;
  auto text = rec.channel->createPublishedValue<std::string>("text", "idle");
  auto array = rec.channel->createPublishedValue<std::array<float, 3>>("array");
  ASSERT_EQ(rec.field(0).type, BasicType::STRING);
  ASSERT_EQ(rec.field(1).array_size, 3u);

  text->set("moving");
  array->set({ 1.0f, 2.0f, 3.0f });
  const auto payload = rec.payload();
  SerializeMe::SpanBytesConst in(payload);
  ASSERT_EQ(next<std::string>(in), "moving");
  ASSERT_EQ((next<std::array<float, 3>>(in)), (std::array<float, 3>{ 1.0f, 2.0f, 3.0f }));
  ASSERT_EQ(in.size(), 0u);
}

// The reason PublishedValue exists: a writer stopped in the middle of a write (here
// parked, in production preempted) holds nothing the snapshot needs.
TEST(PublishedValue, AWriterStoppedInTheMiddleOfAWriteDoesNotBlockTheSnapshot)
{
  Recording rec;
  auto& channel = rec.channel;
  auto& sink = rec.sink;
  auto value = channel->createPublishedValue<State>("state", stateOf(1));
  channel->startLogging();

  DataTamerTest::Gate gate;
  std::thread writer([&] {
    value->publish([&](State& state) {
      state.counter = 2;  // torn until the two fields below are written
      gate.pause();
      state.twice = 4;
      state.thrice = 6;
    });
  });
  // EXPECT, not ASSERT, until the writer is released and joined: returning early
  // would destroy a joinable thread.
  EXPECT_TRUE(gate.waitEntered());
  for(int i = 0; i < 3; i++)
  {
    EXPECT_EQ(channel->tryTakeSnapshot(), SnapshotResult::ok);
    sink.drain();
    const auto state = decode(sink->latestSnapshot().payload);
    EXPECT_EQ(state.counter, 1u);
    EXPECT_TRUE(PublishedTest::consistent(state));
  }
  gate.release();
  writer.join();
  ASSERT_EQ(channel->tryTakeSnapshot(), SnapshotResult::ok);
  sink.drain();
  ASSERT_EQ(decode(sink->latestSnapshot().payload).counter, 2u);
  ASSERT_EQ(channel->writeLockContended(), 0u);
}

TEST(PublishedValue, ABusyWriterNeverBlocksOrTearsASnapshot)
{
  Recording rec;
  auto& channel = rec.channel;
  auto& sink = rec.sink;
  auto first = channel->createPublishedValue<State>("first");
  auto second = channel->createPublishedValue<State>("second");
  channel->startLogging();

  std::atomic<bool> run{ true };
  std::atomic<bool> started{ false };
  std::thread writer([&] {
    for(uint64_t i = 1; run.load(std::memory_order_relaxed); i++)
    {
      first->set(stateOf(i));
      second->publish([i](State& state) { state = stateOf(i); });
      started.store(true, std::memory_order_relaxed);
    }
  });
  while(!started.load(std::memory_order_relaxed))
  {
    std::this_thread::yield();
  }

  uint64_t not_ok = 0, torn = 0, went_back = 0;
  State previous_first, previous_second;
  for(int i = 0; i < 20000; i++)
  {
    not_ok += channel->tryTakeSnapshot() != SnapshotResult::ok;
    sink.drain();
    const auto payload = sink->latestSnapshot().payload;
    SerializeMe::SpanBytesConst in(payload);
    const auto now_first = next<State>(in);
    const auto now_second = next<State>(in);
    torn += !PublishedTest::consistent(now_first);
    torn += !PublishedTest::consistent(now_second);
    went_back += now_first.counter < previous_first.counter;
    went_back += now_second.counter < previous_second.counter;
    previous_first = now_first;
    previous_second = now_second;
  }
  run = false;
  writer.join();

  ASSERT_EQ(not_ok, 0u);
  ASSERT_EQ(torn, 0u);
  ASSERT_EQ(went_back, 0u);
  ASSERT_GT(previous_first.counter, 0u);
  ASSERT_EQ(channel->writeLockContended(), 0u);

  // The last values published are the ones recorded.
  first->set(stateOf(5));
  ASSERT_EQ(channel->tryTakeSnapshot(), SnapshotResult::ok);
  sink.drain();
  ASSERT_EQ(decode(sink->latestSnapshot().payload).counter, 5u);
}

TEST(PublishedValue, ADisabledValueIsLeftOutAndKeepsWhatWasPublished)
{
  Recording rec;
  auto value = rec.channel->createPublishedValue<State>("state", stateOf(1));
  ASSERT_TRUE(value->isEnabled());
  value->setEnabled(false);
  ASSERT_FALSE(value->isEnabled());
  ASSERT_EQ(rec.payloadSize(), 0u);

  value->set(stateOf(2));  // stays disabled
  ASSERT_EQ(rec.payloadSize(), 0u);
  value->set(stateOf(3));
  value->setEnabled(true);
  ASSERT_EQ(decode(rec.payload()).counter, 3u);
}

TEST(PublishedValue, WorksAfterTheChannelIsDestroyed)
{
  auto channel = LogChannel::create("chan");
  auto value = channel->createPublishedValue<State>("state");
  channel.reset();
  value->set(stateOf(1));
  value->publish([](State& state) { state = stateOf(2); });
  value->setEnabled(false);
  ASSERT_FALSE(value->isEnabled());
}

TEST(PublishedValue, DestructionUnregistersAndTheNameCanBeUsedAgain)
{
  Recording rec;
  auto value = rec.channel->createPublishedValue<State>("state", stateOf(1));
  ASSERT_EQ(decode(rec.payload()).counter, 1u);
  value.reset();
  ASSERT_EQ(rec.payloadSize(), 0u);

  // By a variable: the snapshots read it, not the buffers of the destroyed value.
  State variable = stateOf(5);
  const auto id = rec.channel->registerValue("state", &variable);
  ASSERT_EQ(decode(rec.payload()).counter, 5u);
  variable = stateOf(6);
  ASSERT_EQ(decode(rec.payload()).counter, 6u);
  rec.channel->unregister(id);

  // And by another PublishedValue.
  value = rec.channel->createPublishedValue<State>("state", stateOf(8));
  ASSERT_EQ(decode(rec.payload()).counter, 8u);
  value->set(stateOf(9));
  ASSERT_EQ(decode(rec.payload()).counter, 9u);
}

TEST(PublishedValue, ARefusedNameLeavesTheChannelUnchanged)
{
  Recording rec;
  auto value = rec.channel->createPublishedValue<State>("state", stateOf(1));
  const auto hash = rec.channel->getSchema().hash;
  ASSERT_THROW((void)rec.channel->createPublishedValue<State>("state"),
               std::runtime_error);
  ASSERT_THROW((void)rec.channel->createPublishedValue<State>("bad name"),
               std::runtime_error);
  ASSERT_EQ(rec.channel->getSchema().hash, hash);
  value->set(stateOf(2));
  ASSERT_EQ(decode(rec.payload()).counter, 2u);
}

// Creating a value is a control operation that takes the write mutex: it nests in the
// caller's transaction.
TEST(PublishedValue, CanBeCreatedInsideATransactionAndAfterLoggingStarted)
{
  Recording rec;
  auto first = rec.channel->createPublishedValue<State>("state", stateOf(1));
  ASSERT_EQ(decode(rec.payload()).counter, 1u);
  first.reset();
  {
    auto transaction = rec.channel->scopedWrite();
    first = rec.channel->createPublishedValue<State>("state", stateOf(2));
  }
  ASSERT_EQ(decode(rec.payload()).counter, 2u);
}

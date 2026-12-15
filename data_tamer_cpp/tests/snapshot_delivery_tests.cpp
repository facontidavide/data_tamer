// What the result of a snapshot call promises for each sink of the channel, end to end
// and through the public API only:
// - a sink receives every snapshot it took, once, in order, with the values of the cycle
//   that took it;
// - a sink that falls behind by no more than the pool capacity loses nothing;
// - past that, it loses its own excess and nothing else: the other sinks of the channel
//   receive every snapshot.
//
// Most sinks here deliver on drain() only (Delivery::Manual): a sink that is not drained
// is a stalled one, without a thread or a sleep.

#include "data_tamer_v2/channel.hpp"
#include "data_tamer_v2/sinks/mcap_sink.hpp"

#include "alloc_counter.hpp"
#include "delivery_checks.hpp"
#include "gate.hpp"
#include "mcap_test_utils.hpp"
#include "test_sinks.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <numeric>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace DataTamer2;
using DataTamerTest::AllocCounter;
using DataTamerTest::CollectingSink;
using DataTamerTest::droppedBy;
using DataTamerTest::Gate;
using DataTamerTest::problemsOf;
using DataTamerTest::Record;

namespace SnapshotDeliveryTest
{
using Sink = DataTamerTest::Attached<CollectingSink>;
using Cycles = std::vector<int64_t>;

/// first, first + 1, ... last.
Cycles cycles(int64_t first, int64_t last)
{
  Cycles result(size_t(last - first + 1));
  std::iota(result.begin(), result.end(), first);
  return result;
}

Cycles operator+(Cycles a, const Cycles& b)
{
  a.insert(a.end(), b.begin(), b.end());
  return a;
}

/// The cycles `sink` received, each with its own values.
Cycles received(const Sink& sink)
{
  Cycles result;
  for(const auto& record : sink->records())
  {
    result.push_back(record.cycle);
    EXPECT_EQ(problemsOf({ record }, record.cycle, record.cycle), "");
  }
  return result;
}

Sink undrained()
{
  return DataTamerTest::manual<CollectingSink>();
}

enum class Call
{
  tryTakeSnapshot,
  takeSnapshot
};

/// A control loop that logs one channel, with the call under test.
class SnapshotDelivery : public testing::TestWithParam<Call>
{
protected:
  void SetUp() override
  {
    channel->registerValue("loop/position", &position_);
    channel->registerValue("loop/joints", &joints_);
  }

  // Both calls: the payload never outgrows its slot here.
  void TearDown() override { EXPECT_EQ(heap_use_, 0u) << "a snapshot used the heap"; }

  void start(size_t pool_capacity, const std::vector<Sink>& sinks)
  {
    channel->setPoolCapacity(pool_capacity);
    for(const auto& sink : sinks)
    {
      channel->addDataSink(sink);
    }
    channel->startLogging();
  }

  /// One cycle: 1, 2, 3, ...
  SnapshotResult cycle()
  {
    ++cycle_;
    position_ = double(cycle_);
    joints_.assign(joints_.size(), float(cycle_));
    const std::chrono::nanoseconds timestamp(cycle_);
    AllocCounter::Scope scope;
    const auto result = GetParam() == Call::takeSnapshot ?
                            channel->takeSnapshot(timestamp) :
                            channel->tryTakeSnapshot(timestamp);
    heap_use_ += scope.allocations() + scope.deallocations();
    return result;
  }

  /// `count` cycles, `drained` delivering after each. Returns how many had `expected`
  /// as their result.
  int64_t run(int64_t count, SnapshotResult expected,
              const std::vector<Sink>& drained = {})
  {
    int64_t matching = 0;
    for(int64_t i = 0; i < count; ++i)
    {
      matching += cycle() == expected;
      for(const auto& sink : drained)
      {
        sink.drain();
      }
    }
    return matching;
  }

  std::shared_ptr<LogChannel> channel = LogChannel::create("channel");

private:
  double position_ = 0;
  std::vector<float> joints_ = std::vector<float>(6, 0);
  int64_t cycle_ = 0;
  size_t heap_use_ = 0;
};

INSTANTIATE_TEST_SUITE_P(, SnapshotDelivery,
                         testing::Values(Call::tryTakeSnapshot, Call::takeSnapshot),
                         [](const auto& info) {
                           return info.param == Call::takeSnapshot ? "takeSnapshot" :
                                                                     "tryTakeSnapshot";
                         });

// The checks find what they are for, or a passing test below means nothing.
TEST(DeliveryChecks, FindEachKindOfBadData)
{
  const auto record = [](int64_t cycle, double loop, double plan, double plan_too) {
    return Record{ cycle,
                   { { "loop/a", loop }, { "plan/a", plan }, { "plan/b", plan_too } } };
  };
  const std::vector<Record> good = { record(1, 1, 7, 7), record(2, 2, 7, 7),
                                     record(3, 3, 8, 8) };
  EXPECT_EQ(problemsOf(good, 1, 3), "");
  EXPECT_EQ(problemsOf({ good[0], good[2] }, 1, 3), "1 lost; of 3 snapshots");
  EXPECT_EQ(problemsOf({ good[0], good[1], good[1], good[2] }, 1, 3),
            "1 repeated or unexpected; of 3 snapshots");
  EXPECT_EQ(problemsOf({ good[0], good[2], record(2, 2, 8, 8) }, 1, 3),
            "1 out of order; of 3 snapshots");
  EXPECT_EQ(problemsOf({ good[0], record(2, 3, 7, 7), good[2] }, 1, 3),
            "1 with the loop's values of another cycle; of 3 snapshots");
  EXPECT_EQ(problemsOf({ good[0], record(2, 2, 8, 7), good[2] }, 1, 3),
            "1 half-written; of 3 snapshots");
  EXPECT_EQ(problemsOf({ good[0], good[1], record(3, 3, 6, 6) }, 1, 3),
            "1 older than the one before; of 3 snapshots");
}

//---------------- One sink ----------------

TEST_P(SnapshotDelivery, OneSinkReceivesEveryCycle)
{
  const auto sink = DataTamerTest::attach<CollectingSink>(SinkWorker::Delivery::Threaded);
  start(4000, { sink });
  EXPECT_EQ(run(4000, SnapshotResult::ok), 4000);
  sink.worker->stop();  // delivers what is queued
  EXPECT_EQ(problemsOf(sink->records(), 1, 4000), "");
}

// Three seconds at 1 kHz, for a small snapshot and without setPoolCapacity().
TEST_P(SnapshotDelivery, OneSinkLosesNothingInAStallWithTheDefaultCapacity)
{
  const auto sink = undrained();
  channel->addDataSink(sink);
  channel->startLogging();
  EXPECT_EQ(run(3000, SnapshotResult::ok), 3000);
  sink.drain();
  EXPECT_EQ(problemsOf(sink->records(), 1, 3000), "");
}

TEST_P(SnapshotDelivery, OneSinkPastTheCapacityLosesOnlyTheExcess)
{
  const auto sink = undrained();
  start(8, { sink });
  EXPECT_EQ(run(8, SnapshotResult::ok), 8);
  EXPECT_EQ(run(5, SnapshotResult::pool_exhausted), 5);  // cycles 9 to 13
  sink.drain();
  EXPECT_EQ(run(8, SnapshotResult::ok), 8);  // it recovered, with its whole capacity
  sink.drain();

  EXPECT_EQ(received(sink), cycles(1, 8) + cycles(14, 21));
  // Lost for every sink of the channel: counted there, not in dropped_by_sink.
  EXPECT_EQ(channel->stats().pool_exhausted, 5u);
  EXPECT_EQ(droppedBy(channel->stats(), sink), 0u);
}

//---------------- Several sinks ----------------

TEST_P(SnapshotDelivery, EverySinkReceivesEveryCycle)
{
  const auto path = DataTamerTest::tempPath("snapshot_delivery");
  const auto first =
      DataTamerTest::attach<CollectingSink>(SinkWorker::Delivery::Threaded);
  const auto second =
      DataTamerTest::attach<CollectingSink>(SinkWorker::Delivery::Threaded);
  const auto file = SinkWorker::create<MCAPSink>(path);
  channel->addDataSink(file);
  start(4000, { first, second });
  EXPECT_EQ(run(4000, SnapshotResult::ok), 4000);
  first.worker->stop();
  second.worker->stop();
  file->stop();
  EXPECT_EQ(problemsOf(first->records(), 1, 4000), "");
  EXPECT_EQ(problemsOf(second->records(), 1, 4000), "");
  EXPECT_EQ(problemsOf(DataTamerTest::recordsOfFile(path), 1, 4000), "");
  std::filesystem::remove(path);
}

// Whatever its place among the sinks.
TEST_P(SnapshotDelivery, AStalledSinkLosesItsOwnExcessAndNothingElse)
{
  const std::vector<Sink> sinks = { undrained(), undrained(), undrained() };
  start(8, sinks);
  int64_t first = 1;
  for(const auto& stalled : sinks)
  {
    std::vector<Sink> healthy;
    for(const auto& sink : sinks)
    {
      if(sink.sink != stalled.sink)
      {
        healthy.push_back(sink);
      }
    }
    EXPECT_EQ(run(8, SnapshotResult::ok, healthy), 8);
    EXPECT_EQ(run(50, SnapshotResult::partial, healthy), 50);
    stalled.drain();
    EXPECT_EQ(run(2, SnapshotResult::ok, sinks), 2);  // it recovered

    for(const auto& sink : sinks)
    {
      auto got = received(sink);
      got.erase(got.begin(), std::lower_bound(got.begin(), got.end(), first));
      EXPECT_EQ(got, sink.sink == stalled.sink ?
                         cycles(first, first + 7) + cycles(first + 58, first + 59) :
                         cycles(first, first + 59));
    }
    first += 60;
  }
  const auto stats = channel->stats();
  EXPECT_EQ(stats.accepted, 180u);
  EXPECT_EQ(stats.pool_exhausted, 0u);  // no snapshot was lost for every sink
  for(const auto& sink : sinks)
  {
    EXPECT_EQ(droppedBy(stats, sink), 50u);
  }
}

// Sinks that stall one after the other hold different snapshots, the most memory a
// channel can need: each still has its whole capacity.
TEST_P(SnapshotDelivery, SinksThatStallAtDifferentTimesEachKeepTheirCapacity)
{
  std::vector<Sink> sinks;
  for(size_t i = 0; i < LogChannel::kMaxSinks; ++i)
  {
    sinks.push_back(undrained());
  }
  start(4, sinks);
  std::vector<Sink> healthy = sinks;
  while(!healthy.empty())  // sink number i holds the cycles from 10 * i + 1 on
  {
    healthy.erase(healthy.begin());
    const auto expected =
        healthy.size() + 1 == sinks.size() ? SnapshotResult::ok : SnapshotResult::partial;
    EXPECT_EQ(run(4, expected, healthy), 4);
    EXPECT_EQ(
        run(6, healthy.empty() ? SnapshotResult::pool_exhausted : SnapshotResult::partial,
            healthy),
        6);
  }
  for(size_t i = 0; i < sinks.size(); ++i)
  {
    sinks[i].drain();
    const auto stall = int64_t(10 * i);
    EXPECT_EQ(received(sinks[i]), cycles(1, stall + 4)) << "sink " << i;
  }
}

// A stalled worker thread holds one more snapshot than its queue: the one that its
// onSnapshot() has not returned from.
TEST_P(SnapshotDelivery, SinksStuckInTheirCallbackCostTheOthersNothing)
{
  Gate gates[2];
  std::vector<Sink> stuck;
  for(auto& gate : gates)
  {
    stuck.push_back(
        DataTamerTest::attach<CollectingSink>(SinkWorker::Delivery::Threaded, &gate));
  }
  const auto healthy = undrained();
  start(1, { stuck[0], stuck[1], healthy });  // a queue of one: no slot to spare
  stuck[1].worker->stop();
  for(size_t i = 0; i < 2; ++i)  // they hold different snapshots
  {
    stuck[i].worker->start();
    EXPECT_EQ(run(1, SnapshotResult::partial, { healthy }), 1);  // in the callback
    ASSERT_TRUE(gates[i].waitEntered());
    EXPECT_EQ(run(1, SnapshotResult::partial, { healthy }), 1);  // in the queue
    EXPECT_EQ(run(50, SnapshotResult::partial, { healthy }), 50);
  }
  for(size_t i = 0; i < 2; ++i)
  {
    gates[i].release();
    stuck[i].worker->stop();
  }
  EXPECT_EQ(problemsOf(healthy->records(), 1, 104), "");
  EXPECT_EQ(received(stuck[0]), cycles(1, 2));
  EXPECT_EQ(received(stuck[1]), cycles(53, 54));
}

// Both sinks refuse it, each for its own reason.
TEST_P(SnapshotDelivery, AFullSinkAndAStoppedOneRejectTheSnapshot)
{
  const auto full = undrained();
  const auto stopped = undrained();
  start(2, { full, stopped });
  EXPECT_EQ(run(2, SnapshotResult::ok, { stopped }), 2);
  stopped.worker->stop();
  EXPECT_EQ(run(3, SnapshotResult::rejected), 3);
  stopped.worker->start();
  EXPECT_EQ(run(1, SnapshotResult::partial, { full, stopped }), 1);
  EXPECT_EQ(received(full), cycles(1, 2));
  EXPECT_EQ(received(stopped), cycles(1, 2) + cycles(6, 6));
  const auto stats = channel->stats();
  EXPECT_EQ(droppedBy(stats, full), 4u);
  EXPECT_EQ(droppedBy(stats, stopped), 3u);
  EXPECT_EQ(stats.pool_exhausted, 0u);
}

// removeDataSink() leaves what is queued to the worker, which still delivers it: the sink
// attached next needs its own capacity beside it.
TEST_P(SnapshotDelivery, SinksAttachedAndRemovedWhileStalledCostTheOthersNothing)
{
  const auto healthy = undrained();
  start(8, { healthy });
  const auto stalled = undrained();
  Cycles expected;
  for(int64_t round = 0; round < 5; ++round)
  {
    const int64_t first = 20 * round + 1;
    channel->addDataSink(stalled);
    EXPECT_EQ(run(8, SnapshotResult::ok, { healthy }), 8) << "round " << round;
    EXPECT_EQ(run(2, SnapshotResult::partial, { healthy }), 2) << "round " << round;
    channel->removeDataSink(stalled);
    EXPECT_EQ(run(10, SnapshotResult::ok, { healthy }), 10) << "round " << round;
    expected = expected + cycles(first, first + 7);
  }
  stalled.drain();
  EXPECT_EQ(received(stalled), expected);
  EXPECT_EQ(problemsOf(healthy->records(), 1, 100), "");
}

// A fast sink and one that cannot keep up.
TEST_P(SnapshotDelivery, ASlowSinkTakesWhatItCanAndTheFastOneEverything)
{
  constexpr int64_t kCycles = 3000;
  const auto fast = undrained();
  const auto slow = DataTamerTest::attach<CollectingSink>(
      SinkWorker::Delivery::Threaded, nullptr, std::chrono::microseconds(100));
  start(16, { slow, fast });
  Cycles taken_by_all;
  for(int64_t i = 1; i <= kCycles; ++i)
  {
    const auto result = cycle();
    EXPECT_TRUE(accepted(result));
    if(result == SnapshotResult::ok)
    {
      taken_by_all.push_back(i);
    }
    fast.drain();
  }
  slow.worker->stop();
  EXPECT_EQ(problemsOf(fast->records(), 1, kCycles), "");
  EXPECT_EQ(received(slow), taken_by_all);
  EXPECT_EQ(droppedBy(channel->stats(), slow),
            uint64_t(kCycles) - uint64_t(taken_by_all.size()));
  EXPECT_LT(taken_by_all.size(), size_t(kCycles)) << "the slow sink kept up: no test";
}

}  // namespace SnapshotDeliveryTest

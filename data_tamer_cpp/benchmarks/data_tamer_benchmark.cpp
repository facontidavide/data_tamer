#include <benchmark/benchmark.h>
#include "data_tamer_v2/channel.hpp"
#include "data_tamer_v2/data_sink.hpp"
#include "data_tamer_v2/data_tamer.hpp"
#include "data_tamer_v2/details/snapshot_pool.hpp"
#include "write_mutex.hpp"
#include "geometry_types.hpp"
#include "alloc_counter.hpp"
#include "null_sink.hpp"

#include <atomic>
#include <array>
#include <chrono>
#include <mutex>
#include <thread>

using namespace DataTamer2;

/// Warm up, then time takeSnapshot() while counting the allocations it makes
/// on this thread; reports them as the "allocs/op" counter.
static void measureSnapshots(benchmark::State& state, LogChannel& channel)
{
  (void)channel.takeSnapshot();  // warm-up: buffers reach their steady-state capacity
  (void)channel.takeSnapshot();

  DataTamerTest::AllocCounter::Scope scope;  // outside the timed loop
  for(auto _ : state)
  {
    (void)channel.takeSnapshot();
  }
  state.counters["allocs/op"] = double(scope.allocations()) / double(state.iterations());
}

static void DT_Doubles(benchmark::State& state)
{
  std::vector<double> values(size_t(state.range(0)));
  auto registry = ChannelsRegistry();
  auto channel = registry.getChannel("channel");
  channel->addDataSink(NullSink::create());
  channel->registerValue("values", &values);
  measureSnapshots(state, *channel);
}

static void DT_PoseType(benchmark::State& state)
{
  std::vector<TestTypes::Pose> poses(size_t(state.range(0)));
  auto registry = ChannelsRegistry();
  auto channel = registry.getChannel("channel");
  channel->addDataSink(NullSink::create());
  channel->registerValue("values", &poses);
  measureSnapshots(state, *channel);
}

// 1000 doubles, N sinks
static void DT_MultiSink(benchmark::State& state)
{
  std::vector<double> values(1000);
  auto registry = ChannelsRegistry();
  auto channel = registry.getChannel("channel");
  for(int i = 0; i < state.range(0); i++)
  {
    channel->addDataSink(NullSink::create());
  }
  channel->registerValue("values", &values);
  measureSnapshots(state, *channel);
}

// LoggedValue<double>::set from the calling thread
static void DT_LoggedValueSet(benchmark::State& state)
{
  auto registry = ChannelsRegistry();
  auto channel = registry.getChannel("channel");
  channel->addDataSink(NullSink::create());
  std::vector<std::shared_ptr<LoggedValue<double>>> values;
  for(int i = 0; i < state.range(0); i++)
  {
    values.push_back(channel->createLoggedValue<double>("v" + std::to_string(i)));
  }
  double x = 0;
  for(auto _ : state)
  {
    for(auto& v : values)
    {
      v->set(x);
    }
    x += 1.0;
  }
  state.SetItemsProcessed(state.iterations() * state.range(0));
}

// takeSnapshot on this thread while another thread hammers set() on 100 LoggedValues
static void snapshotWithWriter(benchmark::State& state, bool transactions)
{
  auto registry = ChannelsRegistry();
  auto channel = registry.getChannel("channel");
  channel->addDataSink(NullSink::create());
  std::vector<std::shared_ptr<LoggedValue<double>>> values;
  for(int i = 0; i < 100; i++)
  {
    values.push_back(channel->createLoggedValue<double>("v" + std::to_string(i)));
  }
  std::vector<double> plain(1000);
  channel->registerValue("plain", &plain);

  std::atomic_bool run{ true };
  std::thread writer([&] {
    double x = 0;
    while(run)
    {
      if(transactions)
      {
        auto transaction = channel->scopedWrite();
        for(auto& v : values)
        {
          v->set(x);
        }
      }
      else
      {
        for(auto& v : values)
        {
          v->set(x);
        }
      }
      x += 1.0;
    }
  });

  measureSnapshots(state, *channel);
  run = false;
  writer.join();
}

static void DT_SnapshotWithWriter(benchmark::State& state)
{
  snapshotWithWriter(state, false);
}

static void DT_SnapshotWithTransactionWriter(benchmark::State& state)
{
  snapshotWithWriter(state, true);
}

// takeSnapshot() of 100 doubles that another thread rewrites as fast as it can:
// with LoggedValue::set(), which takes the write mutex, and with PublishedValue::set(),
// which swaps buffers. "blocked/op" is the share of snapshots that returned `blocked`.
enum class ArrayWriter
{
  none,
  logged,
  published
};

static void snapshotWithArrayWriter(benchmark::State& state, ArrayWriter kind)
{
  using Array = std::array<double, 100>;
  auto registry = ChannelsRegistry();
  auto channel = registry.getChannel("channel");
  channel->addDataSink(NullSink::create());
  std::shared_ptr<LoggedValue<Array>> logged;
  std::shared_ptr<PublishedValue<Array>> published;
  if(kind == ArrayWriter::published)
  {
    published = channel->createPublishedValue<Array>("array");
  }
  else
  {
    logged = channel->createLoggedValue<Array>("array");
  }
  channel->startLogging();

  std::atomic_bool run{ true };
  std::thread writer([&] {
    Array values{};
    while(run && kind != ArrayWriter::none)
    {
      values.fill(values[0] + 1.0);
      if(published)
      {
        published->set(values);
      }
      else
      {
        logged->set(values);
      }
    }
  });

  uint64_t blocked = 0;
  for(auto _ : state)
  {
    blocked += channel->takeSnapshot() == SnapshotResult::blocked;
  }
  run = false;
  writer.join();
  state.counters["blocked/op"] = double(blocked) / double(state.iterations());
}

static void DT_SnapshotArrayNoWriter(benchmark::State& state)
{
  snapshotWithArrayWriter(state, ArrayWriter::none);
}

static void DT_SnapshotArrayLoggedValueWriter(benchmark::State& state)
{
  snapshotWithArrayWriter(state, ArrayWriter::logged);
}

static void DT_SnapshotArrayPublishedValueWriter(benchmark::State& state)
{
  snapshotWithArrayWriter(state, ArrayWriter::published);
}

static void DT_WriteMutexTryLock(benchmark::State& state)
{
  WriteMutex mutex;
  for(auto _ : state)
  {
    bool acquired = mutex.try_lock();
    benchmark::DoNotOptimize(acquired);
    mutex.unlock();
  }
}

static void DT_StdMutexTryLock(benchmark::State& state)
{
  std::mutex mutex;
  for(auto _ : state)
  {
    bool acquired = mutex.try_lock();
    benchmark::DoNotOptimize(acquired);
    mutex.unlock();
  }
}

static void DT_SnapshotPoolTryAcquire(benchmark::State& state)
{
  constexpr size_t kCapacity = 64;
  SnapshotPool pool(kCapacity, 0, 0);
  std::vector<PoolSlot*> busy;
  for(int64_t i = 0; i < state.range(0); ++i)
  {
    busy.push_back(pool.tryAcquire());
  }

  for(auto _ : state)
  {
    PoolSlot* slot = pool.tryAcquire();
    benchmark::DoNotOptimize(slot);
    SnapshotPool::release(slot);
  }
  for(PoolSlot* slot : busy)
  {
    SnapshotPool::release(slot);
  }
}

static void DT_SnapshotRefCloneDestroy(benchmark::State& state)
{
  auto pool = std::make_shared<SnapshotPool>(1, 0, 0);
  SnapshotRef original = SnapshotPool::adopt(pool, pool->tryAcquire());
  for(auto _ : state)
  {
    auto clone = original.clone();
    benchmark::DoNotOptimize(clone);
  }
}

static void DT_SnapshotPoolRoundTrip2Consumers(benchmark::State& state)
{
  auto pool = std::make_shared<SnapshotPool>(1, 0, 0);
  std::array<std::atomic<PoolSlot*>, 2> mailboxes{};
  std::atomic_bool run{ true };
  std::atomic<uint64_t> completed{ 0 };
  std::array<std::thread, 2> consumers;
  for(size_t i = 0; i < consumers.size(); ++i)
  {
    consumers[i] = std::thread([&, i] {
      while(run.load(std::memory_order_relaxed))
      {
        PoolSlot* slot = mailboxes[i].exchange(nullptr, std::memory_order_acquire);
        if(slot)
        {
          SnapshotPool::release(slot);
          completed.fetch_add(1, std::memory_order_release);
        }
        else
        {
          std::this_thread::yield();
        }
      }
    });
  }

  uint64_t expected = 0;
  for(auto _ : state)
  {
    PoolSlot* slot = pool->tryAcquire();
    for(auto& mailbox : mailboxes)
    {
      SnapshotPool::addRef(slot);
      mailbox.store(slot, std::memory_order_release);
    }
    SnapshotPool::release(slot);
    expected += mailboxes.size();
    while(completed.load(std::memory_order_acquire) != expected)
    {
      std::this_thread::yield();
    }
  }
  run.store(false, std::memory_order_relaxed);
  for(auto& consumer : consumers)
  {
    consumer.join();
  }
  state.SetLabel("one acquire/publish/release round-trip through two consumers");
}

BENCHMARK(DT_Doubles)->Arg(125)->Arg(250)->Arg(500)->Arg(1000)->Arg(2000);
BENCHMARK(DT_PoseType)->Arg(125)->Arg(250)->Arg(500)->Arg(1000);
BENCHMARK(DT_MultiSink)->Arg(1)->Arg(2)->Arg(4);
BENCHMARK(DT_LoggedValueSet)->Arg(10)->Arg(100)->Arg(1000);
BENCHMARK(DT_SnapshotWithWriter);
BENCHMARK(DT_SnapshotWithTransactionWriter);
BENCHMARK(DT_SnapshotArrayNoWriter);
BENCHMARK(DT_SnapshotArrayLoggedValueWriter);
BENCHMARK(DT_SnapshotArrayPublishedValueWriter);
BENCHMARK(DT_WriteMutexTryLock);
BENCHMARK(DT_StdMutexTryLock);
BENCHMARK(DT_SnapshotPoolTryAcquire)->ArgName("busy_slots")->Arg(0)->Arg(32)->Arg(63);
BENCHMARK(DT_SnapshotRefCloneDestroy);
BENCHMARK(DT_SnapshotPoolRoundTrip2Consumers);

BENCHMARK_MAIN();

#include "data_tamer_v2/channel.hpp"
#include "data_tamer_v2/details/snapshot_pool.hpp"

#include "alloc_counter.hpp"
#include "gate.hpp"
#include "paused_serializer.hpp"
#include "test_sinks.hpp"

#include <gtest/gtest.h>
#include <array>
#include <cstring>
#include <functional>
#include <future>
#include <thread>

using namespace DataTamer2;
using DataTamerTest::Attached;
using DataTamerTest::CustomValue;
using DataTamerTest::PausedSerializer;

namespace
{
struct RegisteredCustom
{
  uint64_t value = 42;
};
template <class AddField>
std::string_view TypeDefinition(RegisteredCustom& value, AddField& add)
{
  add("value", &value.value);
  return "RegisteredCustom";
}
struct RejectedCustom
{
  uint64_t value = 42;
};
template <class AddField>
std::string_view TypeDefinition(RejectedCustom& value, AddField& add)
{
  add("value", &value.value);
  return "RejectedCustom";
}

using DataTamerTest::Gate;

class ControlSink : public DataSink
{
public:
  Gate* add_gate = nullptr;
  bool reject_schema = false;
  size_t registrations = 0;
  Schema schema;
  std::vector<Snapshot> snapshots;
  std::function<void(const SnapshotRef&)> on_store;
  std::function<void(const Schema&)> on_schema;  // e.g. query the channel
  void onSchema(const Schema& value) override
  {
    if(add_gate)
    {
      add_gate->pause();
    }
    if(reject_schema)
    {
      throw std::runtime_error("schema");
    }
    if(on_schema)
    {
      on_schema(value);
    }
    ++registrations;
    schema = value;
  }
  void onSnapshot(const SnapshotRef& value) override
  {
    snapshots.push_back(*value);
    if(on_store)
    {
      on_store(value);
    }
  }
};

/// Manual delivery: snapshots reach the sink only when the test drains it.
Attached<ControlSink> controlSink()
{
  return DataTamerTest::manual<ControlSink>();
}

void checkPayloads(const ControlSink& sink, size_t fields)
{
  for(const auto& snapshot : sink.snapshots)
  {
    size_t offset = 0;
    for(size_t i = 0; i < fields; ++i)
    {
      if(GetBit(snapshot.active_mask, i))
      {
        ASSERT_GE(snapshot.payload.size(), offset + 8);
        uint64_t value = 0;
        std::memcpy(&value, snapshot.payload.data() + offset, 8);
        EXPECT_EQ(value, 42u);
        offset += 8;
      }
    }
    EXPECT_EQ(snapshot.payload.size(), offset);
  }
}
}  // namespace

TEST(ChannelControl, EightSinksDuplicateAndRemoval)
{
  auto channel = LogChannel::create("control");
  uint64_t value = 42;
  channel->registerValue("value", &value);
  std::vector<Attached<ControlSink>> sinks;
  for(int i = 0; i < 8; ++i)
  {
    sinks.push_back(controlSink());
    channel->addDataSink(sinks.back());
  }
  channel->addDataSink(sinks.front());
  EXPECT_EQ(channel->getNumberOfSinks(), 8u);
  EXPECT_THROW(channel->addDataSink(controlSink()), std::runtime_error);
  ASSERT_EQ(channel->takeSnapshot(), SnapshotResult::ok);
  for(auto& sink : sinks)
  {
    sink.drain();
    EXPECT_EQ(sink->registrations, 1u);
    EXPECT_EQ(sink->schema.hash, channel->getSchema().hash);
    EXPECT_EQ(sink->snapshots.size(), 1u);
    checkPayloads(*sink, 1);
  }
  channel->removeDataSink(sinks.front());
  channel->removeDataSink(sinks.front());
  ASSERT_EQ(channel->takeSnapshot(), SnapshotResult::ok);
  sinks.front().drain();
  EXPECT_EQ(sinks.front()->snapshots.size(), 1u);
  EXPECT_EQ(channel->getNumberOfSinks(), 7u);
}

TEST(ChannelControl, RejectsNullSink)
{
  auto channel = LogChannel::create("control");
  EXPECT_THROW(channel->addDataSink(nullptr), std::invalid_argument);
  EXPECT_EQ(channel->getNumberOfSinks(), 0u);
}

TEST(ChannelControl, WithoutSinksNothingFreezesUntilStartLogging)
{
  auto channel = LogChannel::create("control");
  uint64_t value = 42;
  channel->registerValue("value", &value);
  EXPECT_EQ(channel->takeSnapshot(), SnapshotResult::no_sinks);
  EXPECT_FALSE(channel->isLoggingStarted());
  channel->registerValue("late", &value);  // still allowed
  channel->startLogging();
  EXPECT_TRUE(channel->isLoggingStarted());
  EXPECT_THROW(channel->registerValue("later", &value), std::runtime_error);
  EXPECT_EQ(channel->takeSnapshot(), SnapshotResult::no_sinks);
  channel->startLogging();  // idempotent
}

TEST(ChannelControl, FirstTakeSnapshotStartsLoggingThenAllocatesNothing)
{
  auto channel = LogChannel::create("control");
  auto sink = controlSink();
  uint64_t value = 42;
  channel->registerValue("value", &value);
  channel->addDataSink(sink);
  EXPECT_EQ(channel->takeSnapshot(), SnapshotResult::ok);
  EXPECT_TRUE(channel->isLoggingStarted());
  EXPECT_EQ(sink->registrations, 1u);
  std::array<SnapshotResult, 3> results{};
  {
    DataTamerTest::AllocCounter::Scope scope;
    for(auto& result : results)
    {
      result = channel->takeSnapshot();
    }
    EXPECT_EQ(scope.allocations(), 0u);
  }
  for(const auto result : results)
  {
    EXPECT_EQ(result, SnapshotResult::ok);
  }
  sink.drain();
  EXPECT_EQ(sink->snapshots.size(), 4u);
  checkPayloads(*sink, 1);
}

TEST(ChannelControl, TakeSnapshotWithoutSinksKeepsTheSchemaOpenAndAllocatesNothing)
{
  auto channel = LogChannel::create("control");
  uint64_t value = 42;
  channel->registerValue("value", &value);
  std::array<SnapshotResult, 3> results{};
  {
    DataTamerTest::AllocCounter::Scope scope;
    for(auto& result : results)
    {
      result = channel->takeSnapshot();
    }
    EXPECT_EQ(scope.allocations(), 0u);
  }
  for(const auto result : results)
  {
    EXPECT_EQ(result, SnapshotResult::no_sinks);
  }
  EXPECT_FALSE(channel->isLoggingStarted());
  channel->registerValue("late", &value);  // still allowed
  auto sink = controlSink();
  channel->addDataSink(sink);  // seen by the next call, which starts logging
  EXPECT_EQ(channel->takeSnapshot(), SnapshotResult::ok);
  sink.drain();
  EXPECT_EQ(sink->snapshots.size(), 1u);
}

TEST(ChannelControl, TakeSnapshotRetriesAFailedStart)
{
  auto channel = LogChannel::create("control");
  auto sink = controlSink();
  uint64_t value = 42;
  channel->registerValue("value", &value);
  channel->addDataSink(sink);
  sink->reject_schema = true;
  EXPECT_EQ(channel->takeSnapshot(), SnapshotResult::start_failed);
  EXPECT_FALSE(channel->isLoggingStarted());
  sink->reject_schema = false;
  EXPECT_EQ(channel->takeSnapshot(), SnapshotResult::ok);
  EXPECT_EQ(sink->registrations, 1u);
  sink.drain();
  EXPECT_EQ(sink->snapshots.size(), 1u);
}

TEST(ChannelControl, StaleIdCannotResurrectDetachedValueAndTypesRemainChecked)
{
  auto channel = LogChannel::create("control");
  auto sink = controlSink();
  auto value = std::make_unique<uint64_t>(42);
  auto id = channel->registerValue("value", value.get());
  channel->addDataSink(sink);
  ASSERT_EQ(channel->takeSnapshot(), SnapshotResult::ok);
  channel->unregister(id);
  // Keep storage alive until after this baseline regression assertion.
  channel->setEnabled(id, true);
  EXPECT_FALSE(channel->isEnabled(id));
  ASSERT_EQ(channel->takeSnapshot(), SnapshotResult::ok);
  sink.drain();
  EXPECT_FALSE(GetBit(sink->snapshots.back().active_mask, 0));
  EXPECT_TRUE(sink->snapshots.back().payload.empty());
  value.reset();
  uint32_t changed = 42;
  EXPECT_THROW(channel->registerValue("value", &changed), std::runtime_error);
  uint64_t replacement = 42;
  auto next = channel->registerValue("value", &replacement);
  EXPECT_NE(next, id);
  EXPECT_TRUE(channel->isEnabled(next));
  // The old handle is stale: it cannot touch the replacement in the same slot.
  EXPECT_THROW(channel->setEnabled(id, false), std::invalid_argument);
  EXPECT_THROW(channel->unregister(id), std::invalid_argument);
  EXPECT_FALSE(channel->isEnabled(id));
  EXPECT_TRUE(channel->isEnabled(next));
  EXPECT_THROW(channel->setEnabled(RegistrationID{}, true), std::invalid_argument);
  EXPECT_THROW(channel->unregister(RegistrationID{}), std::invalid_argument);
  EXPECT_FALSE(channel->trySetEnabled(id, true));  // stale: no throw, no effect
  EXPECT_TRUE(channel->isEnabled(next));
  {
    DataTamerTest::AllocCounter::Scope scope;
    EXPECT_TRUE(channel->trySetEnabled(next, false));
    EXPECT_FALSE(channel->trySetEnabled(id, true));
    EXPECT_EQ(scope.allocations(), 0u);
  }
  EXPECT_FALSE(channel->isEnabled(next));
  channel->setEnabled(next, true);
  ASSERT_EQ(channel->takeSnapshot(), SnapshotResult::ok);
  sink.drain();
  checkPayloads(*sink, 1);
  channel->setEnabled(next, false);
  EXPECT_FALSE(channel->isEnabled(next));
  channel->unregister(next);
}

TEST(ChannelControl, UnregisterWaitsForPausedReaderBeforeValueDestruction)
{
  auto channel = LogChannel::create("control");
  auto sink = controlSink();
  auto value = std::make_unique<CustomValue>();
  auto serializer = std::make_shared<PausedSerializer>();
  auto id = channel->registerCustomValue("value", value.get(), serializer);
  channel->addDataSink(sink);
  ASSERT_EQ(channel->takeSnapshot(), SnapshotResult::ok);
  Gate gate;
  serializer->gate = &gate;
  auto snapshot = std::async(
      std::launch::async, [&] { return channel->takeSnapshot() == SnapshotResult::ok; });
  EXPECT_TRUE(gate.waitEntered());
  std::atomic<bool> returned{ false };
  auto removal = std::async(std::launch::async, [&] {
    channel->unregister(id);
    returned = true;
  });
  // Observing cleared liveness establishes that removal reached its publication.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while(channel->isEnabled(id) && std::chrono::steady_clock::now() < deadline)
  {
    std::this_thread::yield();
  }
  EXPECT_FALSE(channel->isEnabled(id));
  EXPECT_FALSE(returned.load());
  gate.release();
  EXPECT_TRUE(snapshot.get());
  removal.get();
  value.reset();
  serializer->gate = nullptr;
  channel->setEnabled(id, true);
  EXPECT_EQ(channel->takeSnapshot(), SnapshotResult::ok);
  sink.drain();
  EXPECT_FALSE(GetBit(sink->snapshots.back().active_mask, 0));
  EXPECT_TRUE(sink->snapshots.back().payload.empty());
}

TEST(ChannelControl, BlockedAddChannelDoesNotBlockExistingSnapshots)
{
  auto channel = LogChannel::create("control");
  auto existing = controlSink();
  uint64_t value = 42;
  channel->registerValue("value", &value);
  channel->addDataSink(existing);
  ASSERT_EQ(channel->takeSnapshot(), SnapshotResult::ok);
  Gate gate;
  auto added = controlSink();
  added->add_gate = &gate;
  auto add = std::async(std::launch::async, [&] { channel->addDataSink(added); });
  EXPECT_TRUE(gate.waitEntered());
  auto snapshot = std::async(
      std::launch::async, [&] { return channel->takeSnapshot() == SnapshotResult::ok; });
  EXPECT_EQ(snapshot.wait_for(std::chrono::seconds(5)), std::future_status::ready);
  gate.release();
  add.get();
  EXPECT_TRUE(snapshot.get());
  existing.drain();
  EXPECT_EQ(existing->snapshots.size(), 2u);
  EXPECT_EQ(channel->takeSnapshot(), SnapshotResult::ok);
  added.drain();
  EXPECT_EQ(added->registrations, 1u);
  EXPECT_FALSE(added->snapshots.empty());
}

// The paused serializer parks the reader inside its epoch, after loading the sink
// links and before pushing: removal must wait, and the push must still reach the
// unpublished link. Queued and retained references then outlive channel and sink.
TEST(ChannelControl, RemovalWaitsForPausedReaderAndReferencesSurvive)
{
  auto channel = LogChannel::create("control");
  auto sink = controlSink();
  CustomValue value;
  auto serializer = std::make_shared<PausedSerializer>();
  channel->registerCustomValue("value", &value, serializer);
  channel->addDataSink(sink);
  ASSERT_EQ(channel->takeSnapshot(), SnapshotResult::ok);
  Gate gate;
  serializer->gate = &gate;
  auto snapshot = std::async(
      std::launch::async, [&] { return channel->takeSnapshot() == SnapshotResult::ok; });
  EXPECT_TRUE(gate.waitEntered());
  auto removal = std::async(std::launch::async, [&] { channel->removeDataSink(sink); });
  EXPECT_EQ(removal.wait_for(std::chrono::milliseconds(50)), std::future_status::timeout);
  gate.release();
  EXPECT_TRUE(snapshot.get());
  removal.get();
  EXPECT_EQ(channel->getNumberOfSinks(), 0u);
  channel.reset();
  SnapshotRef retained;
  sink->on_store = [&](const SnapshotRef& ref) { retained = ref.clone(); };
  sink.drain();
  EXPECT_EQ(sink->snapshots.size(), 2u);
  checkPayloads(*sink, 1);
  sink.worker.reset();
  ASSERT_TRUE(retained);
  EXPECT_EQ(retained->payload.size(), 8u);
}

TEST(ChannelControl, FailedStartLoggingLeavesTheChannelOpenAndRetryAnnouncesOnce)
{
  auto channel = LogChannel::create("control");
  auto good = controlSink();
  auto failing = controlSink();
  uint64_t value = 42;
  channel->registerValue("value", &value);
  channel->addDataSink(failing);
  channel->addDataSink(good);  // Visited first: a retry must not register it twice.
  failing->reject_schema = true;
  EXPECT_THROW(channel->startLogging(), std::runtime_error);
  EXPECT_EQ(channel->takeSnapshot(), SnapshotResult::start_failed);
  EXPECT_FALSE(channel->isLoggingStarted());
  EXPECT_NO_THROW(channel->setPoolCapacity(4));  // nothing was frozen
  failing->reject_schema = false;
  EXPECT_EQ(channel->takeSnapshot(), SnapshotResult::ok);
  EXPECT_EQ(good->registrations, 1u);
  EXPECT_EQ(failing->registrations, 1u);
  auto rejected = controlSink();
  rejected->reject_schema = true;
  EXPECT_THROW(channel->addDataSink(rejected), std::runtime_error);
  EXPECT_EQ(channel->getNumberOfSinks(), 2u);
  EXPECT_EQ(channel->takeSnapshot(), SnapshotResult::ok);
  good.drain();
  failing.drain();
  EXPECT_EQ(good->snapshots.size(), 2u);
  EXPECT_EQ(failing->snapshots.size(), 2u);
}

TEST(ChannelControl, SchemaChangeAfterFailedStartLoggingIsAnnouncedAgain)
{
  auto channel = LogChannel::create("control");
  auto good = controlSink();
  auto failing = controlSink();
  uint64_t value = 42;
  channel->registerValue("value", &value);
  channel->addDataSink(failing);
  channel->addDataSink(good);  // Visited first: announced before the failure.
  failing->reject_schema = true;
  EXPECT_THROW(channel->startLogging(), std::runtime_error);
  EXPECT_EQ(good->registrations, 1u);
  channel->registerValue("late", &value);  // open: allowed, and it changes the schema
  failing->reject_schema = false;
  channel->startLogging();
  EXPECT_EQ(good->registrations, 2u);  // heard the final schema
  EXPECT_EQ(failing->registrations, 1u);
  EXPECT_EQ(good->schema.hash, channel->getSchema().hash);
  EXPECT_EQ(failing->schema.hash, channel->getSchema().hash);
  EXPECT_EQ(channel->takeSnapshot(), SnapshotResult::ok);
  good.drain();
  checkPayloads(*good, 2);
}

// onSchema runs with the control mutex released, both from startLogging() and from a
// late addDataSink(): a sink may query the channel from inside the callback.
TEST(ChannelControl, SinksMayQueryTheChannelFromOnSchema)
{
  auto channel = LogChannel::create("control");
  uint64_t value = 42;
  channel->registerValue("value", &value);
  size_t queries = 0;
  const auto query = [&](const Schema& announced) {
    EXPECT_EQ(channel->getSchema().hash, announced.hash);  // would deadlock if locked
    EXPECT_GE(channel->getNumberOfSinks(), 0u);
    ++queries;
  };
  auto first = controlSink();
  first->on_schema = query;
  channel->addDataSink(first);
  channel->startLogging();
  EXPECT_EQ(queries, 1u);
  auto late = controlSink();
  late->on_schema = query;
  channel->addDataSink(late);  // announced immediately, without the lock
  EXPECT_EQ(queries, 2u);
  EXPECT_EQ(channel->getNumberOfSinks(), 2u);
  EXPECT_EQ(channel->takeSnapshot(), SnapshotResult::ok);
  first.drain();
  late.drain();
  EXPECT_EQ(first->snapshots.size(), 1u);
  EXPECT_EQ(late->snapshots.size(), 1u);
}

// While a late attachment is inside onSchema, other control operations proceed
// and a concurrent duplicate attachment of the same sink is still a no-op.
TEST(ChannelControl, LateAttachmentAnnouncesWithoutTheControlMutex)
{
  auto channel = LogChannel::create("control");
  uint64_t value = 42;
  channel->registerValue("value", &value);
  channel->startLogging();
  auto sink = controlSink();
  Gate gate;
  sink->add_gate = &gate;
  auto add = std::async(std::launch::async, [&] { channel->addDataSink(sink); });
  ASSERT_TRUE(gate.waitEntered());             // inside onSchema
  EXPECT_EQ(channel->getNumberOfSinks(), 0u);  // not published yet, mutex free
  auto other = controlSink();
  channel->addDataSink(other);  // proceeds while the first callback is parked
  gate.release();
  add.get();
  EXPECT_EQ(channel->getNumberOfSinks(), 2u);
  channel->addDataSink(sink);  // duplicate: no second announcement
  EXPECT_EQ(sink->registrations, 1u);
  EXPECT_EQ(channel->getNumberOfSinks(), 2u);
}

TEST(ChannelControl, RejectedCustomRegistrationDoesNotMutateFrozenSchema)
{
  auto channel = LogChannel::create("control");
  auto sink = controlSink();
  RegisteredCustom value;
  auto id = channel->registerValue("value", &value);
  channel->addDataSink(sink);
  ASSERT_EQ(channel->takeSnapshot(), SnapshotResult::ok);
  const auto before = channel->getSchema();
  RejectedCustom rejected;
  EXPECT_THROW(channel->registerValue("late", &rejected), std::runtime_error);
  channel->unregister(id);
  EXPECT_THROW(channel->registerValue("value", &rejected), std::runtime_error);
  const auto after = channel->getSchema();
  EXPECT_EQ(ToStr(after), ToStr(before));
  EXPECT_EQ(after.hash, before.hash);
  EXPECT_EQ(after.fields.size(), before.fields.size());
  EXPECT_EQ(after.custom_types.size(), before.custom_types.size());
  EXPECT_EQ(after.custom_types.count("RejectedCustom"), 0u);
  EXPECT_EQ(after.custom_schemas.size(), before.custom_schemas.size());
  EXPECT_NO_THROW(channel->registerValue("value", &value));
}

TEST(ChannelControl, ConcurrentChurnTogglesAndSinkChangesPreservePayloads)
{
  auto channel = LogChannel::create("control");
  auto stable = controlSink();
  auto changing = controlSink();
  auto logged = channel->createLoggedValue<uint64_t>("logged", 42);
  RegisteredCustom value;
  auto custom_id = channel->registerValue("custom", &value);
  RegisteredCustom second_value;
  auto second_id = channel->registerValue("second_custom", &second_value);
  uint64_t toggled = 42;  // checkPayloads expects every field to read 42
  const auto toggled_id = channel->registerValue("toggled", &toggled);
  channel->addDataSink(stable);
  ASSERT_EQ(channel->takeSnapshot(), SnapshotResult::ok);
  // Reuse the same registered type from two independent controller threads.
  std::atomic<bool> done{ false };
  std::thread toggler([&] {
    while(!done)
    {
      channel->setEnabled(toggled_id, false);
      channel->setEnabled(toggled_id, true);
    }
  });
  std::thread second_control([&] {
    for(int i = 0; i < 500; ++i)
    {
      channel->unregister(second_id);
      second_id = channel->registerValue("second_custom", &second_value);
    }
  });
  std::thread control([&] {
    for(int i = 0; i < 500; ++i)
    {
      logged.reset();
      logged = channel->createLoggedValue<uint64_t>("logged", 42);
      channel->unregister(custom_id);
      custom_id = channel->registerValue("custom", &value);
      channel->addDataSink(changing);
      channel->removeDataSink(changing);
    }
    done = true;
  });
  do
  {
    ASSERT_EQ(channel->takeSnapshot(), SnapshotResult::ok);
    stable.drain();
    changing.drain();
  } while(!done);
  control.join();
  second_control.join();
  toggler.join();
  stable.drain();
  changing.drain();
  checkPayloads(*stable, 4);
  checkPayloads(*changing, 4);
  EXPECT_FALSE(stable->snapshots.empty());
}

TEST(ChannelControl, SerializerExceptionsLeaveEpochAndPoolReusable)
{
  for(bool size_pass : { false, true })
  {
    auto channel = LogChannel::create("control");
    auto sink = controlSink();
    CustomValue value;
    auto serializer = std::make_shared<PausedSerializer>();
    auto id = channel->registerCustomValue("value", &value, serializer);
    channel->addDataSink(sink);
    channel->setPoolCapacity(1);  // a slot leaked by the throw would fail the next call
    ASSERT_EQ(channel->takeSnapshot(), SnapshotResult::ok);
    sink.drain();
    serializer->throw_size = size_pass;
    serializer->throw_serialize = !size_pass;
    EXPECT_EQ(channel->takeSnapshot(), SnapshotResult::serialize_failed);
    serializer->throw_size = serializer->throw_serialize = false;
    EXPECT_EQ(channel->takeSnapshot(), SnapshotResult::ok);
    sink.drain();
    channel->unregister(id);
    EXPECT_EQ(channel->takeSnapshot(), SnapshotResult::ok);
    sink.drain();
    EXPECT_EQ(channel->poolExhausted(), 0u);
    EXPECT_EQ(sink->snapshots.size(), 3u);
    checkPayloads(*sink, 1);
  }
}

TEST(ChannelControl, ExhaustedPoolDoesNotCallSerializer)
{
  auto channel = LogChannel::create("control");
  auto sink = controlSink();
  CustomValue value;
  auto serializer = std::make_shared<PausedSerializer>();
  channel->registerCustomValue("value", &value, serializer);
  channel->addDataSink(sink);
  constexpr size_t kSlots = 8;
  channel->setPoolCapacity(kSlots);
  for(size_t i = 0; i < kSlots; ++i)
  {
    ASSERT_EQ(channel->takeSnapshot(), SnapshotResult::ok);
  }
  const auto calls = serializer->size_calls;
  EXPECT_NE(channel->takeSnapshot(), SnapshotResult::ok);
  EXPECT_EQ(serializer->size_calls, calls);
}

TEST(ChannelControl, FailedRegistrationLeavesTheChannelUnchanged)
{
  auto channel = LogChannel::create("control");
  CustomValue value;
  auto serializer = std::make_shared<PausedSerializer>();
  serializer->throw_schema = true;
  EXPECT_THROW(channel->registerCustomValue("value", &value, serializer),
               std::runtime_error);
  EXPECT_TRUE(channel->getSchema().fields.empty());
  serializer->throw_schema = false;
  EXPECT_NO_THROW(channel->registerCustomValue("value", &value, serializer));
  EXPECT_EQ(channel->getSchema().fields.size(), 1u);
  EXPECT_THROW(channel->registerCustomValue("other", &value, CustomSerializer::Ptr{}),
               std::invalid_argument);
}

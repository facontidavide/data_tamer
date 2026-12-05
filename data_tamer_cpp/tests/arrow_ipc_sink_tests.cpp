// ArrowIPCSink: the files are read back with nanoarrow's IPC reader.
#include "data_tamer_v2/channel.hpp"
#include "data_tamer_v2/custom_types.hpp"
#include "data_tamer_v2/sinks/arrow_ipc_sink.hpp"
#include "mcap_test_utils.hpp"
#include "test_sinks.hpp"

#include <gtest/gtest.h>

#include <nanoarrow/nanoarrow.h>
#include <nanoarrow/nanoarrow.hpp>
#include <nanoarrow/nanoarrow_ipc.h>
#include <nanoarrow/nanoarrow_ipc.hpp>

#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using namespace DataTamer2;
using DataTamerTest::manual;
using DataTamerTest::ScratchDir;
using std::chrono::nanoseconds;

namespace
{
struct Wheel
{
  double speed = 0;
  std::vector<int16_t> ticks;
  std::string label;
};

template <typename AddField>
std::string_view TypeDefinition(Wheel& wheel, AddField& add)
{
  add("speed", &wheel.speed);
  add("ticks", &wheel.ticks);
  add("label", &wheel.label);
  return "Wheel";
}

/// The schema and the record batches of a file.
struct ReadBack
{
  nanoarrow::UniqueSchema schema;
  std::vector<nanoarrow::UniqueArray> batches;
  std::vector<nanoarrow::UniqueArrayView> views;

  size_t rows() const
  {
    size_t total = 0;
    for(const auto& batch : batches)
    {
      total += static_cast<size_t>(batch->length);
    }
    return total;
  }
  /// Column `column` of batch `batch`.
  const ArrowArrayView* column(size_t batch, size_t column) const
  {
    return views.at(batch)->children[column];
  }
  std::string metadata(const char* key) const
  {
    ArrowStringView value{ nullptr, 0 };
    EXPECT_EQ(ArrowMetadataGetValue(schema->metadata, ArrowCharView(key), &value),
              NANOARROW_OK);
    return value.data == nullptr ? std::string() :
                                   std::string(value.data, size_t(value.size_bytes));
  }
};

std::string fileBytes(const std::string& path)
{
  std::ifstream in(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), {});
}

/// Reads `path`, written in `format`. A file must start and end with the magic.
ReadBack readArrow(const std::string& path, ArrowIPCSink::Format format)
{
  ReadBack out;
  std::string bytes = fileBytes(path);
  if(format == ArrowIPCSink::Format::File)
  {
    const std::string magic("ARROW1\0\0", 8);
    EXPECT_GE(bytes.size(), 16u) << path;
    EXPECT_EQ(bytes.substr(0, 8), magic) << path;
    EXPECT_EQ(bytes.substr(bytes.size() - 6), magic.substr(0, 6))
        << path << ": no footer";
    bytes.erase(0, 8);  // the stream follows the magic; the reader stops at its end
  }
  nanoarrow::UniqueBuffer buffer;
  EXPECT_EQ(ArrowBufferAppend(buffer.get(), bytes.data(), int64_t(bytes.size())),
            NANOARROW_OK);
  nanoarrow::ipc::UniqueInputStream input;
  EXPECT_EQ(ArrowIpcInputStreamInitBuffer(input.get(), buffer.get()), NANOARROW_OK);
  nanoarrow::UniqueArrayStream stream;
  EXPECT_EQ(ArrowIpcArrayStreamReaderInit(stream.get(), input.get(), nullptr),
            NANOARROW_OK);
  EXPECT_EQ(stream->get_schema(stream.get(), out.schema.get()), NANOARROW_OK)
      << stream->get_last_error(stream.get());
  while(true)
  {
    nanoarrow::UniqueArray batch;
    const int code = stream->get_next(stream.get(), batch.get());
    EXPECT_EQ(code, NANOARROW_OK) << stream->get_last_error(stream.get());
    if(code != NANOARROW_OK || batch->release == nullptr)
    {
      break;
    }
    ArrowError error{};
    nanoarrow::UniqueArrayView view;
    EXPECT_EQ(ArrowArrayViewInitFromSchema(view.get(), out.schema.get(), &error),
              NANOARROW_OK)
        << error.message;
    EXPECT_EQ(ArrowArrayViewSetArray(view.get(), batch.get(), &error), NANOARROW_OK)
        << error.message;
    EXPECT_EQ(ArrowArrayViewValidate(view.get(), NANOARROW_VALIDATION_LEVEL_FULL, &error),
              NANOARROW_OK)
        << error.message;
    out.batches.push_back(std::move(batch));
    out.views.push_back(std::move(view));
  }
  return out;
}

std::string formatOf(const ArrowSchema* schema)
{
  return schema->format;
}

std::string text(const ArrowArrayView* view, int64_t i)
{
  const ArrowStringView s = ArrowArrayViewGetStringUnsafe(view, i);
  return std::string(s.data, size_t(s.size_bytes));
}

}  // namespace

TEST(ArrowIPCSink, WritesEveryTypeAsArrowColumns)
{
  ScratchDir dir("arrow_types");
  auto sink = manual<ArrowIPCSink>(dir.path().string());
  auto channel = LogChannel::create("robot state");
  channel->addDataSink(sink);

  bool flag = true;
  char letter = 'A';
  int8_t i8 = -8;
  uint16_t u16 = 16;
  int32_t i32 = -32;
  uint64_t u64 = 0xFFFFFFFFFFFFFFFFull;
  float f32 = -0.0f;
  double f64 = 0;
  std::vector<double> samples;
  std::array<int32_t, 3> ids = { 1, 2, 3 };
  Wheel wheel;
  std::vector<Wheel> wheels(2);
  std::string name = "first";

  channel->registerValue("flag", &flag);
  channel->registerValue("letter", &letter);
  channel->registerValue("i8", &i8);
  channel->registerValue("u16", &u16);
  channel->registerValue("i32", &i32);
  channel->registerValue("u64", &u64);
  channel->registerValue("f32", &f32);
  const auto f64_id = channel->registerValue("arm/f64", &f64);
  channel->registerValue("samples", &samples);
  channel->registerValue("ids", &ids);
  channel->registerValue("wheel", &wheel);
  channel->registerValue("wheels", &wheels);
  channel->registerValue("name", &name);

  wheel = { 1.5, { 7, -7 }, "left" };
  wheels[1].ticks = { 9 };
  samples = { 0.5, std::nan("") };
  ASSERT_EQ(channel->takeSnapshot(nanoseconds(100)), SnapshotResult::ok);

  channel->setEnabled(f64_id, false);
  flag = false;
  samples.clear();
  name = "bad \xC3\x28 \xF0\x9F\x98";  // invalid sequences
  ASSERT_EQ(channel->takeSnapshot(nanoseconds(-200)), SnapshotResult::ok);
  sink.drain();
  sink.worker->stop();
  EXPECT_EQ(sink.worker->errors(), 0u) << sink.worker->lastError();

  const auto files = sink->files();
  ASSERT_EQ(files.size(), 1u);
  EXPECT_EQ(files[0], dir.file("robot_state.arrow"));
  const auto r = readArrow(files[0], ArrowIPCSink::Format::File);
  ASSERT_EQ(r.batches.size(), 1u);
  ASSERT_EQ(r.rows(), 2u);

  // Schema
  const ArrowSchema* s = r.schema.get();
  ASSERT_EQ(s->n_children, 14);
  const std::vector<std::pair<std::string, std::string>> expected = {
    { "timestamp", "tsn:" }, { "flag", "b" },     { "letter", "C" }, { "i8", "c" },
    { "u16", "S" },          { "i32", "i" },      { "u64", "L" },    { "f32", "f" },
    { "arm/f64", "g" },      { "samples", "+l" }, { "ids", "+w:3" }, { "wheel", "+s" },
    { "wheels", "+l" },      { "name", "u" },
  };
  for(size_t i = 0; i < expected.size(); i++)
  {
    EXPECT_EQ(s->children[i]->name, expected[i].first);
    EXPECT_EQ(formatOf(s->children[i]), expected[i].second) << expected[i].first;
    EXPECT_EQ((s->children[i]->flags & ARROW_FLAG_NULLABLE) != 0, i != 0)
        << expected[i].first;
  }
  EXPECT_EQ(formatOf(s->children[11]->children[1]), "+l");  // wheel.ticks
  EXPECT_EQ(formatOf(s->children[12]->children[0]), "+s");  // wheels[] element
  EXPECT_EQ(r.metadata("data_tamer.channel_name"), "robot state");
  EXPECT_EQ(r.metadata("data_tamer.schema_hash"),
            std::to_string(channel->getSchema().hash));
  EXPECT_EQ(r.metadata("data_tamer.schema"), ToStr(channel->getSchema()));

  // Values
  EXPECT_EQ(ArrowArrayViewGetIntUnsafe(r.column(0, 0), 0), 100);
  EXPECT_EQ(ArrowArrayViewGetIntUnsafe(r.column(0, 0), 1), -200);
  EXPECT_EQ(ArrowArrayViewGetIntUnsafe(r.column(0, 1), 0), 1);
  EXPECT_EQ(ArrowArrayViewGetIntUnsafe(r.column(0, 1), 1), 0);
  EXPECT_EQ(ArrowArrayViewGetUIntUnsafe(r.column(0, 2), 0), uint64_t('A'));
  EXPECT_EQ(ArrowArrayViewGetIntUnsafe(r.column(0, 3), 0), -8);
  EXPECT_EQ(ArrowArrayViewGetUIntUnsafe(r.column(0, 4), 0), 16u);
  EXPECT_EQ(ArrowArrayViewGetIntUnsafe(r.column(0, 5), 0), -32);
  EXPECT_EQ(ArrowArrayViewGetUIntUnsafe(r.column(0, 6), 0), 0xFFFFFFFFFFFFFFFFull);
  EXPECT_TRUE(std::signbit(ArrowArrayViewGetDoubleUnsafe(r.column(0, 7), 0)));

  // Disabled field: null in the second row only.
  EXPECT_FALSE(ArrowArrayViewIsNull(r.column(0, 8), 0));
  EXPECT_TRUE(ArrowArrayViewIsNull(r.column(0, 8), 1));

  // samples: list<double>, [0.5, NaN] then []
  const ArrowArrayView* samples_view = r.column(0, 9);
  EXPECT_EQ(ArrowArrayViewListChildOffset(samples_view, 0), 0);
  EXPECT_EQ(ArrowArrayViewListChildOffset(samples_view, 1), 2);
  EXPECT_EQ(ArrowArrayViewListChildOffset(samples_view, 2), 2);
  EXPECT_EQ(ArrowArrayViewGetDoubleUnsafe(samples_view->children[0], 0), 0.5);
  EXPECT_TRUE(std::isnan(ArrowArrayViewGetDoubleUnsafe(samples_view->children[0], 1)));

  // ids: fixed_size_list<int32, 3>
  const ArrowArrayView* ids_view = r.column(0, 10)->children[0];
  ASSERT_EQ(ids_view->length, 6);
  EXPECT_EQ(ArrowArrayViewGetIntUnsafe(ids_view, 2), 3);
  EXPECT_EQ(ArrowArrayViewGetIntUnsafe(ids_view, 3), 1);

  // wheel: struct<speed, ticks: list<int16>, label>
  const ArrowArrayView* wheel_view = r.column(0, 11);
  EXPECT_EQ(ArrowArrayViewGetDoubleUnsafe(wheel_view->children[0], 0), 1.5);
  EXPECT_EQ(ArrowArrayViewGetIntUnsafe(wheel_view->children[1]->children[0], 1), -7);
  EXPECT_EQ(text(wheel_view->children[2], 0), "left");

  // wheels: list<struct>; the second wheel of each row has ticks [9]
  const ArrowArrayView* wheels_view = r.column(0, 12);
  EXPECT_EQ(ArrowArrayViewListChildOffset(wheels_view, 2), 4);
  const ArrowArrayView* wheel_elements = wheels_view->children[0];
  EXPECT_EQ(ArrowArrayViewListChildOffset(wheel_elements->children[1], 2), 1);
  EXPECT_EQ(ArrowArrayViewGetIntUnsafe(wheel_elements->children[1]->children[0], 0), 9);

  // name: utf8, invalid sequences replaced by U+FFFD
  EXPECT_EQ(text(r.column(0, 13), 0), "first");
  EXPECT_EQ(text(r.column(0, 13), 1), "bad \xEF\xBF\xBD( \xEF\xBF\xBD");
}

TEST(ArrowIPCSink, WritesOneBatchPerMaxRowsAndAtStop)
{
  ScratchDir dir("arrow_batches");
  auto sink = manual<ArrowIPCSink>(dir.path().string(), ArrowIPCSink::Format::Stream);
  sink->setMaxRowsPerBatch(2);
  int32_t value = 0;
  auto channel = DataTamerTest::channelWith(sink, &value, "counter");

  for(value = 0; value < 5; value++)
  {
    ASSERT_EQ(channel->takeSnapshot(nanoseconds(value)), SnapshotResult::ok);
  }
  sink.drain();
  // Two full batches are in the file already, the fifth row is buffered.
  ASSERT_EQ(sink->files().size(), 1u);
  EXPECT_EQ(sink->files()[0], dir.file("counter.arrows"));
  sink.worker->stop();
  EXPECT_EQ(sink.worker->errors(), 0u) << sink.worker->lastError();

  const auto r = readArrow(sink->files()[0], ArrowIPCSink::Format::Stream);
  ASSERT_EQ(r.batches.size(), 3u);
  EXPECT_EQ(r.batches[2]->length, 1);
  EXPECT_EQ(ArrowArrayViewGetIntUnsafe(r.column(2, 1), 0), 4);
}

TEST(ArrowIPCSink, FlushWritesWhatIsBuffered)
{
  ScratchDir dir("arrow_flush");
  auto sink = manual<ArrowIPCSink>(dir.path().string(), ArrowIPCSink::Format::Stream);
  double value = 1;
  auto channel = DataTamerTest::channelWith(sink, &value, "flushed");
  ASSERT_EQ(channel->takeSnapshot(nanoseconds(1)), SnapshotResult::ok);
  sink.drain();
  EXPECT_TRUE(sink->files().empty());  // nothing written yet
  sink->flush();
  ASSERT_EQ(sink->files().size(), 1u);
  // The stream is readable before the sink stops: one batch, then no end marker.
  const std::string bytes = fileBytes(sink->files()[0]);
  EXPECT_GT(bytes.size(), 0u);
}

TEST(ArrowIPCSink, RestartOpensNumberedFiles)
{
  ScratchDir dir("arrow_restart");
  auto sink = manual<ArrowIPCSink>(dir.path().string());
  double value = 1;
  auto channel = DataTamerTest::channelWith(sink, &value, "chan");
  ASSERT_EQ(channel->takeSnapshot(nanoseconds(1)), SnapshotResult::ok);
  sink.worker->stop();
  sink.worker->start();
  ASSERT_EQ(channel->takeSnapshot(nanoseconds(2)), SnapshotResult::ok);
  sink.worker->stop();

  const auto files = sink->files();
  ASSERT_EQ(files.size(), 2u);
  EXPECT_EQ(files[0], dir.file("chan.arrow"));
  EXPECT_EQ(files[1], dir.file("chan_1.arrow"));
  EXPECT_EQ(readArrow(files[0], ArrowIPCSink::Format::File).rows(), 1u);
  EXPECT_EQ(readArrow(files[1], ArrowIPCSink::Format::File).rows(), 1u);
}

TEST(ArrowIPCSink, TimestampColumnAvoidsAFieldName)
{
  ScratchDir dir("arrow_ts_name");
  auto sink = manual<ArrowIPCSink>(dir.path().string());
  double value = 1;
  auto channel = LogChannel::create("chan");
  channel->registerValue("timestamp", &value);
  channel->addDataSink(sink);
  ASSERT_EQ(channel->takeSnapshot(nanoseconds(1)), SnapshotResult::ok);
  sink.worker->stop();
  const auto r = readArrow(sink->files().at(0), ArrowIPCSink::Format::File);
  EXPECT_STREQ(r.schema->children[0]->name, "_timestamp");
  EXPECT_STREQ(r.schema->children[1]->name, "timestamp");
}

namespace
{
struct Opaque
{
  int32_t x;
};

class OpaqueSerializer : public CustomSerializer
{
public:
  const std::string& typeName() const override
  {
    static const std::string name = "Opaque";
    return name;
  }
  std::optional<CustomSchema> typeSchema() const override
  {
    return CustomSchema{ "ros1", "int32 x" };
  }
  size_t serializedSize(const void*) const override { return sizeof(int32_t); }
  bool isFixedSize() const override { return true; }
  void serialize(const void* src, SerializeMe::SpanBytes& buffer) const override
  {
    SerializeMe::SerializeIntoBuffer(buffer, static_cast<const Opaque*>(src)->x);
  }
};
}  // namespace

TEST(ArrowIPCSink, ChannelWithAnOpaqueTypeIsReportedOnceAndNotRecorded)
{
  ScratchDir dir("arrow_opaque");
  auto sink = manual<ArrowIPCSink>(dir.path().string());
  auto channel = LogChannel::create("opaque");
  Opaque value{ 1 };
  channel->registerCustomValue("value", &value, std::make_shared<OpaqueSerializer>());
  channel->addDataSink(sink);
  for(int i = 0; i < 3; i++)
  {
    ASSERT_EQ(channel->takeSnapshot(nanoseconds(i)), SnapshotResult::ok);
  }
  sink.worker->stop();
  EXPECT_EQ(sink.worker->errors(), 1u);
  EXPECT_NE(sink.worker->lastError().find("own encoding"), std::string::npos)
      << sink.worker->lastError();
  EXPECT_TRUE(sink->files().empty());
}

TEST(ArrowIPCSink, TwoChannelsWithTheSameNameGetTwoFiles)
{
  ScratchDir dir("arrow_same_name");
  auto sink = manual<ArrowIPCSink>(dir.path().string());
  double a = 1;
  int32_t b = 2;
  auto first = DataTamerTest::channelWith(sink, &a, "same/name");
  auto second = DataTamerTest::channelWith(sink, &b, "same/name");
  ASSERT_EQ(first->takeSnapshot(nanoseconds(1)), SnapshotResult::ok);
  ASSERT_EQ(second->takeSnapshot(nanoseconds(1)), SnapshotResult::ok);
  sink.worker->stop();
  const auto files = sink->files();
  ASSERT_EQ(files.size(), 2u);
  EXPECT_NE(files[0], files[1]);
  for(const auto& file : files)
  {
    EXPECT_EQ(readArrow(file, ArrowIPCSink::Format::File).rows(), 1u);
  }
}

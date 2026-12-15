#pragma once

// What a sink received, checked snapshot by snapshot: which cycles of the program's loop,
// in which order and with which values.
//
// The first part of a field name is its group ("loop", "plan"), and whoever writes a
// group gives all of its values the same number:
// - "loop" is written by the snapshot thread with the cycle number, which is the
//   timestamp too: another number is data of another cycle;
// - any other group is written by another thread, with the number of the write. Which
//   write a snapshot shows is not prescribed, but it is a complete one (a group with two
//   numbers is half-written) and never older than in the snapshot before.

#include "data_tamer_v2/data_sink.hpp"
#include "data_tamer_v2/data_tamer_parser.hpp"
#include "data_tamer_v2/mcap_reader.hpp"

#include "decode_utils.hpp"
#include "gate.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace DataTamerTest
{
// How long a snapshot that should arrive may take before the test calls it lost.
constexpr auto kPatience = std::chrono::seconds(3);

/// One snapshot, decoded.
struct Record
{
  int64_t cycle = 0;                     // the timestamp
  std::map<std::string, double> values;  // by field name
};

/// Everything wrong with the records of the cycles first to last, or "" if each is
/// there once, in order, with the right values.
inline std::string problemsOf(const std::vector<Record>& records, int64_t first,
                              int64_t last)
{
  int64_t lost = 0, repeated = 0, disordered = 0, other_cycle = 0, torn = 0, older = 0;
  std::map<int64_t, int> times;
  std::map<std::string, double> previous;
  int64_t previous_cycle = first - 1;
  for(const auto& record : records)
  {
    times[record.cycle]++;
    disordered += record.cycle < previous_cycle;
    previous_cycle = record.cycle;

    std::map<std::string, double> groups;
    bool is_torn = false;
    for(const auto& [name, value] : record.values)
    {
      const auto group = name.substr(0, name.find('/'));
      const auto [entry, inserted] = groups.emplace(group, value);
      is_torn |= entry->second != value;
    }
    torn += is_torn;
    other_cycle += groups.count("loop") == 0 || groups["loop"] != double(record.cycle);
    for(const auto& [group, value] : groups)
    {
      const auto before = previous.find(group);
      older += before != previous.end() && value < before->second && group != "loop";
    }
    previous = groups;
  }
  for(int64_t cycle = first; cycle <= last; cycle++)
  {
    lost += times.count(cycle) == 0;
  }
  for(const auto& [cycle, count] : times)
  {
    repeated += count > 1 || cycle < first || cycle > last;
  }

  std::string problems;
  const auto report = [&](int64_t count, const char* what) {
    if(count > 0)
    {
      problems += std::to_string(count) + " " + what + "; ";
    }
  };
  report(lost, "lost");
  report(repeated, "repeated or unexpected");
  report(disordered, "out of order");
  report(other_cycle, "with the loop's values of another cycle");
  report(torn, "half-written");
  report(older, "older than the one before");
  if(!problems.empty())
  {
    problems += "of " + std::to_string(last - first + 1) + " snapshots";
  }
  return problems;
}

/// Keeps a copy of every snapshot. Like a blocked disk, it can stall in its first
/// onSnapshot() until `stall` is released; like a slow one, take `delay` for each.
class CollectingSink : public DataTamer2::DataSink
{
public:
  explicit CollectingSink(Gate* stall = nullptr, std::chrono::microseconds delay = {})
    : stall_(stall), delay_(delay)
  {}

  void onSchema(const DataTamer2::Schema& schema) override
  {
    std::lock_guard lock(mutex_);
    schema_ = DataTamerParser::BuildSchemaFromText(DataTamer2::ToStr(schema));
  }

  void onSnapshot(const DataTamer2::SnapshotRef& snapshot) override
  {
    if(stall_)
    {
      stall_->pause();
    }
    if(delay_.count() > 0)
    {
      std::this_thread::sleep_for(delay_);
    }
    std::lock_guard lock(mutex_);
    snapshots_.push_back(*snapshot);
    received_.notify_all();
  }

  /// Waits until `count` snapshots have arrived; gives up after kPatience without a new
  /// one. No snapshot is taken and nothing is stopped meanwhile.
  void waitFor(size_t count)
  {
    std::unique_lock lock(mutex_);
    while(snapshots_.size() < count)
    {
      const auto before = snapshots_.size();
      if(!received_.wait_for(lock, kPatience, [&] { return snapshots_.size() > before; }))
      {
        return;
      }
    }
  }

  std::vector<Record> records() const
  {
    std::lock_guard lock(mutex_);
    std::vector<Record> records;
    for(const auto& snapshot : snapshots_)
    {
      Record record{ snapshot.timestamp.count(), {} };
      EXPECT_TRUE(DataTamerParser::ParseSnapshot(
          schema_, viewOf(snapshot),
          [&](const std::string& name, const DataTamerParser::VarNumber& number) {
            record.values[name] =
                std::visit([](const auto& value) { return double(value); }, number);
          }));
      records.push_back(std::move(record));
    }
    return records;
  }

private:
  Gate* stall_;
  std::chrono::microseconds delay_;
  mutable std::mutex mutex_;
  std::condition_variable received_;
  DataTamerParser::Schema schema_;
  std::vector<DataTamer2::Snapshot> snapshots_;
};

/// The records of an MCAP file.
inline std::vector<Record> recordsOfFile(const std::string& path)
{
  std::vector<Record> records;
  DataTamer2::ForEachValue(path, [&](const std::string&, uint64_t timestamp,
                                     const std::string& name,
                                     const DataTamerParser::VarNumber& number) {
    if(records.empty() || records.back().cycle != int64_t(timestamp))
    {
      records.push_back({ int64_t(timestamp), {} });
    }
    records.back().values[name] =
        std::visit([](const auto& value) { return double(value); }, number);
  });
  return records;
}

}  // namespace DataTamerTest

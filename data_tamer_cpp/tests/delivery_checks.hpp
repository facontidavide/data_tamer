#pragma once

// What a sink received, checked snapshot by snapshot: which cycles of the program's loop,
// in which order and with which values. In every cycle the loop gives all of its values
// the number of the cycle, which is the timestamp too.

#include "data_tamer_v2/data_sink.hpp"
#include "data_tamer_v2/data_tamer_parser.hpp"
#include "data_tamer_v2/mcap_reader.hpp"

#include "decode_utils.hpp"
#include "gate.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace DataTamerTest
{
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
  int64_t lost = 0, repeated = 0, disordered = 0, wrong = 0;
  std::map<int64_t, int> times;
  int64_t previous_cycle = first - 1;
  for(const auto& record : records)
  {
    times[record.cycle]++;
    disordered += record.cycle < previous_cycle;
    previous_cycle = record.cycle;
    wrong +=
        record.values.empty() ||
        std::any_of(record.values.begin(), record.values.end(), [&](const auto& field) {
          return field.second != double(record.cycle);
        });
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
  report(wrong, "with values of another cycle");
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
  }

  std::vector<Record> records() const
  {
    std::lock_guard lock(mutex_);
    std::vector<Record> records;
    for(const auto& snapshot : snapshots_)
    {
      records.push_back(
          { snapshot.timestamp.count(), decode(schema_, viewOf(snapshot)) });
    }
    return records;
  }

private:
  Gate* stall_;
  std::chrono::microseconds delay_;
  mutable std::mutex mutex_;
  DataTamerParser::Schema schema_;
  std::vector<DataTamer2::Snapshot> snapshots_;
};

/// The records of an MCAP file.
inline std::vector<Record> recordsOfFile(const std::string& path)
{
  std::vector<Record> records;
  DataTamer2::ForEachSnapshot(path, [&](const std::string&,
                                        const DataTamerParser::Schema& schema,
                                        const DataTamerParser::SnapshotView& snapshot) {
    records.push_back({ int64_t(snapshot.timestamp), decode(schema, snapshot) });
  });
  return records;
}

}  // namespace DataTamerTest

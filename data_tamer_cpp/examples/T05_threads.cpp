// T05 Sensor callbacks and snapshots
// You will learn: share a scalar and a group of values with a thread that writes them,
// without ever delaying or failing a snapshot.
// Run: ./T05_threads then open T05_joint_states.mcap in PlotJuggler
#include "data_tamer_v2/channel.hpp"
#include "data_tamer_v2/custom_types.hpp"
#include "data_tamer_v2/sinks/mcap_sink.hpp"

#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <string_view>
#include <thread>

namespace robot
{
// Values that must be captured together go into one struct.
struct JointSample
{
  std::array<double, 2> positions{}, velocities{}, efforts{};
};

template <typename AddField>
std::string_view TypeDefinition(JointSample& sample, AddField& add)
{
  add("positions", &sample.positions);
  add("velocities", &sample.velocities);
  add("efforts", &sample.efforts);
  return "JointSample";
}
}  // namespace robot

int main()
{
  auto mcap = DataTamer2::MCAPSink::create("T05_joint_states.mcap");
  auto channel = DataTamer2::LogChannel::create("controller");
  channel->addDataSink(mcap);
  // A number another thread writes: a LoggedValue owns its storage, a scalar is atomic,
  // and it unregisters itself when destroyed.
  auto motor_temperature = channel->createLoggedValue<double>("motor_temperature", 25);
  // A struct another thread writes: a PublishedValue owns three copies of it. The
  // writer fills one and swaps it in, so a snapshot never waits for the writer and
  // records positions, velocities and efforts of one sample, never a mix of two.
  auto joints = channel->createPublishedValue<robot::JointSample>("joints");
  channel->startLogging();

  std::thread sensor_callback([&] {
    auto next_sample = std::chrono::steady_clock::now();
    for(int sample = 0; sample < 1500; ++sample)
    {
      const double t = sample * 0.001;
      // An independent scalar: set() is an atomic store.
      motor_temperature->set(25 + std::sin(t));
      robot::JointSample state;
      for(size_t joint = 0; joint < state.positions.size(); ++joint)
      {
        const double phase = 4 * t + 0.5 * static_cast<double>(joint);
        state.positions[joint] = std::sin(phase);
        state.velocities[joint] = 4 * std::cos(phase);
        state.efforts[joint] = 0.2 * std::sin(phase);
      }
      // One copy and one atomic exchange: no lock, also when this thread is preempted
      // in the middle of it. Only this thread writes `joints`.
      joints->set(state);
      // A raw registerValue() variable written by another thread needs scopedWrite()
      // instead, which holds the channel's write mutex: a snapshot that meets it
      // returns `blocked`.
      next_sample += std::chrono::milliseconds(1);
      std::this_thread::sleep_until(next_sample);
    }
  });

  uint64_t missed = 0;
  auto next_cycle = std::chrono::steady_clock::now();
  for(int cycle = 0; cycle < 1500; ++cycle)
  {
    // Never `blocked` here: no thread of this program holds the write mutex.
    if(!DataTamer2::accepted(channel->takeSnapshot()))
    {
      ++missed;  // The sink fell behind (pool_exhausted); do not retry.
    }
    next_cycle += std::chrono::milliseconds(1);
    std::this_thread::sleep_until(next_cycle);
  }
  sensor_callback.join();  // No callback can access locals during their destruction.
  mcap->stop();
  std::cout << "snapshot failures=" << missed << " sink errors=" << mcap->errors()
            << '\n';
  // The LoggedValue and the PublishedValue unregister here, on the normal thread.
  return mcap->errors() == 0 ? 0 : 1;
}

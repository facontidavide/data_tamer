// ArrowIPCSink (experimental, -DDATA_TAMER_ARROW=ON): one Arrow IPC file per channel.
// Run: ./arrow_ipc, then read arrow_ipc_logs/controller.arrow with any Arrow reader:
//   python3 -c "import pyarrow.feather as f; print(f.read_table('arrow_ipc_logs/controller.arrow'))"
#include "data_tamer_v2/channel.hpp"
#include "data_tamer_v2/custom_types.hpp"
#include "data_tamer_v2/sinks/arrow_ipc_sink.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace robot
{
struct JointState
{
  double position = 0;
  double velocity = 0;
};

template <typename AddField>
std::string_view TypeDefinition(JointState& joint, AddField& add)
{
  add("position", &joint.position);
  add("velocity", &joint.velocity);
  return "JointState";
}
}  // namespace robot

int main()
{
  std::vector<robot::JointState> joints(2);
  double effort = 0;
  int32_t cycle = 0;
  std::string mode = "idle";

  // Columns: timestamp, cycle, effort, mode, joints (list<struct<position, velocity>>).
  auto arrow = DataTamer2::ArrowIPCSink::create("arrow_ipc_logs");
  auto channel = DataTamer2::LogChannel::create("controller");
  channel->addDataSink(arrow);
  channel->registerValue("cycle", &cycle);
  const auto effort_id = channel->registerValue("effort", &effort);
  channel->registerValue("mode", &mode);
  channel->registerValue("joints", &joints);

  for(cycle = 0; cycle < 2000; ++cycle)
  {
    const double t = cycle * 0.001;
    joints[0] = { std::sin(t), std::cos(t) };
    joints[1] = { std::cos(t), -std::sin(t) };
    effort = 2.0 * t;
    mode = cycle < 1000 ? "idle" : "moving";
    // A disabled field is null in its rows.
    channel->setEnabled(effort_id, cycle % 100 != 0);
    channel->takeSnapshot(std::chrono::milliseconds(cycle));
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  arrow->stop();  // Write the buffered rows and the file footer.

  const auto stats = channel->stats();
  std::printf("%llu snapshots written, %llu lost (pool exhausted), %llu sink errors\n",
              static_cast<unsigned long long>(stats.accepted),
              static_cast<unsigned long long>(stats.pool_exhausted),
              static_cast<unsigned long long>(arrow->errors()));
  return stats.pool_exhausted == 0 && arrow->errors() == 0 ? 0 : 1;
}

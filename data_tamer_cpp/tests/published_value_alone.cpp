// Includes no data_tamer header but published_value.hpp: the members called below must
// be defined there, or this program does not link. It is built by a test, never run.
#include "data_tamer_v2/published_value.hpp"

#include <array>
#include <cstddef>
#include <vector>

bool useArray(DataTamer2::PublishedValue<std::array<double, 3>>& value)
{
  value.set({ 1.0, 2.0, 3.0 });
  value.publish([](std::array<double, 3>& buffer) { buffer.fill(0.0); });
  value.setEnabled(false);
  return value.isEnabled();
}

bool useVector(DataTamer2::PublishedValue<std::vector<double>>& value)
{
  value.set({ 1.0, 2.0 });
  value.publish([](std::vector<double>& buffer) { buffer.assign(2, 0.0); });
  return value.isEnabled();
}

int main()
{
  return 0;
}

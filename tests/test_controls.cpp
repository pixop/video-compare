#include "controls.h"

#include <algorithm>
#include <iostream>

static std::vector<std::string> keys(MetricShortcuts shortcuts) {
  std::vector<std::string> result;
  for (const auto& section : get_control_sections(shortcuts)) {
    for (const auto& entry : section.entries) result.push_back(entry.key);
  }
  return result;
}

int main() {
  auto standard = keys(MetricShortcuts::FrameOnly);
  const auto full = keys(MetricShortcuts::FrameAndSequence);
  const auto frame = std::find(standard.begin(), standard.end(), "M");
  if (frame == standard.end() || std::count(standard.begin(), standard.end(), "Ctrl+M") || std::count(standard.begin(), standard.end(), "Alt+M")) {
    std::cerr << "Unexpected frame-only controls\n";
    return 1;
  }
  standard.insert(frame + 1, {"Ctrl+M", "Alt+M"});
  if (standard != full) {
    std::cerr << "Sequence shortcuts must follow M and leave all other controls intact\n";
    return 1;
  }
  std::cout << "PASS frame and sequence controls\n";
}

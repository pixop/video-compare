#pragma once
#include <string>
#include <vector>

struct ControlEntry {
  std::string key;
  std::string description;
};

struct ControlSection {
  std::string title;
  std::vector<ControlEntry> entries;
};

enum class MetricShortcuts { FrameOnly, FrameAndSequence };

std::vector<ControlSection> get_control_sections(MetricShortcuts shortcuts);

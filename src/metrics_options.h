#pragma once

#include <map>
#include <string>
#include <utility>
#include <vector>

namespace metrics {

enum class Region { Auto, Visible, Full };
enum class Sides { Both, Left, Right };
enum class Export { Off, Csv, Json, Both };

// Automatic media-directory profiles may disable exports, never enable them.
bool enables_export(const std::string& settings);

struct Options {
  bool builtin{true};
  std::vector<std::string> selections;
  std::string executable;
  std::string device{"auto"};
  int threads{0};
  bool preload{false};
  Region roi{Region::Auto};
  Sides nr_sides{Sides::Both};
  double duration{10.0};
  double cvqa_interval{1.0};
  std::string simple_step;  // Empty selects 32 on capable workers, native on legacy workers.
  bool qcs{true};
  Export export_format{Export::Off};
  std::map<std::string, std::pair<double, double>> ranges;

  bool external() const { return !selections.empty(); }
  bool frame_nr() const;
  bool sequence_nr() const;
  std::vector<std::string> expand(bool hdr, bool sequence) const;
};

// Each vector preserves the order of occurrences after options-file expansion.
Options parse(const std::vector<std::string>& selections, const std::vector<std::string>& settings,
              const std::vector<std::string>& ranges, const std::vector<std::string>& executables);

}  // namespace metrics

#pragma once

#include <map>
#include <string>
#include <utility>
#include <vector>

namespace metrics {

enum class Region { Auto, Visible, Full };
enum class Sides { Both, Left, Right };
enum class Export { Off, Csv, Json, Both };

const char* help();
bool is_no_reference(const std::string& metric);

// Check automatic options before merging them with trusted command-line arguments.
void validate_auto_profile(const std::vector<std::string>& options, const std::string& path);

struct Options {
  bool builtin{true};
  std::vector<std::string> selections;
  std::string executable;
  bool worker_diagnostics{false};  // Forward worker stderr only for --verbose.
  std::string device{"auto"};
  int threads{0};
  bool preload{false};
  Region roi{Region::Auto};
  Sides nr_sides{Sides::Both};
  double duration{10.0};
  double cvqa_interval{1.0};
  std::string cvvdp_display{"auto"};
  std::string vmaf_distance{"auto"};
  std::string simple_step;  // Empty selects 32 on capable workers, native on legacy workers.
  bool qcs{true};
  Export export_format{Export::Off};
  std::map<std::string, std::pair<double, double>> ranges;

  bool external() const { return !selections.empty(); }
  const char* nr_sides_name() const;
  bool requires_sequence() const;
  bool frame_nr() const;
  bool sequence_nr() const;
  std::vector<std::string> expand(bool hdr, bool sequence) const;
};

// Each vector preserves the order of occurrences after options-file expansion.
Options parse(const std::vector<std::string>& selections, const std::vector<std::string>& settings,
              const std::vector<std::string>& ranges, const std::vector<std::string>& executables);

}  // namespace metrics

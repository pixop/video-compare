#pragma once

#include <map>
#include <string>
#include <utility>
#include <vector>

namespace fipc {
struct Catalog;
}

namespace metrics {

enum class Region { Auto, Visible, Full };
enum class Sides { Both, Left, Right };
enum class Export { Off, Csv, Json, Both };

std::string help(const fipc::Catalog* catalog = nullptr);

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

  std::map<std::string, std::string> settings;  // Options advertised by the worker.

  bool qcs{true};
  Export export_format{Export::Off};
  std::map<std::string, std::pair<double, double>> ranges;

  bool external() const { return !selections.empty(); }

  const char* nr_sides_name() const;
  void validate(const fipc::Catalog& catalog) const;
  std::vector<std::string> expand(const fipc::Catalog& catalog, bool hdr, bool sequence) const;
};

// Each vector preserves the order of occurrences after options-file expansion.
Options parse(const std::vector<std::string>& selections, const std::vector<std::string>& settings, const std::vector<std::string>& ranges, const std::vector<std::string>& executables);

}  // namespace metrics

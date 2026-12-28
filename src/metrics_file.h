#pragma once

#include <cstdio>
#include <string>

namespace metrics {

// A report is private until it has been completely written and closed.
// Reserve the name exclusively, even across concurrent player instances.
class ReportFile {
 public:
  ReportFile() = default;
  ~ReportFile();
  ReportFile(const ReportFile&) = delete;
  ReportFile& operator=(const ReportFile&) = delete;

  static bool exists(const std::string& path);
  bool create(const std::string& temporary);
  void write(const std::string& data);
  void finish();
  void publish(const std::string& path);

 private:
  std::string temporary_;
  std::FILE* file_{nullptr};
};

}  // namespace metrics

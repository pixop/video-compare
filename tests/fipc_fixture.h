#pragma once

#include <fstream>
#include <string>
#include <vector>
#include "pixvqa/fipc_catalog.hpp"

namespace fixture {

inline std::vector<std::string> transcript() {
  std::ifstream file("tests/fixtures/fipc35.golden");

  if (!file) {
    throw std::runtime_error("Cannot open the shared FIPC/3.5 fixture");
  }

  std::vector<std::string> lines;
  std::string line;

  while (std::getline(file, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }

    lines.push_back(line);
  }

  return lines;
}

inline const fipc::Catalog& catalog() {
  static const auto descriptions = [] {
    fipc::Catalog result;

    for (const auto& line : transcript()) {
      if (line.front() == '<' && line.find(" READY ") == std::string::npos && !result.add(fipc::parse(line.substr(2)))) {
        return result;
      }
    }

    throw std::runtime_error("Incomplete catalog");
  }();

  return descriptions;
}

}  // namespace fixture

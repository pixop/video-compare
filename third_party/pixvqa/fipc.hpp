// Copyright (c) 2026 Pixop ApS. SPDX-License-Identifier: MIT
// Shared FIPC/3 wire primitives. C++14, no PixVQA or media dependencies.
#pragma once

#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace fipc {

constexpr char minor_version[] = "5";
inline std::string protocol() { return std::string("FIPC/3.") + minor_version; }

constexpr size_t max_line = 4096;  // excluding LF
constexpr size_t max_metrics = 32;
constexpr uint64_t max_dimension = 8192;
constexpr uint64_t max_pixels = 4096ULL * 2160;
constexpr uint64_t max_frame_bytes = max_pixels * 6;  // per side, RGB48LE
constexpr uint64_t max_frames = 1000000;

inline void require(bool ok, const std::string& reason) {
  if (!ok) throw std::runtime_error("FIPC/3: " + reason);
}

inline bool token(const std::string& value) {
  return !value.empty() && value.find_first_not_of(
      "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.+:,") == std::string::npos;
}

inline bool identifier(const std::string& value) {
  return !value.empty() && value.size() <= 64 &&
         value.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") == std::string::npos;
}

inline std::vector<std::string> list(const std::string& value, bool (*valid)(const std::string&) = identifier) {
  std::vector<std::string> result;
  size_t start = 0;
  for (;;) {
    const auto end = value.find(',', start);
    const auto name = value.substr(start, end - start);
    require(valid(name) && result.size() < max_metrics && std::find(result.begin(), result.end(), name) == result.end(),
            "invalid or repeated name in list");
    result.push_back(name);
    if (end == std::string::npos) return result;
    start = end + 1;
  }
}

inline std::string join(const std::vector<std::string>& values) {
  std::string out;
  for (const auto& value : values) {
    if (!out.empty()) out += ',';
    out += value;
  }
  return out;
}

// Parse decimal digits exactly. Formatted extraction accepts signs on unsigned
// values, and strtoull alone does not distinguish an empty field from zero.
inline uint64_t number(const std::string& s, uint64_t upper) {
  require(!s.empty(), "missing number");
  uint64_t value = 0;
  for (char c : s) {
    const unsigned digit = static_cast<unsigned>(c - '0');
    require(digit <= 9 && digit <= upper && value <= (upper - digit) / 10, "invalid or oversized number");
    value = value * 10 + digit;
  }
  return value;
}

struct Record {
  std::string op;
  std::map<std::string, std::string> fields;

  const std::string& get(const std::string& key) const {
    const auto it = fields.find(key);
    require(it != fields.end(), "missing " + key + " in " + op);
    return it->second;
  }

  uint64_t integer(const std::string& key, uint64_t upper = UINT64_MAX) const {
    return number(get(key), upper);
  }

  void check(const std::string& expected, std::initializer_list<const char*> keys,
             std::initializer_list<const char*> extra = {}) const {
    require(op == expected, "expected " + expected + ", got " + op);
    require(fields.size() == keys.size() + extra.size(), "wrong field count in " + op);
    for (const auto key : keys) get(key);
    for (const auto key : extra) get(key);
  }
};

inline Record parse(const std::string& line) {
  require(line.size() <= max_line, "oversized control record");
  require(line.compare(0, 7, "FIPC/3 ") == 0, "incompatible worker or protocol, need FIPC/3");
  size_t pos = line.find(' ', 7);
  Record record{line.substr(7, pos - 7), {}};
  require(!record.op.empty() && record.op.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") == std::string::npos,
          "invalid opcode");
  while (pos != std::string::npos) {
    const size_t start = pos + 1;
    pos = line.find(' ', start);
    const auto field = line.substr(start, pos - start);
    const auto eq = field.find('=');
    require(eq != std::string::npos, "expected key=value");
    const auto key = field.substr(0, eq);
    const auto value = field.substr(eq + 1);
    require(!key.empty() && key.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") == std::string::npos &&
                token(value) && record.fields.emplace(key, value).second,
            "invalid or duplicate field");
  }
  return record;
}

using Field = std::pair<std::string, std::string>;

inline std::string encode(const std::string& op, const std::vector<Field>& fields = {}) {
  std::string line = "FIPC/3 " + op;
  for (const auto& field : fields) {
    require(token(field.second), "invalid outgoing field " + field.first);
    line += ' ' + field.first + '=' + field.second;
  }
  require(line.size() <= max_line, "oversized control record");
  return line + '\n';
}

}  // namespace fipc

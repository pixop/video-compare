#include "side_aware_logger.h"
#include <iomanip>
#include <iostream>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include "string_utils.h"

extern "C" {
#include <libavutil/log.h>
}

static std::recursive_mutex log_mutex;

thread_local Side log_side = NONE;

static std::unordered_map<Side, std::unordered_set<std::string>> logged_once_messages_per_side;
static const std::unordered_set<std::string> log_once_patterns = {"No accelerated colorspace conversion found from", "Skipping NAL unit %d"};
static const std::unordered_set<std::string> suppress_patterns = {"deprecated pixel format used, make sure you did set range correctly"};

Side previously_logged_side = NONE;
void* previously_logged_ptr = nullptr;
bool previously_logged_trailing_newline = true;

std::string to_string(const Side& side) {
  return side.to_string();
}

std::string sa_format_string(const std::string& message) {
  std::string formatted_string;

  if (log_side.is_valid()) {
    std::string side_label = log_side.to_string();

    if (message.empty()) {
      formatted_string = string_sprintf("[%s]", side_label.c_str());
    } else {
      formatted_string = string_sprintf("[%s] %s", side_label.c_str(), message.c_str());
    }
  } else {
    formatted_string = message;
  }

  return formatted_string;
}

void sa_av_log_callback(void* ptr, int level, const char* fmt, va_list args) {
  if (level > av_log_get_level()) {
    return;
  }

  const std::string message(fmt);

  for (const auto& pattern : suppress_patterns) {
    if (message.find(pattern) != std::string::npos) {
      return;
    }
  }

  bool log_once = false;

  for (const auto& pattern : log_once_patterns) {
    if (message.find(pattern) != std::string::npos) {
      log_once = true;
      break;
    }
  }

  std::lock_guard<std::recursive_mutex> lock(log_mutex);

  if (log_once && !logged_once_messages_per_side[log_side].insert(message).second) {
    return;
  }

  if (log_side.is_valid()) {
    // FFmpeg might log partially in two or more calls. Avoid inserting the side prefix if a newline was not logged previously
    bool must_print_side = previously_logged_trailing_newline;

    if (!previously_logged_trailing_newline && ((previously_logged_side != log_side) || (previously_logged_ptr != ptr))) {
      // However, force a newline for any logging related to different sides and/or contexts, since
      // consecutive calls might pertain to different sides (due to multi-threading). Breaking up partial
      // logging is better than mixing messages.
      std::cerr << "..." << std::endl;

      must_print_side = true;
    }

    if (must_print_side) {
      std::cerr << std::setw(9) << std::left;
      std::cerr << sa_format_string();
      std::cerr << std::setw(0) << std::right;
    }
  }

  av_log_default_callback(ptr, level, fmt, args);

  previously_logged_side = log_side;
  previously_logged_ptr = ptr;
  previously_logged_trailing_newline = !message.empty() && message.back() == '\n';
}

void sa_invoke_av_log_callback(void* ptr, int level, const char* fmt, ...) {
  va_list args;
  va_start(args, fmt);

  sa_av_log_callback(ptr, level, fmt, args);

  va_end(args);
}

void sa_log(const Side& side, int level, const std::string& message) {
  std::lock_guard<std::recursive_mutex> lock(log_mutex);

  ScopedLogSide scoped_log_side(side);

  sa_invoke_av_log_callback(nullptr, level, "%s\n", message.c_str());
}

void sa_log_info(const Side& side, const std::string& message) {
  sa_log(side, AV_LOG_INFO, message);
}

void sa_log_warning(const Side& side, const std::string& message) {
  sa_log(side, AV_LOG_WARNING, message);
}

void sa_log_error(const Side& side, const std::string& message) {
  sa_log(side, AV_LOG_ERROR, message);
}

ScopedLogSide::ScopedLogSide(const Side& new_side) : previous_side_(log_side) {
  log_side = new_side;
}

ScopedLogSide::~ScopedLogSide() {
  log_side = previous_side_;
}

#include "metrics_file.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <cerrno>
#include <stdexcept>
#include <system_error>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#endif

namespace metrics {
namespace {

[[noreturn]] void fail(const char* operation, const std::string& path) {
  const int code = errno;
  throw std::system_error(code ? code : EIO, std::generic_category(), std::string(operation) + " " + path);
}

#ifdef _WIN32
std::wstring wide(const std::string& path) {
  const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data(), int(path.size()), nullptr, 0);
  if (!size) {
    throw std::runtime_error("Invalid UTF-8 in report filename");
  }

  std::wstring result(size, L'\0');
  MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data(), int(path.size()), &result[0], size);

  return result;
}
#endif

}  // namespace

ReportFile::~ReportFile() {
  if (file_) {
    std::fclose(file_);
  }

  if (!temporary_.empty()) {
#ifdef _WIN32
    try {
      DeleteFileW(wide(temporary_).c_str());
    } catch (...) {
    }  // The incomplete file retains its .part extension.
#else
    unlink(temporary_.c_str());
#endif
  }
}

bool ReportFile::exists(const std::string& path) {
#ifdef _WIN32
  if (GetFileAttributesW(wide(path).c_str()) != INVALID_FILE_ATTRIBUTES) {
    return true;
  }

  const auto error = GetLastError();
  if (error == ERROR_FILE_NOT_FOUND) {
    return false;
  }

  throw std::system_error(error, std::system_category(), path);
#else
  struct stat info{};

  if (lstat(path.c_str(), &info) == 0) {
    return true;
  }

  if (errno == ENOENT) {
    return false;
  }

  fail("Cannot check", path);
#endif
}

bool ReportFile::create(const std::string& temporary) {
#ifdef _WIN32
  const auto name = wide(temporary);
  const int fd = _wopen(name.c_str(), _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY | _O_NOINHERIT, _S_IREAD | _S_IWRITE);
#else
  const int fd = open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
#endif

  if (fd < 0) {
    if (errno == EEXIST) {
      return false;
    }

    fail("Cannot create", temporary);
  }

  temporary_ = temporary;

#ifdef _WIN32
  file_ = _fdopen(fd, "wb");

  if (!file_) {
    _close(fd);
  }
#else
  file_ = fdopen(fd, "wb");

  if (!file_) {
    close(fd);
  }
#endif

  if (!file_) {
    fail("Cannot open", temporary);
  }

  return true;
}

void ReportFile::write(const std::string& data) {
  if (std::fwrite(data.data(), 1, data.size(), file_) != data.size()) {
    fail("Cannot write", temporary_);
  }
}

void ReportFile::finish() {
  auto* closing = file_;
  file_ = nullptr;

  if (std::fclose(closing)) {
    fail("Cannot close", temporary_);
  }
}

void ReportFile::publish(const std::string& path) {
  // Plain rename() may overwrite another process's file after a race.
#ifdef _WIN32
  if (!MoveFileW(wide(temporary_).c_str(), wide(path).c_str())) {
    throw std::system_error(GetLastError(), std::system_category(), path);
  }

  temporary_.clear();
#else
#if defined(__linux__) && defined(SYS_renameat2) && defined(RENAME_NOREPLACE)
  if (syscall(SYS_renameat2, AT_FDCWD, temporary_.c_str(), AT_FDCWD, path.c_str(), RENAME_NOREPLACE) == 0) {
    temporary_.clear();
    return;
  }

  if (errno != ENOSYS && errno != EINVAL && errno != EOPNOTSUPP) {
    fail("Cannot publish", path);
  }
#endif
  // link() is exclusive and publishes a complete file. The destructor
  // removes the temporary name on platforms without no-replace rename.
  if (link(temporary_.c_str(), path.c_str())) {
    fail("Cannot publish", path);
  }
#endif
}

}  // namespace metrics

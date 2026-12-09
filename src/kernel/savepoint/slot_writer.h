// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace rex::kernel::savepoint {

class SavepointSlotWriter {
 public:
  explicit SavepointSlotWriter(const std::string& path) : path_(path) {
    // Keep the lock inode stable when the destination is replaced. Refuse a concurrent
    // writer instead of making the command processor wait for another process.
    lock_ = ::open((path_ + ".lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock_ < 0 || ::flock(lock_, LOCK_EX | LOCK_NB) != 0) {
      return;
    }

    std::string temporary = path_ + ".tmp.XXXXXX";
    const int fd = ::mkstemp(temporary.data());
    if (fd < 0) {
      return;
    }
    temporary_ = std::move(temporary);
    file_ = ::fdopen(fd, "wb");
    if (!file_) {
      ::close(fd);
    }
  }

  SavepointSlotWriter(const SavepointSlotWriter&) = delete;
  SavepointSlotWriter& operator=(const SavepointSlotWriter&) = delete;

  ~SavepointSlotWriter() {
    if (file_) std::fclose(file_);
    if (!temporary_.empty()) ::unlink(temporary_.c_str());
    if (lock_ >= 0) ::close(lock_);
  }

  std::FILE* file() const { return file_; }

  bool Publish(bool complete) {
    if (!file_) return false;
    const bool closed = std::fclose(file_) == 0;
    file_ = nullptr;
    if (!closed || !complete || std::rename(temporary_.c_str(), path_.c_str()) != 0) {
      return false;
    }
    temporary_.clear();
    return true;
  }

 private:
  std::string path_;
  std::string temporary_;
  int lock_ = -1;
  std::FILE* file_ = nullptr;
};

}  // namespace rex::kernel::savepoint

// SPDX-License-Identifier: Apache-2.0
#include "ack_store.h"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

namespace jp {
namespace {

std::string dir_of(const std::string& path) {
    const auto slash = path.rfind('/');
    if (slash == std::string::npos) return ".";
    if (slash == 0) return "/";
    return path.substr(0, slash);
}

bool write_all(int fd, const char* data, size_t len) {
    while (len > 0) {
        const ssize_t n = write(fd, data, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        data += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

}  // namespace

void AckStore::load(uint32_t last_seq, uint32_t* clamped_from) {
    value_ = 0;
    dirty_ = false;
    if (clamped_from) *clamped_from = 0;

    const int fd = open(path_.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) return;
        throw std::runtime_error("open " + path_ + ": " + std::strerror(errno));
    }
    char buf[32] = {};
    const ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n < 0) throw std::runtime_error("read " + path_ + ": " + std::strerror(errno));

    char* end = nullptr;
    errno = 0;
    const unsigned long v = std::strtoul(buf, &end, 10);
    if (end == buf || (*end != '\n' && *end != '\0') || errno == ERANGE || v > UINT32_MAX)
        throw std::runtime_error("garbled ack file " + path_);
    value_ = static_cast<uint32_t>(v);

    if (value_ > last_seq) {
        if (clamped_from) *clamped_from = value_;
        value_ = last_seq;
        dirty_ = true;
    }
}

bool AckStore::advance(uint32_t seq) {
    if (seq <= value_) return false;
    value_ = seq;
    dirty_ = true;
    return true;
}

bool AckStore::flush() {
    if (!dirty_) return true;
    const std::string tmp = path_ + ".tmp";
    const int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return false;

    char text[16];
    const int len = std::snprintf(text, sizeof text, "%u\n", value_);
    if (!write_all(fd, text, static_cast<size_t>(len)) || fsync(fd) < 0) {
        const int saved = errno;
        close(fd);
        unlink(tmp.c_str());
        errno = saved;
        return false;
    }
    close(fd);
    if (rename(tmp.c_str(), path_.c_str()) < 0) return false;

    const int dfd = open(dir_of(path_).c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
        fsync(dfd);
        close(dfd);
    }
    dirty_ = false;
    return true;
}

}  // namespace jp

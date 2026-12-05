// SPDX-License-Identifier: Apache-2.0
// Minimal timestamped logging to stderr (wall clock, millisecond resolution).
#pragma once

#include <cstdarg>
#include <cstdio>
#include <ctime>

namespace jp {

__attribute__((format(printf, 1, 2))) inline void logf(const char* fmt, ...) {
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    tm local{};
    localtime_r(&ts.tv_sec, &local);
    char stamp[32];
    std::strftime(stamp, sizeof stamp, "%H:%M:%S", &local);
    std::fprintf(stderr, "%s.%03ld ", stamp, ts.tv_nsec / 1000000);

    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stderr, fmt, ap);
    va_end(ap);
    std::fputc('\n', stderr);
}

}  // namespace jp

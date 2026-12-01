#include "base/base.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>

namespace poyopc {

void Fatal(const char* fmt, ...) {
    std::va_list args;
    va_start(args, fmt);
    std::fputs("[poyopc] fatal: ", stderr);
    std::vfprintf(stderr, fmt, args);
    std::fputc('\n', stderr);
    va_end(args);
    std::abort();
}

}  // namespace poyopc

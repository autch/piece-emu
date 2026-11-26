#pragma once
// piece::strprintf — printf-style formatting into a std::string.
//
// Used for disassembly and diagnostic text throughout the code that is
// compiled into the libretro core.  It is a thin wrapper over vsnprintf(3),
// so it works the same on every toolchain the libretro buildbot uses
// (gcc-9 / libstdc++ without <format>, old Apple deployment targets,
// MinGW, the Android NDK, Emscripten) and on embedded C libraries.
//
// GCC and Clang check the format string against the arguments at compile
// time (-Wformat, enabled by -Wall), so a mismatched conversion is a build
// warning rather than garbage at run time.  Pass std::string arguments as
// .c_str().  Avoid %zu / %lld: older msvcrt-based MinGW runtimes do not
// support them; cast size_t to unsigned long and use %lu.  Portability note: uint32_t is `unsigned int` on every current
// host target, so plain %X / %u are used; an embedded port where uint32_t
// is `unsigned long` (arm-none-eabi newlib) will get -Wformat warnings and
// should switch those sites to <cinttypes> PRIX32 / PRIu32.

#include <cstdarg>
#include <cstdio>
#include <string>

#if defined(__MINGW32__) && defined(__MINGW_PRINTF_FORMAT)
// MinGW: check against whichever printf (msvcrt or mingw ANSI stdio) the
// C library will actually call.
#define PIECE_PRINTF_LIKE(fmt_idx, first_arg) \
    __attribute__((format(__MINGW_PRINTF_FORMAT, fmt_idx, first_arg)))
#elif defined(__GNUC__) || defined(__clang__)
#define PIECE_PRINTF_LIKE(fmt_idx, first_arg) \
    __attribute__((format(printf, fmt_idx, first_arg)))
#else
#define PIECE_PRINTF_LIKE(fmt_idx, first_arg)
#endif

namespace piece {

PIECE_PRINTF_LIKE(1, 0)
inline std::string vstrprintf(const char* fmt, std::va_list ap) {
    char buf[256];
    std::va_list ap2;
    va_copy(ap2, ap);
    const int n = std::vsnprintf(buf, sizeof buf, fmt, ap2);
    va_end(ap2);
    if (n < 0) return std::string();
    if (static_cast<std::size_t>(n) < sizeof buf) return std::string(buf, static_cast<std::size_t>(n));
    std::string out(static_cast<std::size_t>(n), '\0');
    std::vsnprintf(&out[0], out.size() + 1, fmt, ap);
    return out;
}

PIECE_PRINTF_LIKE(1, 2)
inline std::string strprintf(const char* fmt, ...) {
    std::va_list ap;
    va_start(ap, fmt);
    std::string out = vstrprintf(fmt, ap);
    va_end(ap);
    return out;
}

} // namespace piece

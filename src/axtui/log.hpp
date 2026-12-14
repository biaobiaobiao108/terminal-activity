// A log for problems with terminals. It's written only if AXTUI_LOG names a file.
#pragma once
#include <string_view>

namespace axtui {

bool logging();
#if defined(__MINGW32__) && !defined(__clang__)
__attribute__((format(gnu_printf, 1, 2)))
#elif defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 1, 2)))
#endif
void log(const char* format, ...);
// Escape characters and the like, made readable, and long ones cut short.
void log_bytes(const char* what, std::string_view bytes);

}  // namespace axtui

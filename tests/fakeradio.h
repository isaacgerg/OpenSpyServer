// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// What the stand-ins for the radios' libraries share: a log of the calls, in the file $FAKE_RADIO_LOG, and orders
// from the test, which are files beside it. Without the order "quiet" the radios hear noise as well.
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unistd.h>

inline std::string radioLog() { const char* p = std::getenv("FAKE_RADIO_LOG"); return p ? p : "/dev/null"; }
inline void note(const char* format, ...)
{
    std::FILE* f = std::fopen(radioLog().c_str(), "a");
    if (!f) return;
    va_list a;
    va_start(a, format);
    std::vfprintf(f, format, a);
    va_end(a);
    std::fputc('\n', f);
    std::fclose(f);
}
inline bool ordered(const char* what) { return access((radioLog() + "." + what).c_str(), F_OK) == 0; }
/// An order carried out a single time.
inline bool once(const char* what) { return ordered(what) && std::remove((radioLog() + "." + what).c_str()) == 0; }

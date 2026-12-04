#ifndef BASE_THREAD_UTILS_H_
#define BASE_THREAD_UTILS_H_

#include <cstdint>

namespace base {

// Returns the calling thread's native ID, or zero if unavailable.
uint64_t GetCurrentNativeThreadId();

// Sets the calling thread's diagnostic name from a null-terminated UTF-8
// string. Pass the complete name; no prefix or thread ID is added. Null is
// ignored. Best effort, subject to OS limits (Linux/Android truncate to 15
// bytes; macOS rejects names longer than 63 bytes). Failures do not affect the
// thread.
void SetThreadName(const char* name);

}  // namespace base

#endif  // BASE_THREAD_UTILS_H_

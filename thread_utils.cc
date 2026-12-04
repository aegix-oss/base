#include "base/thread_utils.h"

#if defined(_WIN32)
#include <string>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <pthread.h>
#elif defined(__linux__) || defined(__ANDROID__)
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace base {

uint64_t GetCurrentNativeThreadId() {
#if defined(_WIN32)
  return GetCurrentThreadId();
#elif defined(__APPLE__)
  uint64_t tid = 0;
  if (pthread_threadid_np(nullptr, &tid) != 0) {
    return 0;
  }
  return tid;
#elif defined(__linux__) || defined(__ANDROID__)
  const long native_tid = syscall(SYS_gettid);
  if (native_tid < 0) {
    return 0;
  }
  return static_cast<uint64_t>(native_tid);
#else
  return 0;
#endif
}

void SetThreadName(const char* name) {
  if (!name) {
    return;
  }
#if defined(_WIN32)
  // Resolve dynamically so older Windows versions can still load the SDK.
  using SetDescription = HRESULT(WINAPI*)(HANDLE, PCWSTR);
  const HMODULE module = GetModuleHandleW(L"KernelBase.dll");
  if (!module) {
    return;
  }
  const auto set_description = reinterpret_cast<SetDescription>(
      GetProcAddress(module, "SetThreadDescription"));
  if (set_description) {
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name,
                                           -1, nullptr, 0);
    if (length == 0) {
      return;
    }
    std::wstring wide_name(length, L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1,
                            wide_name.data(), length) == 0) {
      return;
    }
    set_description(GetCurrentThread(), wide_name.c_str());
  }
#elif defined(__APPLE__)
  pthread_setname_np(name);
#elif defined(__linux__) || defined(__ANDROID__)
  prctl(PR_SET_NAME, name, 0UL, 0UL, 0UL);
#endif
}

}  // namespace base

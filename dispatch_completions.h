#ifndef BASE_DISPATCH_COMPLETIONS_H_
#define BASE_DISPATCH_COMPLETIONS_H_

#include <cstddef>
#include <cstring>
#include <type_traits>

#include "absl/log/absl_log.h"
#include "absl/status/status.h"

namespace base {
namespace internal {

// Dispatch a batch already removed from the OS queue, on its owner thread.
// context_for extracts epoll data.ptr, kevent udata or IOCP lpOverlapped.
// Contexts must have the validated native completion prefix and remain alive
// until dispatched; null checks cannot validate arbitrary or dangling pointers.
// A callback may release its own context before returning, but must not free a
// context referenced by another undispatched event in this batch. The event
// pointer itself borrows the caller's batch storage and must not be retained.
template <typename Completion, typename Event, typename ContextFor>
absl::Status DispatchCompletions(Event* events,
                                 size_t count,
                                 ContextFor context_for) {
  static_assert(std::is_standard_layout<Completion>::value,
                "native completion prefix must have a stable layout");
  absl::Status result;
  for (size_t i = 0; i < count; ++i) {
    const void* context = context_for(events[i]);
    if (!context) {
      ABSL_LOG_EVERY_N_SEC(ERROR, 5)
          << "DispatchCompletions skipping entry " << i << '/' << count
          << ": missing context";
      result.Update(absl::InvalidArgumentError("completion without context"));
      continue;
    }
    decltype(Completion::callback) callback = nullptr;
    // Copy only the function pointer, not the event or payload. A foreign
    // protocol node may share the validated ABI prefix without being a C++
    // Completion object; memcpy avoids accessing it through an aliasing cast.
    // Foreign prefix layout/calling convention must be verified by the adapter.
    std::memcpy(
        &callback,
        static_cast<const char*>(context) + offsetof(Completion, callback),
        sizeof(callback));
    if (!callback) {
      ABSL_LOG_EVERY_N_SEC(ERROR, 5)
          << "DispatchCompletions skipping entry " << i << '/' << count
          << ": missing callback";
      result.Update(absl::InvalidArgumentError("completion without callback"));
      continue;
    }
    callback(&events[i]);
    // The callback is allowed to destroy context; never inspect it afterwards.
  }
  // All entries have already left the OS queue: report the first error only
  // after dispatching the remaining valid entries so their completions survive.
  return result;
}

}  // namespace internal
}  // namespace base
#endif  // BASE_DISPATCH_COMPLETIONS_H_

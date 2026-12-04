#include "base/dispatch_completions.h"
#include "base/tests/test_support.h"

namespace {
struct Completion;
struct Event {
  Completion* context;
  int bytes;
};
struct Completion {
  void (*callback)(Event*) = nullptr;
  int* bytes = nullptr;
  bool destroy_on_completion = false;
};

void Complete(Event* event) {
  Completion* completion = event->context;
  *completion->bytes += event->bytes;
  if (completion->destroy_on_completion) {
    delete completion;
  }
}

void* ContextFor(const Event& event) {
  return event.context;
}
}  // namespace

int main() {
  int bytes = 0;
  Completion valid{Complete, &bytes};
  Completion missing_callback;
  auto* self_releasing = new Completion{Complete, &bytes, true};
  Event batch[] = {{nullptr, 100},
                   {&valid, 3},
                   {&missing_callback, 100},
                   {self_releasing, 7},
                   {&valid, 11}};
  const auto status =
      base::internal::DispatchCompletions<Completion>(batch, 5, ContextFor);
  REQUIRE(absl::IsInvalidArgument(status));
  REQUIRE(bytes == 21);

  Event successful[] = {{&valid, 2}, {&valid, 5}};
  REQUIRE_OK(base::internal::DispatchCompletions<Completion>(successful, 2,
                                                             ContextFor));
  REQUIRE(bytes == 28);
  REQUIRE_OK(base::internal::DispatchCompletions<Completion>(successful, 0,
                                                             ContextFor));
  REQUIRE(bytes == 28);
}

#include "base/executor.h"
#include "base_options.h"
#include "coroutine_extra.h"

namespace {
class BaseCoroutineAdapter {
 public:
  explicit BaseCoroutineAdapter(base::CoroutineResumeMode mode)
      : executor_("", mode) {}
  template <class T>
  using Task = base::coro::Task<T>;
  static const char* Name() { return "base"; }
  static int Version() { return 0; }

  template <class F>
  void Run(F&& callback) {
    executor_.Run(std::forward<F>(callback));
  }
  template <class F>
  void RunCoroutine(F&& factory) {
    executor_.Run(std::forward<F>(factory));
  }
  template <class F>
  void Post(F&& callback) {
    executor_.Post(std::forward<F>(callback));
  }
  template <class F>
  void Spawn(F&& factory) {
    executor_.Spawn(std::forward<F>(factory));
  }
  void Stop() { executor_.Stop(); }

 private:
  base::Executor executor_;
};
}  // namespace

int main(int argc, char** argv) {
  try {
    io_compare::RunBaseBenchmark<
        io_compare::CoroutineExtra<BaseCoroutineAdapter>>(argc, argv);
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

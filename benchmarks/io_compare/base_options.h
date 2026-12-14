#ifndef BASE_BENCHMARKS_IO_COMPARE_BASE_OPTIONS_H_
#define BASE_BENCHMARKS_IO_COMPARE_BASE_OPTIONS_H_

#include <iostream>
#include <stdexcept>
#include <string_view>

#include "base/coroutine/resume_mode.h"
#include "common.h"

namespace io_compare {
// Keep the positional arguments (including the network port) unchanged.
template <class Benchmark>
void RunBaseBenchmark(int argc, char** argv) {
  using Mode = base::CoroutineResumeMode;
  Mode mode = Mode::kBaseChained;
  bool specified = false;
  int count = 1;
  for (int i = 1; i < argc; ++i) {
    std::string_view arg(argv[i]);
    if (!arg.starts_with("--resume-mode")) {
      argv[count++] = argv[i];
      continue;
    }
    Require(!specified, "duplicate --resume-mode");
    specified = true;
    if (arg == "--resume-mode=corral_fifo") {
      mode = Mode::kCorralFifo;
    } else {
      Require(arg == "--resume-mode=base_chained", "invalid --resume-mode");
    }
  }
  Benchmark(Options::Parse(count, argv), mode).Run();
  // Successful Run/Start guarantees binding or throws before admission.
  if (specified) {
    std::cerr << (mode == Mode::kBaseChained
                      ? "RESUME_MODE base_chained bound=1"
                      : "RESUME_MODE corral_fifo bound=0")
              << '\n';
  }
}
}  // namespace io_compare
#endif

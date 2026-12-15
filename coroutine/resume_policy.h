#pragma once

#include <cstddef>
#include <exception>
#include <utility>

namespace base::coro {
class SpawnScope;
class SpawnScopeTestPeer;
}  // namespace base::coro
namespace corral {
class Executor;
namespace detail {
class BasePromise;
}
}  // namespace corral

namespace base::coro::detail {
// Only include this file via the published corral/detail/ResumePolicy.h.
// Owner-thread only. The slot borrows a ready promise just like runSoon.
class ResumePolicy final {
  using Promise = ::corral::detail::BasePromise;
  using Drive = void(ResumePolicy&, const bool*) noexcept;

 public:
  explicit ResumePolicy(Drive& drive) noexcept : drive_(&drive) {}
  ResumePolicy(const ResumePolicy&) = delete;
  ResumePolicy& operator=(const ResumePolicy&) = delete;

 private:
  friend class ::base::coro::SpawnScope;
  friend class ::base::coro::SpawnScopeTestPeer;
  friend class ::corral::Executor;
  friend class ::corral::detail::BasePromise;

  // Preserve work already accepted. A nested drain must never undo retirement.
  void retire() noexcept {
    retiring_ = true;
    accepting_ = false;
  }

  bool enter(bool allow) noexcept {
    return std::exchange(accepting_, allow && !retiring_);
  }

  bool pending() const noexcept { return next_ != nullptr; }

  bool offer(Promise& promise) noexcept {
    if (!accepting_ || next_) {
      return false;
    }
    next_ = &promise;
#ifndef NDEBUG
    ++accepted_;
#endif
    return true;
  }

  void drain(const bool* live) noexcept {
    if (!*live || !next_) {
      std::terminate();
    }
    drive_(*this, live);
  }

  template <class Resume>
  void consume(const bool* live, Resume resume) noexcept {
#ifndef NDEBUG
    std::size_t length = 0;
#endif
    do {
      auto* item = std::exchange(next_, nullptr);
#ifndef NDEBUG
      ++consumed_;
      if (++length > longest_) {
        longest_ = length;
      }
#endif
      resume(*item);
      // Both item and this may be gone. Check the outer stack flag first.
    } while (*live && next_);
  }

  Promise* next_ = nullptr;
  Drive* const drive_;
  bool accepting_ = false;
  bool retiring_ = false;
#if (defined(__linux__) && (defined(__arm__) || defined(__x86_64__))) || \
    (defined(__APPLE__) && defined(__aarch64__))
  // Only one direct child may run inside a parent's await_suspend.
  bool inChild_ = false;
#endif
#ifndef NDEBUG
  std::size_t offered_ = 0;
  std::size_t queued_ = 0;
  std::size_t accepted_ = 0;
  std::size_t consumed_ = 0;
  std::size_t longest_ = 0;
#endif
};
}  // namespace base::coro::detail

namespace corral::detail {
using BoundResumePolicy = ::base::coro::detail::ResumePolicy;
}  // namespace corral::detail

#ifndef BASE_ONCE_CALLBACK_H_
#define BASE_ONCE_CALLBACK_H_

#if defined(__linux__) || defined(__APPLE__)
#include <cassert>
#endif
#include <cstddef>
#include <functional>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

namespace base {
class TaskScheduler;

#if defined(__linux__) || defined(__APPLE__)
class TaskQueue;
class TaskProcessor;
#endif

// Recognize empty nullable callback wrappers without requiring every callable
// object to define operator bool. Ordinary lambdas/functors are considered
// valid.
template <typename Callback>
bool IsEmptyCallback(const Callback& callback) {
  if constexpr (std::is_pointer_v<Callback>) {
    return callback == nullptr;
  }
  return false;
}

template <typename Signature>
bool IsEmptyCallback(const std::function<Signature>& callback) {
  return !callback;
}

template <class Callback>
void DiscardCallback(Callback&& callback) {
  // Retain the former by-value API's capture consumption on rejection.
  std::decay_t<Callback> discarded(std::forward<Callback>(callback));
  (void)discarded;
}

// Owns a type-erased, move-only callback with a void() invocation interface.
// Use for queued work or continuations whose stored target should be invoked
// at most once. Unlike MoveOnlyCallback, Run() consumes the target instead of
// retaining it for another call. "Once" does not guarantee execution: Reset()
// and destruction discard pending work without invoking it.
//
// Lifecycle:
//   * Default construction creates an empty callback.
//   * Construction from a callable owns a decayed copy/move of that callable.
//   * Moving transfers ownership and leaves the source empty.
//   * Run() empties the wrapper before entering user code, and releases the
//     detached target when the call exits, including when the target throws.
//   * Reset() releases a pending target and leaves the wrapper empty.
// An empty wrapper may be reused by move-assigning a new OnceCallback.
//
// Example: transfer an owned resource into work, then consume it.
//   auto value = std::make_unique<int>(42);
//   base::OnceCallback pending([value = std::move(value)] {
//     Process(*value);  // Application-defined work; value stays alive here.
//   });
//   auto ready = std::move(pending);  // pending is now empty.
//   if (ready) {
//     ready.Run();  // Releases the lambda and its unique_ptr before returning.
//   }
//   // ready is now empty; calling Run() again would be invalid.
//
// To discard pending work, call pending.Reset() or let it go out of scope.
// To supply arguments, capture them in the callable. Reference captures remain
// borrowed: their referents must outlive any invocation that accesses them.
// The wrapper does not schedule work, select a thread, or provide a separate
// cancellation handle. It is not thread-safe; access and ownership transfers
// between threads require external synchronization.
//
// Small targets use 64 inline bytes when their alignment fits max_align_t and
// moving them cannot throw. Other targets use a heap allocation. The wrapper
// itself performs no allocation during Run(), but user code may allocate.
// Run() invokes the target as an rvalue and discards any returned value.
//
// Queue safety: the executing target is detached from its slot before user code
// runs. A callback may therefore cause Stop() to discard the containing queue
// without destroying its own active captures. Reset() only discards a target
// still held by the wrapper; it cannot interrupt an already-running callback.
class OnceCallback {
 public:
  // Creates an empty wrapper. Check operator bool before calling Run().
  OnceCallback() noexcept = default;

  // Owns a callable invocable with no arguments as std::decay_t<F>&&.
  // Copyable lvalues are copied; rvalues are moved. Construction/allocation may
  // throw. Empty callable wrappers and null function pointers are not detected:
  // pass a valid target, or use default construction to represent no work.
  template <class F>
    requires(!std::is_same_v<std::decay_t<F>, OnceCallback>)
  explicit OnceCallback(F&& function) {
    using T = std::decay_t<F>;
    constexpr bool local = sizeof(T) <= sizeof(storage_) &&
                           alignof(T) <= alignof(std::max_align_t) &&
                           std::is_nothrow_move_constructible_v<T>;
    if constexpr (local) {
      new (storage_) T(std::forward<F>(function));
    } else {
      *reinterpret_cast<T**>(storage_) = new T(std::forward<F>(function));
    }
    dispatch_ = [](void* data, bool run) {
      if constexpr (local) {
        auto* stored = static_cast<T*>(data);
        if (run) {
          // Leave no live target in the slot when user code can reenter Stop.
          T callback(std::move(*stored));
          stored->~T();
          std::invoke(std::move(callback));
        } else {
          stored->~T();
        }
      } else {
        // Take ownership for both execution and discard, including unwinding.
        std::unique_ptr<T> callback(*static_cast<T**>(data));
        if (run) {
          std::invoke(std::move(*callback));
        }
      }
    };
    move_ = [](void* from, void* to) noexcept {
      if constexpr (local) {
        auto* stored = static_cast<T*>(from);
        new (to) T(std::move(*stored));
        stored->~T();
      } else {
        *static_cast<T**>(to) = *static_cast<T**>(from);
      }
    };
  }

  // Transfers the target without allocating; other becomes empty.
  OnceCallback(OnceCallback&& other) noexcept {
    dispatch_ = std::exchange(other.dispatch_, nullptr);
    move_ = other.move_;
    if (dispatch_) {
      move_(other.storage_, storage_);
    }
  }

  // Discards this wrapper's pending target, then takes other's target.
  // A non-self move leaves other empty; self-move is a no-op.
  OnceCallback& operator=(OnceCallback&& other) noexcept {
    if (this != &other) {
      Reset();
      dispatch_ = std::exchange(other.dispatch_, nullptr);
      move_ = other.move_;
      if (dispatch_) {
        move_(other.storage_, storage_);
      }
    }
    return *this;
  }

  // Ownership is exclusive, including when the underlying callable is copyable.
  OnceCallback(const OnceCallback&) = delete;
  OnceCallback& operator=(const OnceCallback&) = delete;

  // Discards any pending target without executing it.
  ~OnceCallback() { Reset(); }

  // Reports whether a target is stored, not whether that target is itself
  // valid.
  explicit operator bool() const { return dispatch_ != nullptr; }

  // Calling an empty wrapper is undefined behavior. A stored target must also
  // satisfy its own invocation preconditions. Consumes the target before
  // invocation, so reentrant code sees an empty wrapper unless new work has
  // been assigned to it. Target exceptions propagate after cleanup; the
  // consumed target is not available for retry.
  void Run() {
    auto dispatch = std::exchange(dispatch_, nullptr);
    dispatch(storage_, true);
  }

  // Discards pending work without calling it. Safe on an empty wrapper and safe
  // to repeat. Capture destructors must not throw; this operation is noexcept.
  void Reset() noexcept {
    if (auto dispatch = std::exchange(dispatch_, nullptr)) {
      dispatch(storage_, false);
    }
  }

 private:
#if defined(__linux__) || defined(__APPLE__)
  friend class TaskQueue;
  friend class TaskProcessor;
  friend class TaskScheduler;

  template <class F>
  static constexpr bool CanEmplaceTrivial =
      sizeof(std::decay_t<F>) <= 64 &&
#if defined(__APPLE__)
      // Larger captures retain the existing erased move path on Apple ARM.
      sizeof(std::decay_t<F>) <= 2 * sizeof(void*) &&
#endif
      alignof(std::decay_t<F>) <= alignof(std::max_align_t) &&
      std::is_trivially_constructible_v<std::decay_t<F>, F&&> &&
      std::is_trivially_destructible_v<std::decay_t<F>> &&
      std::is_trivially_copyable_v<std::decay_t<F>> &&
      std::is_nothrow_move_constructible_v<std::decay_t<F>> &&
      !requires(void* storage) {
        std::decay_t<F>::operator new(sizeof(std::decay_t<F>), storage);
      };

  template <class F>
    requires(CanEmplaceTrivial<F>)
#if defined(__ANDROID__)
  __attribute__((always_inline))
#endif
  void EmplaceTrivial(F&& function) noexcept {
    // Only the scheduler can reuse an empty slot. Trivial inline construction
    // cannot throw, invoke user constructors or reenter publication.
    assert(!dispatch_);
    // Replace an empty wrapper in place, retaining the regular constructor.
    ::new (static_cast<void*>(this)) OnceCallback(std::forward<F>(function));
  }

#endif

  alignas(std::max_align_t) std::byte storage_[64];
  void (*dispatch_)(void*, bool) = nullptr;
  void (*move_)(void*, void*) noexcept = nullptr;
};
}  // namespace base
#endif

#ifndef BASE_MOVE_ONLY_CALLBACK_H_
#define BASE_MOVE_ONLY_CALLBACK_H_

#include <cstddef>
#include <functional>
#include <new>
#include <type_traits>
#include <utility>

namespace base {

// C++20 move-only void callback for general use. Supports captures such as
// unique_ptr without requiring std::function's copyable target. Small noexcept-
// movable targets occupy 64 inline bytes; larger/aligned/throwing-move targets
// allocate once at registration. Invocation itself does not allocate.
//
// The wrapper is move-only; a copyable lvalue target is copied into storage,
// while an rvalue target is moved. Invocation calls the target as an lvalue.
// Not thread-safe. Calling an empty callback is invalid. Target exceptions
// propagate to the caller; Reset and destruction release the stored target.
template <class... Args>
class MoveOnlyCallback {
  // Preserve the register-friendly ABI for tiny views, but avoid constructing
  // another owning Status/result at the erased function-pointer boundary.
  template <class T>
  using DispatchArg = std::conditional_t<std::is_trivially_copyable_v<T> &&
                                             sizeof(T) <= 2 * sizeof(void*),
                                         T,
                                         T&&>;

 public:
  // Construct an empty callback.
  MoveOnlyCallback() noexcept = default;

  // nullptr also denotes an empty callback.
  MoveOnlyCallback(std::nullptr_t) noexcept {}

  // Take ownership of any compatible callable. Empty function pointers and
  // bool-testable empty wrappers remain empty. Allocation/construction may
  // throw.
  template <class F>
    requires(!std::is_same_v<std::decay_t<F>, MoveOnlyCallback> &&
             std::is_invocable_r_v<void, std::decay_t<F>&, Args...>)
  MoveOnlyCallback(F&& function) {
    using T = std::decay_t<F>;
    if constexpr (std::is_pointer_v<T> ||
                  requires(const T& f) { static_cast<bool>(f); }) {
      if (!function) {
        return;
      }
    }
    constexpr bool local = sizeof(T) <= sizeof(storage_) &&
                           alignof(T) <= alignof(std::max_align_t) &&
                           std::is_nothrow_move_constructible_v<T>;
    if constexpr (local) {
      new (storage_) T(std::forward<F>(function));
    } else {
      *reinterpret_cast<T**>(storage_) = new T(std::forward<F>(function));
    }
    invoke_ = [](void* data, DispatchArg<Args>... args) {
      T* value;
      if constexpr (local) {
        value = static_cast<T*>(data);
      } else {
        value = *static_cast<T**>(data);
      }
      std::invoke(*value, std::forward<Args>(args)...);
    };
    relocate_ = [](void* from, void* to) noexcept {
      if constexpr (local) {
        auto* value = static_cast<T*>(from);
        if (to) {
          new (to) T(std::move(*value));
        }
        value->~T();
      } else {
        auto* value = *static_cast<T**>(from);
        if (to) {
          *static_cast<T**>(to) = value;
        } else {
          delete value;
        }
      }
    };
  }

  // Transfer ownership, leaving other empty; never allocate during a move.
  MoveOnlyCallback(MoveOnlyCallback&& other) noexcept { Move(other); }

  // Destroy the previous target and take other's target. Self-move is harmless.
  MoveOnlyCallback& operator=(MoveOnlyCallback&& other) noexcept {
    if (this != &other) {
      Reset();
      Move(other);
    }
    return *this;
  }

  // Targets may own noncopyable resources; copying is intentionally
  // unavailable.
  MoveOnlyCallback(const MoveOnlyCallback&) = delete;

  MoveOnlyCallback& operator=(const MoveOnlyCallback&) = delete;

  // Destroy the callable and free fallback storage, if used.
  ~MoveOnlyCallback() { Reset(); }

  // True when a callable target is present.
  explicit operator bool() const noexcept { return invoke_ != nullptr; }

  // Invoke the retained target with forwarded result arguments. Requires a
  // nonempty callback; invocation does not consume or reset it.
  void operator()(DispatchArg<Args>... args) {
    invoke_(storage_, std::forward<Args>(args)...);
  }

  // Retain by-value call semantics for lvalues, without making rvalue owning
  // results pass through an extra temporary before the erased invocation.
  void operator()(const Args&... args)
    requires(!(std::is_same_v<DispatchArg<Args>, Args> && ...) &&
             (std::is_copy_constructible_v<Args> && ...))
  {
    (*this)(Args(args)...);
  }

  // Release the target and become empty. May be called repeatedly.
  void Reset() noexcept {
    if (relocate_) {
      relocate_(storage_, nullptr);
    }
    invoke_ = nullptr;
    relocate_ = nullptr;
  }

 private:
  // Relocate inline storage or transfer a fallback pointer from another
  // wrapper.
  void Move(MoveOnlyCallback& other) noexcept {
    invoke_ = std::exchange(other.invoke_, nullptr);
    relocate_ = std::exchange(other.relocate_, nullptr);
    if (relocate_) {
      relocate_(other.storage_, storage_);
    }
  }

  alignas(std::max_align_t) std::byte storage_[64];
  void (*invoke_)(void*, DispatchArg<Args>...) = nullptr;
  void (*relocate_)(void*, void*) noexcept = nullptr;
};

}  // namespace base

#endif  // BASE_MOVE_ONLY_CALLBACK_H_

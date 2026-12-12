#ifndef BASE_NET_SOCKET_CALLBACK_H_
#define BASE_NET_SOCKET_CALLBACK_H_

#include <cstddef>
#include <functional>
#include <new>
#include <type_traits>
#include <utility>

#include "base/check.h"
#include "base/status.h"

namespace base {
namespace internal {

// C++20 move-only void callback used by socket APIs. Supports captures such as
// unique_ptr without requiring std::function's copyable target. Small noexcept-
// movable targets occupy 64 inline bytes; larger/aligned/throwing-move targets
// allocate once at registration. Invocation itself does not allocate.
//
// Not thread-safe. Empty callbacks can be detected before API admission;
// calling an empty callback is invalid. Target exceptions propagate to the
// socket's dispatch boundary, which closes/drains before reporting failure to
// WaitClosed.
template <class... Args>
class SocketCallback {
  // Preserve the register-friendly ABI for tiny views, but avoid constructing
  // another owning Status/result at the erased function-pointer boundary.
  template <class T>
  using DispatchArg = std::conditional_t<std::is_trivially_copyable_v<T> &&
                                             sizeof(T) <= 2 * sizeof(void*),
                                         T,
                                         T&&>;

 public:
  // Construct an empty callback.
  SocketCallback() noexcept = default;

  // nullptr also denotes an empty callback.
  SocketCallback(std::nullptr_t) noexcept {}

  // Take ownership of any compatible callable. Empty function pointers and
  // bool-testable empty wrappers remain empty. Allocation/construction may
  // throw.
  template <class F>
    requires(!std::is_same_v<std::decay_t<F>, SocketCallback> &&
             std::is_invocable_r_v<void, std::decay_t<F>&, Args...>)
  SocketCallback(F&& function) {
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
  SocketCallback(SocketCallback&& other) noexcept { Move(other); }

  // Destroy the previous target and take other's target. Self-move is harmless.
  SocketCallback& operator=(SocketCallback&& other) noexcept {
    if (this != &other) {
      Reset();
      Move(other);
    }
    return *this;
  }

  // Targets may own noncopyable resources; copying is intentionally
  // unavailable.
  SocketCallback(const SocketCallback&) = delete;

  SocketCallback& operator=(const SocketCallback&) = delete;

  // Destroy the callable and free fallback storage, if used.
  ~SocketCallback() { Reset(); }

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
  void Move(SocketCallback& other) noexcept {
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

// A transport's persistent receive subscription. Ordinary delivery calls the
// stored callable in place, without relocating both callbacks for each packet.
// Reset during a callback disables further deliveries immediately, but retains
// both callable objects until that invocation returns (including exceptions).
// Owner-thread only; Data may be a UDP batch or a future stream buffer view.
template <class Data>
class SocketSubscription {
 public:
  using Callback = SocketCallback<Data>;
  using ErrorCallback = SocketCallback<Status>;

  SocketSubscription() = default;

  SocketSubscription(const SocketSubscription&) = delete;

  SocketSubscription& operator=(const SocketSubscription&) = delete;

  SocketSubscription(SocketSubscription&&) = delete;

  SocketSubscription& operator=(SocketSubscription&&) = delete;

  // Install only outside dispatch; transports enforce their receiver admission
  // policy before calling this. No per-delivery allocation is introduced.
  void Set(Callback&& receive, ErrorCallback&& error) {
    BASE_CHECK(!invoking_ && receive && error);
    receive_ = std::move(receive);
    error_ = std::move(error);
    stopped_ = false;
  }

  // A stopped subscription becomes inactive before its callable is destroyed.
  explicit operator bool() const noexcept {
    return bool(receive_) && !stopped_;
  }

  // Used to reject replacing a receiver from within its own active callback.
  bool IsInvoking() const noexcept { return invoking_; }

  // Deliver a borrowed view. A callback may Reset, but cannot replace itself.
  void Invoke(Data data) { Dispatch(receive_, std::move(data)); }

  // Error callbacks obey the same lifetime and self-stop rules as data
  // delivery.
  void InvokeError(Status status) { Dispatch(error_, std::move(status)); }

  // Stop delivery immediately. Release captures now unless a callback is on
  // the stack; in that case Dispatch releases them after it returns or throws.
  void Reset() noexcept {
    stopped_ = true;
    if (!invoking_) {
      receive_.Reset();
      error_.Reset();
    }
  }

 private:
  template <class CallbackType, class Value>
  void Dispatch(CallbackType& callback, Value&& value) {
    BASE_CHECK(!invoking_ && !stopped_ && callback);
    invoking_ = true;
    try {
      callback(std::forward<Value>(value));
    } catch (...) {
      invoking_ = false;
      Reset();
      throw;
    }
    invoking_ = false;
    if (stopped_) {
      Reset();
    }
  }

  Callback receive_;
  ErrorCallback error_;
  bool invoking_ = false;
  bool stopped_ = false;
};

}  // namespace internal
}  // namespace base

#endif  // BASE_NET_SOCKET_CALLBACK_H_

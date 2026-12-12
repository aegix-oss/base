#ifndef BASE_NETWORK_SOCKET_SUBSCRIPTION_H_
#define BASE_NETWORK_SOCKET_SUBSCRIPTION_H_

#include <utility>

#include "base/check.h"
#include "base/move_only_callback.h"
#include "base/status.h"

namespace base::internal {

// A transport's persistent receive subscription. Ordinary delivery calls the
// stored callable in place, without relocating both callbacks for each packet.
// Reset during a callback disables further deliveries immediately, but retains
// both callable objects until that invocation returns (including exceptions).
// Owner-thread only; Data may be a UDP batch or a future stream buffer view.
template <class Data>
class SocketSubscription {
 public:
  using Callback = MoveOnlyCallback<Data>;
  using ErrorCallback = MoveOnlyCallback<Status>;

  SocketSubscription() = default;

  SocketSubscription(const SocketSubscription&) = delete;

  SocketSubscription& operator=(const SocketSubscription&) = delete;

  SocketSubscription(SocketSubscription&&) = delete;

  SocketSubscription& operator=(SocketSubscription&&) = delete;

  // Install only outside dispatch; transports enforce their receiver admission
  // policy before calling this. No per-delivery allocation is introduced.
  void Set(Callback&& receive, ErrorCallback&& error) {
    BASE_DCHECK(!invoking_ && receive && error);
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
    BASE_DCHECK(!invoking_ && !stopped_ && callback);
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

}  // namespace base::internal

#endif  // BASE_NETWORK_SOCKET_SUBSCRIPTION_H_

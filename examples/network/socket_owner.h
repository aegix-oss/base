#ifndef BASE_EXAMPLES_NETWORK_SOCKET_OWNER_H_
#define BASE_EXAMPLES_NETWORK_SOCKET_OWNER_H_

#include <array>
#include <functional>
#include <memory>

#include "base/executor.h"
#include "base/logging.h"

#if BASE_ENABLE_COROUTINES
#include "base/coroutine/coroutine.h"
#endif

namespace base {
namespace examples {

// Shared lifetime plumbing for the finite, owner-thread echo examples. It is
// example code, not another socket abstraction or production task scheduler.
template <class SocketType, size_t Count = 1>
class SocketOwner {
 public:
  using Done = std::function<void(Status)>;

  // Callback shutdown: reject new work, drain every owned socket, then notify.
  // For coroutine Run(), cancellation reaches async_close through finally.
  void Stop(Status status = {}, const char* operation = nullptr) {
    if (stopping_) {
      return;
    }
    stopping_ = true;
    status_ = std::move(status);
    if (!status_.ok()) {
      LOGE("{} {} failed: {}", name_, operation ? operation : "operation",
           status_.ToString());
    }
    LOGI("{} stopping", name_);
    for (auto& socket : sockets_) {
      if (socket) {
        ++pending_close_;
      }
    }
    if (!pending_close_) {
      Finish();
      return;
    }
    for (size_t i = 0; i < Count; ++i) {
      if (!sockets_[i]) {
        continue;
      }
      BASE_CHECK(sockets_[i]
                     ->WaitClosed([this, i](Status result) {
                       if (status_.ok() && !result.ok()) {
                         status_ = std::move(result);
                       }
                       sockets_[i].reset();
                       if (--pending_close_ == 0) {
                         Finish();
                       }
                     })
                     .ok());
      sockets_[i]->Close();
    }
  }

 protected:
  SocketOwner(Executor& executor, const char* name)
      : executor_(executor), name_(name) {
    LOGI("{} constructed", name_);
  }

  ~SocketOwner() {
    for (const auto& socket : sockets_) {
      BASE_CHECK(!socket);
    }
    LOGI("{} destroyed", name_);
  }

  void Begin(Done done = {}) {
    BASE_CHECK(!started_);
    started_ = true;
    done_ = std::move(done);
    LOGI("{} starting", name_);
  }

  SocketType& socket() { return *sockets_[0]; }

  // Print the operation's error before the finite example fails its contract.
  void CheckStatus(const Status& status, const char* operation) const {
    if (!status.ok()) {
      LOGE("{} {} failed: {}", name_, operation, status.ToString());
    }
    BASE_CHECK(status.ok());
  }

  void Open(size_t index = 0) {
    auto result = SocketType::Open(executor_);
    CheckStatus(result.status(), "open");
    sockets_[index] = std::move(*result);
  }

#if BASE_ENABLE_COROUTINES
  // The owners live outside each try_ body. Finally cannot abandon this drain.
  coro::Task<void> async_close() {
    stopping_ = true;
    LOGI("{} stopping", name_);
    for (auto& socket : sockets_) {
      if (!socket) {
        continue;
      }
      auto status = co_await socket->async_close();
      LOGD("{} close completed: {}", name_, status.ToString());
      CheckStatus(status, "close");
      socket.reset();
    }
    LOGI("{} stopped", name_);
  }
#endif

  Executor& executor_;
  std::array<std::unique_ptr<SocketType>, Count> sockets_;

 private:
  void Finish() {
    LOGI("{} stopped", name_);
    auto done = std::move(done_);
    if (done) {
      done(std::move(status_));
    }
  }

  const char* name_;
  Done done_;
  Status status_;
  size_t pending_close_ = 0;
  bool started_ = false;
  bool stopping_ = false;
};

}  // namespace examples
}  // namespace base

#endif  // BASE_EXAMPLES_NETWORK_SOCKET_OWNER_H_

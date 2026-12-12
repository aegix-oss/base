#include "base/coroutine/tcp_awaiter.h"

namespace base {
namespace coro {

bool TcpConnectAwaiter::await_suspend(corral::Handle continuation) {
  auto status = socket_.Connect(
      peer_, [this](Status result) { Complete(std::move(result)); });
  if (!status.ok()) {
    result_ = std::move(status);
    return false;
  }
  Register(continuation);
  return true;
}

bool TcpConnectAwaiter::await_cancel(corral::Handle) noexcept {
  return socket_.CancelConnect();
}

bool TcpAcceptAwaiter::await_suspend(corral::Handle continuation) {
  auto status = socket_.Accept(
      [this](TcpSocket::AcceptResult result) { Complete(std::move(result)); });
  if (!status.ok()) {
    result_ = std::move(status);
    return false;
  }
  Register(continuation);
  return true;
}

bool TcpAcceptAwaiter::await_cancel(corral::Handle) noexcept {
  if (socket_.CancelAccept()) {
    Cancelled();
    return true;
  }
  return false;
}

bool TcpSendAwaiter::await_suspend(corral::Handle continuation) {
  auto status = socket_.Submit(
      bytes_,
      [this](SocketTransferResult result) {
        operation_ = nullptr;
        Complete(std::move(result));
      },
      &operation_);
  if (!status.ok()) {
    result_.status = std::move(status);
    return false;
  }
  Register(continuation);
  return true;
}

bool TcpSendAwaiter::await_cancel(corral::Handle) noexcept {
  return operation_ ? socket_.CancelSend(operation_) : true;
}

bool TcpReceiveAwaiter::await_suspend(corral::Handle continuation) {
  auto status = socket_.Receive(
      [this](TcpSocket::ReceiveResult result) { Complete(std::move(result)); });
  if (!status.ok()) {
    result_ = std::move(status);
    return false;
  }
  Register(continuation);
  return true;
}

bool TcpReceiveAwaiter::await_cancel(corral::Handle) noexcept {
  if (socket_.CancelReceive()) {
    Cancelled();
    return true;
  }
  return false;
}

}  // namespace coro
}  // namespace base

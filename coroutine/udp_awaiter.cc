#include "base/coroutine/udp_awaiter.h"

#include "base/network/udp_socket.h"

namespace base {
namespace coro {

UdpReceiveAwaiter::UdpReceiveAwaiter(UdpReceiveAwaiter&& other) noexcept
    : SocketAwaiter<StatusOr<ReceiveBatch>>(std::move(other)),
      socket_(other.socket_) {}

bool UdpReceiveAwaiter::await_suspend(corral::Handle continuation) {
  auto status = socket_.ReceiveOnce(
      [this](StatusOr<ReceiveBatch> result) { Complete(std::move(result)); });
  if (!status.ok()) {
    result_ = std::move(status);
    return false;
  }
  Register(continuation);
  return true;
}

bool UdpReceiveAwaiter::await_cancel(corral::Handle) noexcept {
  if (socket_.CancelReceive()) {
    Cancelled();
    return true;
  }
  return false;
}

bool UdpReceiveAwaiter::await_must_resume() const noexcept {
  return !IsCancelled(result_.status());
}

UdpSendAwaiter::UdpSendAwaiter(UdpSendAwaiter&& other) noexcept
    : SocketAwaiter<DatagramSendResult>(std::move(other)),
      socket_(other.socket_),
      packet_(other.packet_) {}

bool UdpSendAwaiter::await_suspend(corral::Handle continuation) {
  UdpSocket::SendOperation* operation = nullptr;
  auto status = socket_.SubmitSingle(packet_, {}, &operation,
                                     [this](DatagramSendResult result) {
                                       operation_ = nullptr;
                                       Complete(std::move(result));
                                     });
  operation_ = operation;
  if (!status.ok()) {
    result_.status = std::move(status);
    return false;
  }
  Register(continuation);
  return true;
}

bool UdpSendAwaiter::await_cancel(corral::Handle) noexcept {
  return socket_.CancelSend(static_cast<UdpSocket::SendOperation*>(operation_));
}

bool UdpSendAwaiter::await_must_resume() const noexcept {
  return !IsCancelled(result_.status);
}

UdpSendBatchAwaiter::UdpSendBatchAwaiter(UdpSendBatchAwaiter&& other) noexcept
    : SocketAwaiter<SendBatchResult>(std::move(other)),
      socket_(other.socket_),
      packets_(other.packets_) {}

bool UdpSendBatchAwaiter::await_suspend(corral::Handle continuation) {
  UdpSocket::SendOperation* operation = nullptr;
  auto status = socket_.Submit(
      packets_,
      [this](SendBatchResult result) {
        operation_ = nullptr;
        Complete(std::move(result));
      },
      &operation);
  operation_ = operation;
  if (!status.ok()) {
    result_.status = status;
    result_.packets.resize(packets_.size());
    for (auto& packet : result_.packets) {
      packet.status = status;
    }
    return false;
  }
  Register(continuation);
  return true;
}

bool UdpSendBatchAwaiter::await_cancel(corral::Handle) noexcept {
  return socket_.CancelSend(static_cast<UdpSocket::SendOperation*>(operation_));
}

bool UdpSendBatchAwaiter::await_must_resume() const noexcept {
  if (!result_.status.ok() && !IsCancelled(result_.status)) {
    return true;
  }
  for (const auto& packet : result_.packets) {
    if (!IsCancelled(packet.status)) {
      return true;
    }
  }
  return false;
}

}  // namespace coro
}  // namespace base

#include "base/network/tcp_socket.h"

#include <algorithm>
#include <utility>

#include "base/executor.h"

namespace base {

struct TcpSocket::SendOperation {
  // Stable intrusive node, owned by a pending/completed queue or retired cache.
  SendOperation* next = nullptr;
  // Borrowed until completion; result.bytes is the confirmed stream prefix.
  ConstBuffer buffer;
  SocketTransferResult result;
  SendCallback callback;
  bool cancelled = false;
};

StatusOr<std::unique_ptr<TcpSocket>> TcpSocket::Open(
    Executor& executor,
    const SocketOptions& options) {
  if (!executor.IsCurrent()) {
    return FailedPreconditionError(
        "TcpSocket::Open requires the Executor owner");
  }
  if (!options.max_pending_send_batches || !options.max_pending_send_bytes ||
      !options.receive_budget) {
    return InvalidArgumentError("invalid TCP queue limits");
  }
  auto socket =
      std::unique_ptr<TcpSocket>(new TcpSocket(executor.event_loop(), options));
  return InitializeSocket(std::move(socket),
                          [](TcpSocket& value) { return value.Initialize(); });
}

TcpSocket::~TcpSocket() noexcept {
  BASE_CHECK(owner_ == std::this_thread::get_id());
  BASE_CHECK(closed_ && !NativePending() && !pumping_);
  BASE_CHECK(!connect_ && !accept_ && !receive_once_ && !sends_ && !completed_);
  BASE_CHECK(accepted_ == kInvalidSocketFd && !pump_task_.IsPending());
}

StatusOr<SocketAddress> TcpSocket::PeerAddress() const {
  CheckThread();
  if (!connected_) {
    return FailedPreconditionError("TCP socket is not connected");
  }
  return peer_;
}

Status TcpSocket::Connect(const SocketAddress& peer,
                          ConnectCallback completion) {
  CheckThread();
  if (closing_ || closed_ || connecting_ || connected_ || listening_ ||
      connect_) {
    return FailedPreconditionError("TCP socket cannot connect");
  }
  if (!completion || peer.host().family() != options_.address_family) {
    return InvalidArgumentError("invalid TCP connect callback or address");
  }
  // ConnectEx requires an explicit bind; readiness connect keeps the OS's
  // automatic endpoint selection (and its ephemeral-port sharing semantics).
  if (capabilities_.native_completion && !bound_) {
    auto status =
        Socket::Bind({options_.address_family == AF_INET ? IpAddress::Any4()
                                                         : IpAddress::Any6(),
                      0});
    if (!status.ok()) {
      return status;
    }
  }
  if (!capabilities_.native_completion && !registered_) {
    auto status =
        RegisterReadiness(kSocketEventReadable | kSocketEventWritable);
    if (!status.ok()) {
      return status;
    }
  }
  peer_ = peer;
  LogLifecycle("TCP connect");
  connect_ = std::move(completion);
  connecting_ = true;
  auto result = TryConnect(peer);
  if (result.kind == IoResult::kComplete) {
    ConnectCompleted(result.error);
  } else if (result.kind == IoResult::kBlocked) {
    connect_blocked_ = true;
    if (registered_ && !loop_.SupportsEdgeTriggered()) {
      [[maybe_unused]] const auto status =
          loop_.RearmSocket(fd_, kSocketEventWritable);
      BASE_DCHECK(status.ok());
    }
  }
  return {};
}

Status TcpSocket::Listen(int backlog) {
  CheckThread();
  auto status = ValidateOpen();
  if (!status.ok()) {
    return status;
  }
  if (backlog <= 0) {
    return InvalidArgumentError("TCP backlog must be positive");
  }
  if (connecting_ || connected_ || listening_) {
    return FailedPreconditionError("TCP socket cannot listen");
  }
  if (::listen(fd_, backlog)) {
#ifdef _WIN32
    return SocketError(WSAGetLastError(), "listen");
#else
    return SocketError(errno, "listen");
#endif
  }
  if (!capabilities_.native_completion) {
    status = RegisterReadiness(kSocketEventReadable);
    if (!status.ok()) {
      return status;
    }
  }
  listening_ = true;
  LogLifecycle("TCP listen");
  return {};
}

Status TcpSocket::Accept(AcceptCallback completion) {
  CheckThread();
  if (closing_ || closed_ || !listening_ || accept_ || AcceptPending()) {
    return FailedPreconditionError("TCP listener cannot accept");
  }
  if (!completion) {
    return InvalidArgumentError("empty accept callback");
  }
  accept_ = std::move(completion);
  accept_cancelled_ = false;
  // Even after a consumed readiness edge, a freshly requested accept can probe
  // the backlog once. Only EAGAIN then requires another readiness notification.
  accept_blocked_ = false;
  const auto result = TryAccept();
  if (result.kind == IoResult::kComplete) {
    AcceptCompleted(result.error, accepted_);
  } else if (result.kind == IoResult::kBlocked) {
    accept_blocked_ = true;
    if (registered_ && !loop_.SupportsEdgeTriggered()) {
      [[maybe_unused]] const auto status =
          loop_.RearmSocket(fd_, kSocketEventReadable);
      BASE_DCHECK(status.ok());
    }
  }
  return {};
}

Status TcpSocket::Send(ConstBuffer bytes, SendCallback completion) {
  return Submit(bytes, std::move(completion), nullptr);
}

Status TcpSocket::Receive(ReceiveCompletion completion) {
  CheckThread();
  auto status = ValidateConnected();
  if (!status.ok()) {
    return status;
  }
  if (!completion) {
    return InvalidArgumentError("empty receive callback");
  }
  if (WantsReceive() || ReceivePending() || receive_ready_ ||
      receive_.IsInvoking()) {
    return FailedPreconditionError("TCP receiver already active");
  }
  receive_once_ = std::move(completion);
  stopping_receive_ = false;
  if (PrepareReceive()) {
    Notify();
  }
  return {};
}

Status TcpSocket::StartReceive(ReceiveCallback receive,
                               ReceiveErrorCallback error) {
  CheckThread();
  auto status = ValidateConnected();
  if (!status.ok()) {
    return status;
  }
  if (!receive || !error) {
    return InvalidArgumentError("empty receive callback");
  }
  if (WantsReceive() || ReceivePending() || receive_ready_ ||
      receive_.IsInvoking()) {
    return FailedPreconditionError("TCP receiver already active");
  }
  receive_.Set(std::move(receive), std::move(error));
  LogLifecycle("TCP start receive");
  stopping_receive_ = false;
  if (PrepareReceive()) {
    Notify();
  }
  return {};
}

void TcpSocket::StopReceive() {
  CheckThread();
  if (!receive_ && !receive_.IsInvoking()) {
    return;
  }
  receive_.Reset();
  stopping_receive_ = true;
  LogLifecycle("TCP stop receive");
  if (ReceivePending()) {
    PlatformCancelReceive();
  } else {
    receive_ready_ = false;
  }
}

Status TcpSocket::ShutdownWrite() {
  CheckThread();
  auto status = ValidateConnected();
  if (!status.ok()) {
    return status;
  }
  if (write_closed_) {
    return {};
  }
  if (pending_sends_) {
    return FailedPreconditionError("TCP sends must retire first");
  }
  status = SocketError(PlatformShutdownWrite(), "shutdown write");
  if (status.ok()) {
    write_closed_ = true;
    LogLifecycle("TCP shutdown write");
  }
  return status;
}

void TcpSocket::Close() {
  BASE_CHECK(owner_ == std::this_thread::get_id());
  if (closing_ || closed_) {
    return;
  }
  closing_ = true;
  LogLifecycle("TCP close requested");
  receive_.Reset();
  send_blocked_ = false;
  connect_blocked_ = false;
  accept_blocked_ = false;
  if (connect_ && !ConnectPending() && !connect_ready_) {
    connect_status_ = CancelledError("TCP socket closed");
    connect_ready_ = true;
    connecting_ = false;
  }
  if (accept_ && !AcceptPending()) {
    CloseHandle(std::exchange(accepted_, kInvalidSocketFd));
    accept_status_ = CancelledError("TCP listener closed");
    accept_ready_ = true;
  }
  if (receive_once_ && !ReceivePending()) {
    receive_status_ = CancelledError("TCP socket closed");
    receive_bytes_ = 0;
    receive_ready_ = true;
  }
  CloseNative();
  Notify();
}

#if BASE_ENABLE_COROUTINES
coro::TcpConnectAwaiter TcpSocket::async_connect(const SocketAddress& peer) {
  return coro::TcpConnectAwaiter(*this, peer);
}

coro::TcpAcceptAwaiter TcpSocket::async_accept() {
  return coro::TcpAcceptAwaiter(*this);
}

coro::TcpSendAwaiter TcpSocket::async_send(ConstBuffer bytes) {
  return coro::TcpSendAwaiter(*this, bytes);
}

coro::TcpReceiveAwaiter TcpSocket::async_receive() {
  return coro::TcpReceiveAwaiter(*this);
}

coro::SocketCloseAwaiter<TcpSocket> TcpSocket::async_close() {
  return coro::SocketCloseAwaiter<TcpSocket>(*this);
}
#endif

TcpSocket::TcpSocket(EventLoop& loop, const SocketOptions& options)
    : Socket(loop, options) {}

TcpSocket::AcceptResult TcpSocket::Adopt(EventLoop& loop,
                                         const SocketOptions& options,
                                         SocketFd fd) {
  std::unique_ptr<TcpSocket> socket;
  try {
    socket.reset(new TcpSocket(loop, options));
  } catch (...) {
    CloseHandle(fd);
    throw;
  }
  return InitializeSocket(std::move(socket), [fd](TcpSocket& value) {
    return value.Initialize(fd);
  });
}

Status TcpSocket::Initialize(SocketFd adopted) {
  auto status = Socket::PlatformOpen(Type::kTcp, adopted);
  if (!status.ok()) {
    return status;
  }
  status = PlatformInitialize();
  if (!status.ok()) {
    return status;
  }
  if (adopted != kInvalidSocketFd) {
    status = RefreshLocalAddress();
    if (status.ok()) {
      status = RefreshPeerAddress();
    }
    if (!status.ok()) {
      return status;
    }
    bound_ = connected_ = true;
    if (!capabilities_.native_completion) {
      return RegisterReadiness(kSocketEventReadable | kSocketEventWritable);
    }
  }
  return {};
}

Status TcpSocket::ValidateConnected() const {
  if (closing_ || closed_) {
    return FailedPreconditionError("TCP socket is closing");
  }
  if (!connected_) {
    return FailedPreconditionError("TCP socket is not connected");
  }
  return {};
}

Status TcpSocket::Submit(ConstBuffer bytes,
                         SendCallback&& completion,
                         SendOperation** token) {
  CheckThread();
  auto status = ValidateConnected();
  if (!status.ok()) {
    return status;
  }
  if (write_closed_) {
    return FailedPreconditionError("TCP write half is closed");
  }
  if (!completion) {
    return InvalidArgumentError("empty send callback");
  }
  if (pending_sends_ >= options_.max_pending_send_batches ||
      bytes.size() > options_.max_pending_send_bytes - pending_bytes_) {
    return ResourceExhaustedError("TCP send queue is full");
  }
  auto operation = spare_sends_.Acquire();
  operation->buffer = bytes;
  operation->callback = std::move(completion);
  if (token) {
    *token = operation.get();
  }
  ++pending_sends_;
  pending_bytes_ += bytes.size();
  sends_.Push(std::move(operation));
  DriveSend();
  if (!pumping_ && completed_) {
    Notify();
  }
  return {};
}

bool TcpSocket::CancelConnect() {
  CheckThread();
  if (connect_ready_) {
    return false;
  }
  Close();
  return false;
}

bool TcpSocket::CancelAccept() {
  CheckThread();
  if (accept_ready_) {
    return false;
  }
  if (AcceptPending()) {
    accept_cancelled_ = true;
    PlatformCancelAccept();
    return false;
  }
  accept_.Reset();
  return true;
}

bool TcpSocket::CancelSend(SendOperation* operation) {
  CheckThread();
  operation->cancelled = true;
  if (operation == sends_.front() && SendPending()) {
    PlatformCancelSend();
  } else if (auto removed = sends_.Remove(operation)) {
    removed->result.status = CancelledError("TCP send cancelled");
    completed_.Push(std::move(removed));
  }
  Notify();
  return false;
}

bool TcpSocket::CancelReceive() {
  CheckThread();
  if (receive_ready_) {
    return false;
  }
  if (ReceivePending()) {
    PlatformCancelReceive();
    return false;
  }
  receive_once_.Reset();
  return true;
}

void TcpSocket::Notify() {
  if (!pump_task_.IsPending()) {
    pump_task_ = loop_.PostTask([this] { Pump(); });
    BASE_DCHECK(pump_task_.IsValid());
  }
}

void TcpSocket::Pump() {
  BASE_DCHECK_EQ(owner_, std::this_thread::get_id());
  if (pumping_) {
    return;
  }
  pumping_ = true;
  try {
    DriveConnect();
    DriveAccept();
    DriveSend();
    DispatchSends();
    DriveReceive();
  } catch (...) {
    close_status_ = InternalError("TCP callback threw an exception");
    Close();
  }
  pumping_ = false;
  if (completed_ || connect_ready_ || accept_ready_ || receive_ready_) {
    Notify();
  }
  if (closing_) {
    FinishClose();
  }
}

void TcpSocket::DriveConnect() {
  if (connecting_ && !ConnectPending() && !connect_blocked_ && !closing_) {
    const auto result = FinishConnect();
    if (result.kind == IoResult::kBlocked) {
      connect_blocked_ = true;
      if (registered_ && !loop_.SupportsEdgeTriggered()) {
        [[maybe_unused]] const auto status =
            loop_.RearmSocket(fd_, kSocketEventWritable);
        BASE_DCHECK(status.ok());
      }
    } else {
      ConnectCompleted(result.error);
    }
  }
  if (connect_ready_ && connect_) {
    connect_ready_ = false;
    auto completion = std::move(connect_);
    completion(std::move(connect_status_));
  }
}

void TcpSocket::DriveAccept() {
  if (accept_ && !accept_ready_ && !AcceptPending() && !accept_blocked_ &&
      !closing_) {
    auto result = TryAccept();
    if (result.kind == IoResult::kComplete) {
      AcceptCompleted(result.error, accepted_);
    } else if (result.kind == IoResult::kBlocked) {
      accept_blocked_ = true;
      if (registered_ && !loop_.SupportsEdgeTriggered()) {
        [[maybe_unused]] const auto status =
            loop_.RearmSocket(fd_, kSocketEventReadable);
        BASE_DCHECK(status.ok());
      }
    }
  }
  if (accept_ready_ && accept_) {
    AcceptResult result =
        accept_status_.ok()
            ? Adopt(loop_, options_, std::exchange(accepted_, kInvalidSocketFd))
            : AcceptResult(accept_status_);
    accept_ready_ = false;
    auto completion = std::move(accept_);
    completion(std::move(result));
  }
}

void TcpSocket::DriveSend() {
  size_t budget = 64;
  while (sends_ && !SendPending() && !send_blocked_ && budget--) {
    auto& operation = *sends_.front();
    if (operation.result.bytes == operation.buffer.size() ||
        !operation.result.status.ok()) {
      completed_.Push(sends_.Pop());
      continue;
    }
    if (closing_ || operation.cancelled) {
      operation.result.status = CancelledError("TCP send cancelled");
      completed_.Push(sends_.Pop());
      continue;
    }
    auto remaining = operation.buffer.subspan(operation.result.bytes);
    const auto result =
        TrySend(remaining.first(std::min<size_t>(remaining.size(), 65536)));
    if (result.kind == IoResult::kPending) {
      break;
    }
    if (result.kind == IoResult::kBlocked) {
      send_blocked_ = true;
      if (registered_ && !loop_.SupportsEdgeTriggered()) {
        [[maybe_unused]] const auto status =
            loop_.RearmSocket(fd_, kSocketEventWritable);
        BASE_DCHECK(status.ok());
      }
      break;
    }
    CompleteSend(result.error, result.bytes);
  }
  if (sends_ && !SendPending() && !send_blocked_) {
    Notify();
  }
}

void TcpSocket::DriveReceive() {
  for (size_t budget = 0; budget < options_.receive_budget; ++budget) {
    if (!receive_ready_) {
      if (closing_ || !WantsReceive() || ReceivePending() ||
          !PrepareReceive()) {
        return;
      }
    }
    const bool failed = !receive_status_.ok() && !IsCancelled(receive_status_);
    DeliverReceive();
    if (completed_) {
      DispatchSends();
    }
    if (failed) {
      Close();
      return;
    }
    if (read_eof_) {
      return;
    }
  }
  if (!closing_ && WantsReceive() && !ReceivePending()) {
    Notify();
  }
}

bool TcpSocket::PrepareReceive() {
  if (read_eof_) {
    receive_status_ = {};
    receive_bytes_ = 0;
    receive_ready_ = true;
    return true;
  }
  if (receive_blocked_) {
    return false;
  }
  const auto result = TryReceive();
  if (result.kind == IoResult::kPending) {
    return false;
  }
  if (result.kind == IoResult::kBlocked) {
    receive_blocked_ = true;
    if (registered_ && !loop_.SupportsEdgeTriggered()) {
      [[maybe_unused]] const auto status =
          loop_.RearmSocket(fd_, kSocketEventReadable);
      BASE_DCHECK(status.ok());
    }
    return false;
  }
  receive_status_ = SocketError(result.error, "TCP receive");
  receive_bytes_ = result.bytes;
  read_eof_ = !result.error && !result.bytes;
  receive_ready_ = true;
  return true;
}

void TcpSocket::DeliverReceive() {
  receive_ready_ = false;
  ConstBuffer bytes = std::span(receive_buffer_).first(receive_bytes_);
  if (receive_once_) {
    auto completion = std::move(receive_once_);
    if (receive_status_.ok()) {
      completion(bytes);
    } else {
      completion(std::move(receive_status_));
    }
  } else if (receive_) {
    if (receive_status_.ok()) {
      receive_.Invoke(bytes);
    } else {
      receive_.InvokeError(std::move(receive_status_));
    }
    if (read_eof_) {
      receive_.Reset();
    }
  }
}

void TcpSocket::ConnectCompleted(int error) {
  connecting_ = false;
  connect_status_ = closing_ ? CancelledError("TCP connect cancelled")
                             : SocketError(error, "TCP connect");
  if (connect_status_.ok()) {
    connect_status_ = RefreshLocalAddress();
    if (connect_status_.ok()) {
      bound_ = connected_ = true;
    }
  }
  connect_ready_ = true;
  if (!connect_status_.ok()) {
    Close();
  }
  Notify();
}

void TcpSocket::AcceptCompleted(int error, SocketFd accepted) {
  accepted_ = accepted;
  accept_status_ = closing_ || accept_cancelled_
                       ? CancelledError("TCP accept cancelled")
                       : SocketError(error, "TCP accept");
  if (!accept_status_.ok()) {
    CloseHandle(std::exchange(accepted_, kInvalidSocketFd));
  }
  accept_ready_ = true;
  Notify();
}

void TcpSocket::SendCompleted(int error, size_t bytes) {
  CompleteSend(error, bytes);
  Notify();
}

void TcpSocket::ReceiveCompleted(int error, size_t bytes) {
  if (stopping_receive_ && !receive_once_) {
    receive_ready_ = false;
    Notify();
    return;
  }
  receive_status_ = closing_ ? CancelledError("TCP receive cancelled")
                             : SocketError(error, "TCP receive");
  receive_bytes_ = receive_status_.ok() ? bytes : 0;
  read_eof_ = receive_status_.ok() && bytes == 0;
  receive_ready_ = true;
  // The IOCP dispatch guard must retire before a reader can close the socket.
  // Platform::AfterCompletion drives the read or queues the normal pump.
}

void TcpSocket::CompleteSend(int error, size_t bytes) {
  auto& operation = *sends_.front();
  BASE_DCHECK(bytes <= operation.buffer.size() - operation.result.bytes);
  operation.result.bytes += bytes;
  operation.result.native_error = error;
  operation.result.status = SocketError(error, "TCP send");
  if (!error && !bytes && operation.result.bytes < operation.buffer.size()) {
    operation.result.status = InternalError("TCP send made no progress");
  }
}

void TcpSocket::DispatchSends() {
  const auto* boundary = completed_.back();
  while (completed_) {
    auto operation = completed_.Pop();
    const bool last = operation.get() == boundary;
    --pending_sends_;
    pending_bytes_ -= operation->buffer.size();
    auto completion = std::move(operation->callback);
    auto result = std::move(operation->result);
    operation->buffer = {};
    operation->result = {};
    operation->cancelled = false;
    spare_sends_.Recycle(std::move(operation));
    completion(std::move(result));
    if (last) {
      break;
    }
  }
}

void TcpSocket::FinishClose() {
  if (closed_ || pumping_ || NativePending() || connect_ || accept_ ||
      receive_once_ || sends_ || completed_) {
    return;
  }
  pump_task_.Cancel();
  CompleteClose();
}

void TcpSocket::OnSocketEvent(EventLoop*, SocketFd, SocketEventMask events) {
  if (events & (kSocketEventReadable | kSocketEventError)) {
    receive_blocked_ = accept_blocked_ = false;
  }
  if (events & (kSocketEventWritable | kSocketEventError)) {
    send_blocked_ = connect_blocked_ = false;
  }
  Pump();
}

Status TcpSocket::RefreshPeerAddress() {
  auto address = NativeAddress(true);
  if (!address.ok()) {
    return address.status();
  }
  peer_ = *address;
  return {};
}

}  // namespace base

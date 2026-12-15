#include "base/network/udp_socket.h"

#include <algorithm>
#include <limits>
#include <utility>
#include <variant>

#include "base/check.h"
#include "base/executor.h"

#if defined(__linux__) && defined(__x86_64__) && defined(__clang__) && \
    !defined(__ANDROID__) && defined(__cpp_rtti)
#include "base/epoll_event_loop.h"
#define BASE_UDP_DEFER_WRITABLE 1
#else
#define BASE_UDP_DEFER_WRITABLE 0
#endif

namespace base {
namespace {

// A batch produces one completion even when it sends multiple datagrams.
constexpr size_t kMaxSendCompletionsPerPump = 64;
constexpr size_t kMaxDatagramsPerDriveSend = 64;

}  // namespace

struct UdpSocket::SendOperation {
  // Intrusive link in the pending/completed queue. Owned by exactly one queue
  // or one unique_ptr cache slot; never shared or accessed across threads.
  SendOperation* next = nullptr;
  // The common single-datagram path owns its descriptors and result inline.
  // Payload bytes always remain borrowed until completion.
  Datagram packet;
  // First packet without a final result; confirmed prefixes are never resent.
  size_t cursor = 0;
  // Logical packets covered by the outstanding native operation (GSO/USO may
  // cover more than one). Relevant only while SendPending() is true.
  size_t inflight_count = 1;
  // Total admitted payload bytes, charged until completion is dispatched.
  size_t bytes = 0;
  // Cancellation requested; already confirmed results remain observable.
  bool cancelled = false;
  // Select packet/single_result instead of batch/result.packets storage.
  bool single = false;

  // Batch status plus owned per-packet results, transferred to the caller.
  SendBatchResult result;
  // Single callback send avoids a one-element result vector allocation.
  DatagramSendResult single_result;
  // Owned batch descriptors; payload bytes in their spans remain borrowed.
  std::vector<Datagram> batch;
  // Flattened batch buffer descriptors, or a single send's overflow (>4).
  // Validated limit is 64 buffers per datagram; four is not an API limit.
  std::vector<ConstBuffer> buffers;
  // Small single-send storage for common header/payload/trailer scatter I/O.
  // Increasing this increases every node and up to 16 cached nodes per socket;
  // use buffers above for 5..64 descriptors instead of taxing all sends.
  static constexpr size_t kInlineBufferCount = 4;
  std::array<ConstBuffer, kInlineBufferCount> inline_buffers;
  // Exactly one deferred completion. Moving it out precedes node recycling.
  std::variant<SendCallback, SendBatchCallback> callback;

  std::span<const Datagram> Packets() const {
    return single ? std::span<const Datagram>(&packet, 1)
                  : std::span<const Datagram>(batch);
  }

  DatagramSendResult& Result(size_t index) {
    return single ? single_result : result.packets[index];
  }
};

StatusOr<std::unique_ptr<UdpSocket>> UdpSocket::Open(
    Executor& executor,
    const SocketOptions& options) {
  if (!executor.IsCurrent()) {
    return FailedPreconditionError(
        "UdpSocket::Open requires the Executor owner");
  }
  if (!options.max_pending_send_batches || !options.max_pending_send_bytes ||
      !options.receive_budget || !options.max_receive_packet_size ||
      options.max_receive_packet_size > 65535 || !options.receive_batch_size ||
      options.receive_batch_size > 16 ||
      (options.max_receive_packet_size != 65535 &&
       options.receive_coalescing != SocketFeature::kDisabled)) {
    return InvalidArgumentError("invalid socket options");
  }
  auto socket =
      std::unique_ptr<UdpSocket>(new UdpSocket(executor.event_loop(), options));
  return InitializeSocket(
      std::move(socket), [](UdpSocket& value) { return value.PlatformOpen(); });
}

UdpSocket::~UdpSocket() noexcept {
  BASE_CHECK(owner_ == std::this_thread::get_id());
  BASE_CHECK(closed_ && fd_ == kInvalidSocketFd && !NativePending());
  BASE_CHECK(!dispatch_depth_ && !sends_ && !completed_ && !receive_once_);
  BASE_CHECK(!close_callback_ && !pump_task_.IsPending() &&
             !retry_.IsPending());
}

Status UdpSocket::Bind(const SocketAddress& address) {
  auto result = Socket::Bind(address);
  if (result.ok() && !capabilities_.native_completion) {
    result = RegisterReadiness(kSocketEventReadable | kSocketEventWritable);
    if (!result.ok()) {
      bound_ = false;
    }
#if BASE_UDP_DEFER_WRITABLE
    // A UDP transmit completion can wake epoll even when no writer is
    // blocked. Keep the full listener mask, but defer EPOLLOUT in the kernel.
    // On failure the original read/write registration remains in effect.
    if (result.ok()) {
      if (auto* epoll = dynamic_cast<EpollEventLoop*>(&loop_)) {
        (void)epoll->SetUdpWriteInterest(fd_, false);
      }
    }
#endif
  }
  return result;
}

DatagramSendResult UdpSocket::Send(const Datagram& packet) {
  CheckThread();
  DatagramSendResult result;
  result.status = ValidateOpen();
  if (!result.status.ok()) {
    return result;
  }
  size_t bytes = 0;
  result.status = ValidatePacket(packet, bytes);
  if (!result.status.ok()) {
    return result;
  }
  if (sends_ || SendPending() || send_blocked_) {
    result.status = UnavailableError("UDP queued send is still pending");
    return result;
  }
  const auto sent = TrySend(packet, 0, false);
  BASE_DCHECK_NE(sent.kind, IoResult::kPending);
  result.native_error = sent.error;
  result.status = SocketError(sent.error, "UDP send");
  if (result.status.ok()) {
    result.bytes = sent.bytes;
  }
  return result;
}

Status UdpSocket::Send(const Datagram& packet, SendCallback callback) {
  if (!callback) {
    return InvalidArgumentError("empty send callback");
  }
  return SubmitSingle(packet, {}, nullptr, std::move(callback));
}

Status UdpSocket::SendBatch(std::span<const Datagram> packets,
                            SendBatchCallback callback) {
  return Submit(packets, std::move(callback));
}

Status UdpSocket::StartReceive(ReceiveCallback callback,
                               ReceiveErrorCallback error) {
  CheckThread();
  auto status = ValidateOpen();
  if (!status.ok()) {
    return status;
  }
  if (!callback || !error) {
    return InvalidArgumentError("empty UDP receive callback");
  }
  if (WantsReceive() || ReceivePending() || receive_ready_ ||
      receive_.IsInvoking()) {
    return FailedPreconditionError("UDP receiver already active");
  }
  storage_.Clear();
  stopping_receive_ = false;
  receive_.Set(std::move(callback), std::move(error));
  LogLifecycle("UDP start receive");
  if (PrepareReceive() && !pumping_) {
    Notify();
  }
  return {};
}

void UdpSocket::StopReceive() {
  CheckThread();
  if (!receive_ && !receive_.IsInvoking()) {
    return;
  }
  receive_.Reset();
  stopping_receive_ = true;
  LogLifecycle("UDP stop receive");
  if (ReceivePending()) {
    PlatformCancelReceive();
  } else {
    receive_ready_ = false;
  }
}

void UdpSocket::Close() {
  BASE_CHECK(owner_ == std::this_thread::get_id());
  if (closing_ || closed_) {
    return;
  }
  closing_ = true;
  LogLifecycle("UDP close requested");
  receive_.Reset();
  retry_.Cancel();
  send_blocked_ = false;
  CloseNative();
  if (receive_once_ && !ReceivePending()) {
    receive_status_ = CancelledError("UDP socket closed");
    receive_ready_ = true;
  }
  Notify();
}

UdpSocket::UdpSocket(EventLoop& loop, const SocketOptions& options)
    : Socket(loop, options) {}

std::unique_ptr<UdpSocket::SendOperation> UdpSocket::AcquireSend() {
  return spare_sends_.Acquire();
}

Status UdpSocket::ValidateSendCapacity(size_t bytes) const {
  if (pending_batches_ >= options_.max_pending_send_batches ||
      bytes > options_.max_pending_send_bytes - pending_bytes_) {
    return ResourceExhaustedError("UDP send queue is full");
  }
  return {};
}

Status UdpSocket::Submit(std::span<const Datagram> packets,
                         SendBatchCallback&& callback,
                         SendOperation** token) {
  if (packets.size() == 1) {
    return SubmitSingle(packets.front(), std::move(callback), token, {});
  }
  CheckThread();
  auto status = ValidateOpen();
  if (!status.ok()) {
    return status;
  }
  if (!callback) {
    return InvalidArgumentError("empty send callback");
  }
  if (packets.size() > 1024) {
    return InvalidArgumentError("UDP batch exceeds 1024 packets");
  }
  size_t bytes = 0, buffer_count = 0;
  for (const auto& packet : packets) {
    status = ValidatePacket(packet, bytes);
    if (!status.ok()) {
      return status;
    }
    buffer_count += packet.buffers.size();
  }
  status = ValidateSendCapacity(bytes);
  if (!status.ok()) {
    return status;
  }
  auto operation = AcquireSend();
  operation->single = false;
  operation->batch.assign(packets.begin(), packets.end());
  operation->buffers.resize(buffer_count);
  size_t offset = 0;
  for (auto& packet : operation->batch) {
    const size_t count = packet.buffers.size();
    auto destination = std::span(operation->buffers).subspan(offset, count);
    if (count == 1) {
      destination[0] = packet.buffers[0];
    } else {
      std::copy(packet.buffers.begin(), packet.buffers.end(),
                destination.begin());
    }
    packet.buffers = destination;
    offset += count;
  }
  operation->result.packets.resize(packets.size());
  operation->callback.emplace<SendBatchCallback>(std::move(callback));
  operation->bytes = bytes;
  EnqueueSend(std::move(operation), token);
  return {};
}

Status UdpSocket::SubmitSingle(const Datagram& packet,
                               SendBatchCallback&& callback,
                               SendOperation** token,
                               SendCallback&& single_callback) {
  CheckThread();
  auto status = ValidateOpen();
  if (!status.ok()) {
    return status;
  }
  if (!callback && !single_callback) {
    return InvalidArgumentError("empty send callback");
  }
  size_t bytes = 0;
  status = ValidatePacket(packet, bytes);
  if (!status.ok()) {
    return status;
  }
  status = ValidateSendCapacity(bytes);
  if (!status.ok()) {
    return status;
  }
  auto operation = AcquireSend();
  operation->single = true;
  if (single_callback) {
    operation->callback.emplace<SendCallback>(std::move(single_callback));
  } else {
    operation->callback.emplace<SendBatchCallback>(std::move(callback));
  }
  operation->bytes = bytes;
  // A synchronous completion needs only a result, not retained descriptors or
  // a pending-queue round trip. Allocate/register callback storage before I/O;
  // payload ownership and deferred delivery remain identical to queued sends.
  if (!capabilities_.native_completion && !sends_ && !send_blocked_) {
    const auto result = TrySend(packet);
    if (result.kind == IoResult::kComplete) {
      CompleteSend(*operation, 1, result.error, result.bytes);
      if (!result.error) {
        retry_ms_ = 1;
      }
      EnqueueSend(std::move(operation), token, true);
      return {};
    }
    BASE_DCHECK_EQ(result.kind, IoResult::kBlocked);
    BlockSend(result.error);
  }
  operation->packet = packet;
  if (packet.buffers.size() <= operation->inline_buffers.size()) {
    std::copy(packet.buffers.begin(), packet.buffers.end(),
              operation->inline_buffers.begin());
    operation->packet.buffers =
        std::span(operation->inline_buffers).first(packet.buffers.size());
  } else {
    operation->buffers.assign(packet.buffers.begin(), packet.buffers.end());
    operation->packet.buffers = operation->buffers;
  }
  EnqueueSend(std::move(operation), token);
  return {};
}

Status UdpSocket::ValidatePacket(const Datagram& packet, size_t& bytes) const {
  if (packet.peer.host().family() != options_.address_family ||
      packet.buffers.size() > 64 ||
      (packet.source_address &&
       packet.source_address->family() != options_.address_family) ||
      (packet.peer.scope_id() && packet.interface_index &&
       packet.peer.scope_id() != *packet.interface_index)) {
    return InvalidArgumentError(
        "invalid UDP destination, source or buffer count");
  }
  size_t length = 0;
  for (auto buffer : packet.buffers) {
    if (buffer.size() > 65535 - length) {
      return OutOfRangeError("UDP payload exceeds fixed datagram limit");
    }
    length += buffer.size();
  }
  bytes += length;
  return {};
}

void UdpSocket::EnqueueSend(std::unique_ptr<SendOperation> operation,
                            SendOperation** token,
                            bool completed) {
  if (token) {
    *token = operation.get();
  }
  ++pending_batches_;
  pending_bytes_ += operation->bytes;
  if (completed) {
    completed_.Push(std::move(operation));
  } else {
    sends_.Push(std::move(operation));
    // Initiate I/O on this owner thread immediately, but defer user callbacks.
    // An outstanding native send schedules its own completion notification.
    DriveSend();
  }
  if (!pumping_ && (completed_ || !SendPending())) {
    Notify();
  }
}

bool UdpSocket::CancelSend(SendOperation* operation) {
  CheckThread();
  operation->cancelled = true;
  if (operation == sends_.front() && SendPending()) {
    PlatformCancelSend();
  }
  Notify();
  return false;  // The completion owns cancellation confirmation.
}

Status UdpSocket::ReceiveOnce(ReceiveCompletion callback) {
  CheckThread();
  auto status = ValidateOpen();
  if (!status.ok()) {
    return status;
  }
  if (WantsReceive() || ReceivePending() || receive_ready_ ||
      receive_.IsInvoking()) {
    return FailedPreconditionError("UDP receiver already active");
  }
  storage_.Clear();
  stopping_receive_ = false;
  receive_once_ = std::move(callback);
  if (PrepareReceive() && !pumping_) {
    Notify();
  }
  return {};
}

bool UdpSocket::CancelReceive() {
  CheckThread();
  if (receive_ready_) {
    Notify();
    return false;
  }
  if (ReceivePending()) {
    PlatformCancelReceive();
    return false;
  }
  receive_once_.Reset();
  return true;
}

void UdpSocket::Notify() {
  if (!pump_task_.IsPending()) {
    pump_task_ = loop_.PostTask([this] { Pump(); });
    BASE_DCHECK(pump_task_.IsValid());
  }
}

void UdpSocket::Pump() {
  BASE_DCHECK_EQ(owner_, std::this_thread::get_id());
  if (pumping_) {
    return;
  }
  pumping_ = true;
  ++dispatch_depth_;
  try {
    size_t send_budget = kMaxSendCompletionsPerPump;
    DriveSend();
    DispatchSends(send_budget);
    DriveReceive(send_budget);
  } catch (...) {
    // A user callback must not strand native I/O by unwinding the EventLoop
    // before close can drain it. Report the callback failure at WaitClosed.
    close_status_ = InternalError("UDP callback threw an exception");
    Close();
  }
  --dispatch_depth_;
  pumping_ = false;
  // Continue on another turn when the shared completion budget is exhausted
  // or a receive remains ready. Never strand work submitted by a callback.
  if (completed_ || receive_ready_) {
    Notify();
  }
  if (closing_) {
    FinishClose();
  }
}

void UdpSocket::DriveSend() {
  size_t budget = kMaxDatagramsPerDriveSend;
  while (sends_ && !SendPending() && !send_blocked_ && budget) {
    --budget;
    auto& operation = *sends_.front();
    if (operation.cursor == operation.Packets().size()) {
      completed_.Push(sends_.Pop());
      continue;
    }
    if (closing_ || operation.cancelled) {
      auto& result = operation.Result(operation.cursor++);
      result.status = CancelledError("UDP send cancelled");
      if (operation.result.status.ok()) {
        operation.result.status = result.status;
      }
      continue;
    }
    const auto remaining = operation.Packets().subspan(operation.cursor);
    size_t count = 1;
    const auto result =
        remaining.size() > 1 && (capabilities_.native_batch_send ||
                                 capabilities_.send_segmentation)
            ? TrySendBatch(
                  remaining.first(std::min(remaining.size(), budget + 1)),
                  count)
            : TrySend(remaining[0]);
    if (result.kind == IoResult::kPending) {
      operation.inflight_count = count;
      break;
    }
    if (result.kind == IoResult::kBlocked) {
      BlockSend(result.error);
      break;
    }
    BASE_DCHECK(count > 0 && count <= budget + 1);
    budget -= count - 1;
    CompleteSend(operation, count, result.error, result.bytes);
    if (!result.error) {
      retry_ms_ = 1;
    }
  }
  if (sends_ && !SendPending() && !send_blocked_) {
    Notify();
  }
}

void UdpSocket::DriveReceive(size_t& send_budget) {
  for (size_t i = 0; i < options_.receive_budget; ++i) {
    // A resumed coroutine may immediately register another already-ready read.
    // Consume it within the same bounded dispatch instead of posting a task for
    // every datagram. Accepted operations still never complete inside
    // initiation.
    if (!receive_ready_) {
      if (closing_ || !WantsReceive() || ReceivePending() ||
          !PrepareReceive()) {
        return;
      }
    }
    const bool failed = !receive_status_.ok();
    DeliverReceive();
    // Receive callbacks have returned, so sends submitted by them can now
    // complete without an extra EventLoop task. Keep the receive budget and
    // shared send budget to bound reentrant send/receive chains.
    if (completed_) {
      DispatchSends(send_budget);
    }
    // Error readiness is not a license to spin on a permanently failing fd.
    if (failed) {
      return;
    }
  }
  if (!closing_ && WantsReceive() && !ReceivePending()) {
    Notify();
  }
}

bool UdpSocket::PrepareReceive() {
  if (receive_blocked_) {
    return false;
  }
  storage_.Clear();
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
  receive_status_ = DecodeReceive(result.error, result.bytes);
  receive_ready_ = true;
  return true;
}

void UdpSocket::DeliverReceive() {
  receive_ready_ = false;
  if (receive_once_) {
    auto callback = std::move(receive_once_);
    if (receive_status_.ok()) {
      callback(storage_.View());
    } else {
      callback(std::move(receive_status_));
    }
  } else if (receive_) {
    if (receive_status_.ok()) {
      receive_.Invoke(storage_.View());
    } else {
      receive_.InvokeError(std::move(receive_status_));
    }
  }
}

void UdpSocket::ReceiveCompleted(int error, size_t bytes) {
  if (stopping_receive_ && !receive_once_) {
    receive_ready_ = false;
    return;
  }
  receive_status_ = closing_ ? CancelledError("UDP socket closed")
                             : DecodeReceive(error, bytes);
  receive_ready_ = true;
}

void UdpSocket::SendCompleted(int error, size_t bytes) {
  BASE_DCHECK(sends_ &&
              sends_.front()->cursor < sends_.front()->Packets().size());
  if (sends_.front()->inflight_count > 1 && UnsupportedSegmentation(error) &&
      options_.send_segmentation == SocketFeature::kAuto) {
    capabilities_.send_segmentation = false;
  } else {
    CompleteSend(*sends_.front(), sends_.front()->inflight_count, error, bytes);
  }
}

void UdpSocket::CompleteSend(SendOperation& operation,
                             size_t count,
                             int error,
                             size_t bytes) {
  for (size_t i = 0; i < count; ++i) {
    auto& sent = operation.Result(operation.cursor);
    sent.native_error = error;
    sent.bytes = 0;
    if (!error) {
      if (count == 1) {
        sent.bytes = bytes;
      } else {
        for (auto buffer : operation.Packets()[operation.cursor].buffers) {
          sent.bytes += buffer.size();
        }
      }
    }
    ++operation.cursor;
    sent.status = SocketError(error, "UDP send");
    if (operation.result.status.ok() && !sent.status.ok()) {
      operation.result.status = sent.status;
    }
  }
}

void UdpSocket::DispatchSends(size_t& send_budget) {
  while (completed_ && send_budget) {
    --send_budget;
    auto done = completed_.Pop();
    --pending_batches_;
    pending_bytes_ -= done->bytes;
    // Move only the active callback/result. Moving the variant and both result
    // shapes adds work to every single send even though the batch result is
    // idle.
    auto dispatch = [&](auto& stored_callback, auto& stored_result) {
      auto callback = std::move(stored_callback);
      auto result = std::move(stored_result);
      // Recycle before user code may submit again. A burst of deferred
      // callbacks needs more than one reusable node; bound both count and
      // retained vectors.
      if (!spare_sends_.full() && done->batch.capacity() <= 16 &&
          done->buffers.capacity() <= 64) {
        done->next = nullptr;
        // Only buffers owns an active payload view. Address/option values carry
        // no resources and are overwritten on reuse; avoid resetting them
        // twice.
        done->packet.buffers = {};
        done->batch.clear();
        done->buffers.clear();
        done->single_result = {};
        done->result = {};
        done->cursor = 0;
        done->inflight_count = 1;
        done->bytes = 0;
        done->cancelled = false;
        spare_sends_.Recycle(std::move(done));
      } else {
        done.reset();
      }
      callback(std::move(result));
    };
    if (auto* completion = std::get_if<SendCallback>(&done->callback)) {
      dispatch(*completion, done->single_result);
    } else {
      if (done->single) {
        // A one-entry SendBatch still returns a vector. Single callback and
        // coroutine sends instead use the inline DatagramSendResult above.
        done->result.packets.push_back(std::move(done->single_result));
      }
      dispatch(std::get<SendBatchCallback>(done->callback), done->result);
    }
  }
}

void UdpSocket::FinishClose() {
  if (closed_ || dispatch_depth_ || NativePending() || sends_ || completed_ ||
      receive_once_) {
    return;
  }
  pump_task_.Cancel();
  CompleteClose();
}

void UdpSocket::BlockSend(int error) {
  send_blocked_ = true;
  if (TransientSendError(error) || capabilities_.native_completion) {
    RetrySend();
  } else {
#if BASE_UDP_DEFER_WRITABLE
    if (auto* epoll = dynamic_cast<EpollEventLoop*>(&loop_)) {
      // MOD also reports readiness that returned between EAGAIN and arming.
      if (!epoll->SetUdpWriteInterest(fd_, true).ok()) {
        RetrySend();
      }
      return;
    }
#endif
    if (registered_ && !loop_.SupportsEdgeTriggered()) {
      [[maybe_unused]] const auto status =
          loop_.RearmSocket(fd_, kSocketEventWritable);
      BASE_DCHECK(status.ok());
    }
  }
}

void UdpSocket::RetrySend() {
  if (retry_.IsPending()) {
    return;
  }
  retry_ = loop_.PostDelayedTask(
      [this] {
        send_blocked_ = false;
        Notify();
      },
      TimeDelta::FromMilliseconds(retry_ms_));
  BASE_DCHECK(retry_.IsValid());
  retry_ms_ = std::min(32u, retry_ms_ * 2);
}

void UdpSocket::OnSocketEvent(EventLoop*, SocketFd, SocketEventMask events) {
  if (events & kSocketEventReadable) {
    receive_blocked_ = false;
  }
  if (events & kSocketEventWritable) {
#if BASE_UDP_DEFER_WRITABLE
    if (send_blocked_) {
      if (auto* epoll = dynamic_cast<EpollEventLoop*>(&loop_)) {
        (void)epoll->SetUdpWriteInterest(fd_, false);
      }
    }
#endif
    send_blocked_ = false;
  }
  Pump();
}

bool UdpSocket::WantsReceive() const {
  return bool(receive_) || bool(receive_once_);
}

Status UdpSocket::StoreReceive(size_t bytes,
                               const sockaddr* peer,
                               size_t peer_length,
                               PacketInfo info,
                               bool truncated,
                               bool control_truncated,
                               size_t segment_size,
                               std::optional<size_t> original_size,
                               ConstBuffer payload) {
  auto address = SocketAddress::FromNative(peer, peer_length);
  if (!address.ok()) {
    return address.status();
  }
  if (!payload.data()) {
    payload =
        std::span(receive_buffer_).first(options_.max_receive_packet_size);
  }
  bytes = std::min(bytes, payload.size());
  const size_t count =
      segment_size && bytes ? (bytes + segment_size - 1) / segment_size : 1;
  if (count > storage_.packets.size() - storage_.count ||
      (segment_size && (truncated || control_truncated))) {
    return DataLossError("invalid or truncated coalesced UDP message");
  }
  info.dispatch_time = storage_.count ? storage_.packets[0].info.dispatch_time
                                      : loop_.clock().Now();
  info.from_coalesced_receive = segment_size != 0;
  if (!info.local_address && local_.host().IsInitialized()) {
    const auto any =
        local_.host().IsIPv4() ? IpAddress::Any4() : IpAddress::Any6();
    if (!(local_.host() == any)) {
      info.local_address = local_;
    }
  }
  const size_t first = storage_.count;
  storage_.count += count;
  size_t offset = 0;
  for (size_t i = 0; i < count; ++i) {
    auto& packet = storage_.packets[first + i];
    const size_t length =
        segment_size ? std::min(segment_size, bytes - offset) : bytes;
    packet.payload = payload.subspan(offset, length);
    packet.peer = *address;
    packet.info = info;
    packet.payload_truncated = truncated;
    packet.control_truncated = control_truncated;
    packet.original_payload_size =
        truncated ? original_size : std::optional<size_t>(length);
    offset += length;
  }
  return {};
}

}  // namespace base

#include "base/examples/network/udp_server.h"

#include <cstring>

namespace base {
namespace examples {

UdpServer::UdpServer(Executor& executor)
    : SocketOwner(executor, "UDP server") {}

void UdpServer::Start(const SocketAddress& local, Done done) {
  Begin(std::move(done));
  OpenBound(local);
  LOGI("UDP server waiting for an echo request (callback)");
  CheckStatus(
      socket().StartReceive(
          [this](ReceiveBatch batch) {
            if (batch.size() != 1) {
              LOGE("UDP server expected one datagram, received {}",
                   batch.size());
            }
            BASE_CHECK(batch.size() == 1);
            const auto& packet = batch.packets()[0];
            LOGD("UDP server received {} bytes from {}:{}",
                 packet.payload.size(), packet.peer.host().ToString(),
                 packet.peer.port());
            const bool valid = !packet.payload_truncated &&
                               packet.payload.size() <= echo_.size();
            if (!valid) {
              LOGE(
                  "UDP server cannot echo datagram: bytes={}, "
                  "capacity={}, truncated={}",
                  packet.payload.size(), echo_.size(),
                  packet.payload_truncated);
            }
            BASE_CHECK(valid);
            if (!packet.payload.empty()) {
              std::memcpy(echo_.data(), packet.payload.data(),
                          packet.payload.size());
            }
            ConstBuffer payload(echo_.data(), packet.payload.size());
            CheckStatus(
                socket().Send({{&payload, 1}, packet.peer},
                              [this](DatagramSendResult sent) {
                                if (!sent.status.ok()) {
                                  Stop(std::move(sent.status), "send echo");
                                  return;
                                }
                                LOGD("UDP server echoed {} bytes", sent.bytes);
                                LOGI("UDP server echo exchange completed");
                                Stop();
                              }),
                "submit echo");
            socket().StopReceive();
          },
          [this](Status error) { Stop(std::move(error), "receive"); }),
      "start receive");
}

SocketAddress UdpServer::address() const {
  auto local = sockets_[0]->LocalAddress();
  CheckStatus(local.status(), "query local address");
  return *local;
}

#if BASE_ENABLE_COROUTINES
coro::Task<void> UdpServer::Run(const SocketAddress& local,
                                std::function<void(SocketAddress)> ready) {
  Begin();
  co_await coro::try_([&]() -> coro::Task<void> {
    OpenBound(local);
    if (ready) {
      ready(address());
    }
    LOGI("UDP server waiting for an echo request (coroutine)");
    auto received = co_await socket().async_receive_batch();
    CheckStatus(received.status(), "receive");
    if (received->size() != 1) {
      LOGE("UDP server expected one datagram, received {}", received->size());
    }
    BASE_CHECK(received->size() == 1);
    const auto& packet = received->packets()[0];
    LOGD("UDP server received {} bytes from {}:{}", packet.payload.size(),
         packet.peer.host().ToString(), packet.peer.port());
    if (packet.payload_truncated) {
      LOGE("UDP server cannot echo truncated datagram: bytes={}",
           packet.payload.size());
    }
    BASE_CHECK(!packet.payload_truncated);
    ConstBuffer payload = packet.payload;
    // One-shot view survives the send; do not start the next receive early.
    auto sent = co_await socket().async_send({{&payload, 1}, packet.peer});
    CheckStatus(sent.status, "send");
    LOGD("UDP server echoed {} bytes", sent.bytes);
    LOGI("UDP server echo exchange completed");
  }).finally([&]() -> coro::Task<void> { co_await async_close(); });
}
#endif

void UdpServer::OpenBound(const SocketAddress& local) {
  Open();
  CheckStatus(socket().Bind(local), "bind");
  LOGI("UDP server listening on {}:{}", address().host().ToString(),
       address().port());
}

}  // namespace examples
}  // namespace base

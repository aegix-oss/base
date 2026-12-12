#include "base/examples/network/udp_client.h"

#include <cstring>

namespace base {
namespace examples {

UdpClient::UdpClient(Executor& executor)
    : SocketOwner(executor, "UDP client") {}

void UdpClient::Start(const SocketAddress& server, Done done) {
  Begin(std::move(done));
  OpenBound();
  LOGI("UDP client starting echo exchange with {}:{} (callback)",
       server.host().ToString(), server.port());
  LOGD("UDP client sending {} bytes to {}:{} (callback)", bytes_.size(),
       server.host().ToString(), server.port());
  CheckStatus(
      socket().StartReceive(
          [this](ReceiveBatch batch) {
            if (batch.size() != 1) {
              LOGE("UDP client expected one reply, received {}", batch.size());
            }
            BASE_CHECK(batch.size() == 1);
            const auto reply = batch.packets()[0].payload;
            LOGD("UDP client received {} bytes", reply.size());
            const bool valid =
                !batch.packets()[0].payload_truncated &&
                reply.size() == bytes_.size() &&
                !std::memcmp(reply.data(), bytes_.data(), bytes_.size());
            if (!valid) {
              LOGE(
                  "UDP client invalid echo reply: bytes={}, "
                  "expected={}, truncated={}",
                  reply.size(), bytes_.size(),
                  batch.packets()[0].payload_truncated);
            }
            BASE_CHECK(valid);
            socket().StopReceive();
            Complete();
          },
          [this](Status error) { Stop(std::move(error), "receive"); }),
      "start receive");
  ConstBuffer payload(bytes_);
  CheckStatus(socket().Send({{&payload, 1}, server},
                            [this](DatagramSendResult sent) {
                              if (!sent.status.ok()) {
                                Stop(std::move(sent.status), "send");
                                return;
                              }
                              LOGD("UDP client sent {} bytes", sent.bytes);
                              Complete();
                            }),
              "submit send");
}

#if BASE_ENABLE_COROUTINES
coro::Task<void> UdpClient::Run(const SocketAddress& server) {
  Begin();
  co_await coro::try_([&]() -> coro::Task<void> {
    OpenBound();
    LOGI("UDP client starting echo exchange with {}:{} (coroutine)",
         server.host().ToString(), server.port());
    ConstBuffer payload(bytes_);
    LOGD("UDP client sending {} bytes to {}:{} (coroutine)", payload.size(),
         server.host().ToString(), server.port());
    auto sent = co_await socket().async_send({{&payload, 1}, server});
    CheckStatus(sent.status, "send");
    LOGD("UDP client sent {} bytes", sent.bytes);
    auto received = co_await socket().async_receive_batch();
    CheckStatus(received.status(), "receive");
    if (received->size() != 1) {
      LOGE("UDP client expected one reply, received {}", received->size());
    }
    BASE_CHECK(received->size() == 1);
    const auto reply = received->packets()[0].payload;
    LOGD("UDP client received {} bytes", reply.size());
    const bool valid = !received->packets()[0].payload_truncated &&
                       reply.size() == bytes_.size() &&
                       !std::memcmp(reply.data(), bytes_.data(), bytes_.size());
    if (!valid) {
      LOGE("UDP client invalid echo reply: bytes={}, expected={}, truncated={}",
           reply.size(), bytes_.size(),
           received->packets()[0].payload_truncated);
    }
    BASE_CHECK(valid);
    LOGI("UDP client echo exchange completed");
  }).finally([&]() -> coro::Task<void> { co_await async_close(); });
}
#endif

void UdpClient::OpenBound() {
  Open();
  IpAddress host;
  BASE_CHECK(host.FromString("127.0.0.1"));
  CheckStatus(socket().Bind({host, 0}), "bind");
  auto local = socket().LocalAddress();
  CheckStatus(local.status(), "query local address");
  LOGI("UDP client bound to {}:{}", local->host().ToString(), local->port());
}

void UdpClient::Complete() {
  if (++completed_ == 2) {
    LOGI("UDP client echo exchange completed");
    Stop();
  }
}

}  // namespace examples
}  // namespace base

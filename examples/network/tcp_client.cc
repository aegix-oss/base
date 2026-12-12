#include "base/examples/network/tcp_client.h"

namespace base {
namespace examples {

TcpClient::TcpClient(Executor& executor)
    : SocketOwner(executor, "TCP client") {}

void TcpClient::Start(const SocketAddress& server, Done done) {
  Begin(std::move(done));
  Open();
  outbound_ = ExampleMessages();
  LOGI("TCP client connecting to {}:{} (callback)", server.host().ToString(),
       server.port());
  BASE_CHECK(socket()
                 .Connect(server,
                          [this](Status status) {
                            if (!status.ok()) {
                              Stop(std::move(status));
                              return;
                            }
                            LOGI("TCP client connected");
                            SendNext();
                            ReceiveNext();
                          })
                 .ok());
}

void TcpClient::SendNext() {
  const size_t count = sent_ < 6 ? 2 : outbound_.size() - sent_;
  LOGD("TCP client send offset={} bytes={}", sent_, count);
  BASE_CHECK(socket()
                 .Send(ConstBuffer(outbound_).subspan(sent_, count),
                       [this](SocketTransferResult result) {
                         if (!result.status.ok()) {
                           Stop(std::move(result.status));
                           return;
                         }
                         sent_ += result.bytes;
                         LOGD("TCP client sent {} bytes; total={}",
                              result.bytes, sent_);
                         if (sent_ == outbound_.size()) {
                           BASE_CHECK(socket().ShutdownWrite().ok());
                           LOGI("TCP client write half closed");
                         } else {
                           SendNext();
                         }
                       })
                 .ok());
}

void TcpClient::ReceiveNext() {
  BASE_CHECK(
      socket()
          .Receive([this](TcpSocket::ReceiveResult received) {
            if (!received.ok()) {
              Stop(received.status());
              return;
            }
            if (received->empty()) {
              LOGI("TCP client EOF; complete messages={}", messages_);
              BASE_CHECK(frames_.Finish().ok() && messages_ == 3);
              Stop();
              return;
            }
            LOGD("TCP client received {} stream bytes", received->size());
            BASE_CHECK(frames_
                           .Feed(*received,
                                 [this](ConstBuffer message) {
                                   LOGD(
                                       "TCP client decoded message={} bytes={}",
                                       messages_, message.size());
                                   CheckExampleMessage(messages_++, message);
                                 })
                           .ok());
            ReceiveNext();
          })
          .ok());
}

#if BASE_ENABLE_COROUTINES
coro::Task<void> TcpClient::Run(const SocketAddress& server) {
  Begin();
  co_await coro::try_([&]() -> coro::Task<void> {
    Open();
    LOGI("TCP client connecting to {}:{} (coroutine)", server.host().ToString(),
         server.port());
    const auto connected = co_await socket().async_connect(server);
    CheckStatus(connected, "connect");
    LOGI("TCP client connected");
    outbound_ = ExampleMessages();
    while (sent_ < outbound_.size()) {
      const size_t count = sent_ < 6 ? 2 : outbound_.size() - sent_;
      auto sent = co_await socket().async_send(
          ConstBuffer(outbound_).subspan(sent_, count));
      CheckStatus(sent.status, "send");
      BASE_CHECK(sent.bytes == count);
      sent_ += count;
      LOGD("TCP client sent {} bytes; total={}", sent.bytes, sent_);
    }
    BASE_CHECK(socket().ShutdownWrite().ok());
    LOGI("TCP client write half closed");
    for (;;) {
      auto received = co_await socket().async_receive();
      CheckStatus(received.status(), "receive");
      if (received->empty()) {
        LOGI("TCP client EOF; complete messages={}", messages_);
        break;
      }
      LOGD("TCP client received {} stream bytes", received->size());
      BASE_CHECK(frames_
                     .Feed(*received,
                           [this](ConstBuffer message) {
                             LOGD("TCP client decoded message={} bytes={}",
                                  messages_, message.size());
                             CheckExampleMessage(messages_++, message);
                           })
                     .ok());
    }
    BASE_CHECK(frames_.Finish().ok() && messages_ == 3);
  }).finally([&]() -> coro::Task<void> { co_await async_close(); });
}
#endif

}  // namespace examples
}  // namespace base

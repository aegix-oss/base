#include "base/examples/network/tcp_server.h"

namespace base {
namespace examples {

TcpServer::TcpServer(Executor& executor)
    : SocketOwner(executor, "TCP server") {}

void TcpServer::Start(const SocketAddress& local, Done done) {
  Begin(std::move(done));
  OpenListener(local);
  BASE_CHECK(sockets_[1]
                 ->Accept([this](TcpSocket::AcceptResult accepted) {
                   if (!accepted.ok()) {
                     Stop(accepted.status());
                     return;
                   }
                   sockets_[0] = std::move(*accepted);
                   LOGI("TCP server accepted connection (callback)");
                   ReceiveNext();
                 })
                 .ok());
}

SocketAddress TcpServer::address() const {
  auto local = sockets_[1]->LocalAddress();
  BASE_CHECK(local.ok());
  return *local;
}

#if BASE_ENABLE_COROUTINES
coro::Task<void> TcpServer::Run(SocketAddress local,
                                std::function<void(SocketAddress)> ready) {
  Begin();
  co_await coro::try_([&]() -> coro::Task<void> {
    OpenListener(local);
    if (ready) {
      ready(address());
    }
    auto accepted = co_await sockets_[1]->async_accept();
    CheckStatus(accepted.status(), "accept");
    sockets_[0] = std::move(*accepted);
    LOGI("TCP server accepted connection (coroutine)");
    for (;;) {
      auto received = co_await socket().async_receive();
      CheckStatus(received.status(), "receive");
      if (received->empty()) {
        LOGI("TCP server received EOF");
        break;
      }
      LOGD("TCP server received {} stream bytes", received->size());
      BASE_CHECK(frames_
                     .Feed(*received,
                           [](ConstBuffer message) {
                             LOGD("TCP server decoded message bytes={}",
                                  message.size());
                           })
                     .ok());
      auto sent = co_await socket().async_send(*received);
      CheckStatus(sent.status, "send");
      BASE_CHECK(sent.bytes == received->size());
      LOGD("TCP server echoed {} bytes", sent.bytes);
    }
    BASE_CHECK(frames_.Finish().ok());
    BASE_CHECK(socket().ShutdownWrite().ok());
  }).finally([&]() -> coro::Task<void> { co_await async_close(); });
}
#endif

void TcpServer::OpenListener(const SocketAddress& local) {
  Open(1);
  BASE_CHECK(sockets_[1]->Bind(local).ok());
  BASE_CHECK(sockets_[1]->Listen().ok());
  LOGI("TCP server listening on {}:{}", address().host().ToString(),
       address().port());
}

void TcpServer::ReceiveNext() {
  BASE_CHECK(
      socket()
          .Receive([this](TcpSocket::ReceiveResult received) {
            if (!received.ok()) {
              Stop(received.status());
              return;
            }
            if (received->empty()) {
              LOGI("TCP server received EOF");
              BASE_CHECK(frames_.Finish().ok());
              BASE_CHECK(socket().ShutdownWrite().ok());
              Stop();
              return;
            }
            LOGD("TCP server received {} stream bytes", received->size());
            BASE_CHECK(frames_
                           .Feed(*received,
                                 [](ConstBuffer message) {
                                   LOGD("TCP server decoded message bytes={}",
                                        message.size());
                                 })
                           .ok());
            // One-shot views survive until the next Receive: no echo
            // payload copy.
            BASE_CHECK(socket()
                           .Send(*received,
                                 [this](SocketTransferResult result) {
                                   if (!result.status.ok()) {
                                     Stop(std::move(result.status));
                                     return;
                                   }
                                   LOGD("TCP server echoed {} bytes",
                                        result.bytes);
                                   ReceiveNext();
                                 })
                           .ok());
          })
          .ok());
}

}  // namespace examples
}  // namespace base

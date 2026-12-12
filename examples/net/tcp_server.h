#ifndef BASE_EXAMPLES_NET_TCP_SERVER_H_
#define BASE_EXAMPLES_NET_TCP_SERVER_H_

#include "base/examples/net/message_framer.h"
#include "base/examples/net/socket_owner.h"
#include "base/net/tcp_socket.h"

namespace base {
namespace examples {

// Finite demonstration server: listen, serve one connection, drain and stop.
class TcpServer : public SocketOwner<TcpSocket, 2> {
 public:
  explicit TcpServer(Executor& executor);
  void Start(const SocketAddress& local, Done done);
  SocketAddress address() const;
#if BASE_ENABLE_COROUTINES
  // Announce the bound port before accepting. Cancellation drains both sockets.
  coro::Task<void> Run(SocketAddress local,
                         std::function<void(SocketAddress)> ready = {});
#endif

 private:
  void OpenListener(const SocketAddress& local);
  // Validate protocol framing, echo borrowed bytes, and rearm after send
  // retires.
  void ReceiveNext();
  MessageFramer frames_;
};

}  // namespace examples
}  // namespace base

#endif  // BASE_EXAMPLES_NET_TCP_SERVER_H_

#ifndef BASE_EXAMPLES_NETWORK_TCP_CLIENT_H_
#define BASE_EXAMPLES_NETWORK_TCP_CLIENT_H_

#include "base/examples/network/message_framer.h"
#include "base/examples/network/socket_owner.h"
#include "base/network/tcp_socket.h"

namespace base {
namespace examples {

// One connection, three length-prefixed messages, then FIN. Server is external.
class TcpClient : public SocketOwner<TcpSocket> {
 public:
  explicit TcpClient(Executor& executor);
  void Start(const SocketAddress& server, Done done);
#if BASE_ENABLE_COROUTINES
  coro::Task<void> Run(const SocketAddress& server);
#endif

 private:
  // Split the first header/body, then send the remaining frames in one range.
  void SendNext();
  // Feed arbitrary stream chunks into the protocol decoder until clean EOF.
  void ReceiveNext();
  std::vector<std::byte> outbound_;
  size_t sent_ = 0;
  size_t messages_ = 0;
  MessageFramer frames_;
};

}  // namespace examples
}  // namespace base

#endif  // BASE_EXAMPLES_NETWORK_TCP_CLIENT_H_

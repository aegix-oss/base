#ifndef BASE_EXAMPLES_NETWORK_UDP_SERVER_H_
#define BASE_EXAMPLES_NETWORK_UDP_SERVER_H_

#include "base/examples/network/socket_owner.h"
#include "base/network/udp_socket.h"

namespace base {
namespace examples {

// Finite echo server: one datagram, independent of the client implementation.
class UdpServer : public SocketOwner<UdpSocket> {
 public:
  explicit UdpServer(Executor& executor);
  void Start(const SocketAddress& local, Done done);
  SocketAddress address() const;
#if BASE_ENABLE_COROUTINES
  coro::Task<void> Run(const SocketAddress& local,
                       std::function<void(SocketAddress)> ready = {});
#endif

 private:
  void OpenBound(const SocketAddress& local);
  // Callback views expire on return; retain echo bytes until Send completes.
  std::array<std::byte, 65535> echo_;
};

}  // namespace examples
}  // namespace base

#endif  // BASE_EXAMPLES_NETWORK_UDP_SERVER_H_

#ifndef BASE_EXAMPLES_NETWORK_UDP_CLIENT_H_
#define BASE_EXAMPLES_NETWORK_UDP_CLIENT_H_

#include "base/examples/network/socket_owner.h"
#include "base/network/udp_socket.h"

namespace base {
namespace examples {

class UdpClient : public SocketOwner<UdpSocket> {
 public:
  explicit UdpClient(Executor& executor);
  void Start(const SocketAddress& server, Done done);
#if BASE_ENABLE_COROUTINES
  coro::Task<void> Run(const SocketAddress& server);
#endif

 private:
  // Keep payload alive until asynchronous send retirement.
  void OpenBound();
  // Both the native send and reply must retire before callback shutdown.
  void Complete();
  std::array<std::byte, 4> bytes_{std::byte{'p'}, std::byte{'i'},
                                  std::byte{'n'}, std::byte{'g'}};
  size_t completed_ = 0;
};

}  // namespace examples
}  // namespace base

#endif  // BASE_EXAMPLES_NETWORK_UDP_CLIENT_H_

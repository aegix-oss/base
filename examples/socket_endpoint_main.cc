#include "base/examples/net/example_runner.h"
#if BASE_SOCKET_EXAMPLE_TCP
#include "base/examples/net/tcp_client.h"
#include "base/examples/net/tcp_server.h"
#else
#include "base/examples/net/udp_client.h"
#include "base/examples/net/udp_server.h"
#endif

int main(int argc, char** argv) {
#if BASE_SOCKET_EXAMPLE_TCP
  using Client = base::examples::TcpClient;
  using Server = base::examples::TcpServer;
#else
  using Client = base::examples::UdpClient;
  using Server = base::examples::UdpServer;
#endif
#if BASE_SOCKET_EXAMPLE_SERVER
  return base::examples::RunEndpoint<Server, true>(argc, argv);
#else
  return base::examples::RunEndpoint<Client, false>(argc, argv);
#endif
}

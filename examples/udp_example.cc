#include "base/examples/net/example_runner.h"
#include "base/examples/net/udp_client.h"
#include "base/examples/net/udp_server.h"

int main() {
  return base::examples::RunLocal<base::examples::UdpServer,
                                  base::examples::UdpClient>(
      BASE_UDP_EXAMPLE_COROUTINE);
}

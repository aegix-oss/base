#include "base/examples/network/example_runner.h"
#include "base/examples/network/udp_client.h"
#include "base/examples/network/udp_server.h"

int main() {
  return base::examples::RunLocal<base::examples::UdpServer,
                                  base::examples::UdpClient>(
      BASE_UDP_EXAMPLE_COROUTINE);
}

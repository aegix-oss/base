#include "base/examples/network/example_runner.h"
#include "base/examples/network/tcp_client.h"
#include "base/examples/network/tcp_server.h"

int main() {
  return base::examples::RunLocal<base::examples::TcpServer,
                                  base::examples::TcpClient>(
      BASE_TCP_EXAMPLE_COROUTINE);
}

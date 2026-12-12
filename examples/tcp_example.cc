#include "base/examples/net/example_runner.h"
#include "base/examples/net/tcp_client.h"
#include "base/examples/net/tcp_server.h"

int main() {
  return base::examples::RunLocal<base::examples::TcpServer,
                                  base::examples::TcpClient>(
      BASE_TCP_EXAMPLE_COROUTINE);
}

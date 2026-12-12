#ifndef BASE_EXAMPLES_NETWORK_EXAMPLE_RUNNER_H_
#define BASE_EXAMPLES_NETWORK_EXAMPLE_RUNNER_H_

#include <charconv>
#include <iostream>

#include "base/examples/console_logger.h"
#include "base/executor.h"
#include "base/network/socket_address.h"
#if BASE_ENABLE_COROUTINES
#include "base/coroutine/coroutine.h"
#endif

namespace base {
namespace examples {

inline SocketAddress Loopback(uint16_t port) {
  IpAddress host;
  BASE_CHECK(host.FromString("127.0.0.1"));
  return {host, port};
}

// Compatibility smoke-test runner; client/server source modules are
// independent.
template <class Server, class Client>
int RunLocal(bool coroutine) {
  InstallConsoleLogger(LogLevel::Debug);
  Executor executor;
  Server server(executor);
  Client client(executor);
  int completed = 0;
#if BASE_ENABLE_COROUTINES
  if (coroutine) {
    executor.Spawn([&]() -> coro::Task<void> {
      coro::Event ready;
      SocketAddress address;
      co_await coro::allOf(server.Run(Loopback(0),
                                      [&](SocketAddress local) {
                                        address = local;
                                        ready.trigger();
                                      }),
                           [&]() -> coro::Task<void> {
                             co_await ready;
                             co_await client.Run(address);
                           });
      executor.Stop();
    });
  } else
#endif
  {
    BASE_CHECK(!coroutine);
    executor.Post([&] {
      auto done = [&](Status status) {
        BASE_CHECK(status.ok());
        if (++completed == 2) {
          executor.Stop();
        }
      };
      server.Start(Loopback(0), done);
      client.Start(server.address(), done);
    });
  }
  executor.Start(true);
  return 0;
}

// Standalone process entry. Servers serve one connection/datagram and stop.
// Retry/timeout policies belong to applications, not the byte-stream socket.
template <class Endpoint, bool Server>
int RunEndpoint(int argc, char** argv) {
  int port = 9000;
  if (argc > 1) {
    const std::string_view text(argv[1]);
    auto result = std::from_chars(text.data(), text.data() + text.size(), port);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() ||
        port < (Server ? 0 : 1) || port > 65535) {
      return 2;
    }
  }
  const bool coroutine = argc > 2 && std::string_view(argv[2]) == "--coroutine";
  if (argc > 3 || (argc > 2 && !coroutine)) {
    return 2;
  }
#if !BASE_ENABLE_COROUTINES
  if (coroutine) {
    std::cerr << "Coroutine support is disabled\n";
    return 2;
  }
#endif
  InstallConsoleLogger(LogLevel::Debug);
  Executor executor;
  Endpoint endpoint(executor);
  const auto address = Loopback(static_cast<uint16_t>(port));
  int exit_code = 0;
#if BASE_ENABLE_COROUTINES
  if (coroutine) {
    executor.Spawn([&]() -> coro::Task<void> {
      if constexpr (Server) {
        co_await endpoint.Run(address, [](SocketAddress local) {
          std::cout << "LISTEN " << local.port() << std::endl;
        });
      } else {
        co_await endpoint.Run(address);
      }
      executor.Stop();
    });
  } else
#endif
  {
    executor.Post([&] {
      endpoint.Start(address, [&](Status status) {
        if (!status.ok()) {
          std::cerr << status << '\n';
          exit_code = 1;
        }
        executor.Stop();
      });
      if constexpr (Server) {
        std::cout << "LISTEN " << endpoint.address().port() << std::endl;
      }
    });
  }
  executor.Start(true);
  return exit_code;
}

}  // namespace examples
}  // namespace base

#endif  // BASE_EXAMPLES_NETWORK_EXAMPLE_RUNNER_H_

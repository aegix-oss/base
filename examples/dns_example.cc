#include <iostream>
#include <memory>
#include <string>

#include "base/executor.h"
#include "base/network/dns_resolver.h"

namespace {
int Print(const base::DnsResolver::Result& result) {
  if (!result.ok()) {
    std::cerr << result.status() << '\n';
    return 1;
  }
  for (const auto& address : *result) {
    std::cout << address.ToString() << '\n';
  }
  return 0;
}
}  // namespace

int main(int argc, char** argv) {
  const std::string host = argc > 1 ? argv[1] : "localhost";
  base::Executor executor;
  int exit_code = 0;
#if BASE_DNS_EXAMPLE_COROUTINE
  executor.Spawn([&]() -> base::coro::Task<void> {
    auto opened = base::DnsResolver::Open(executor);
    if (!opened.ok()) {
      std::cerr << opened.status() << '\n';
      exit_code = 1;
      executor.Stop();
      co_return;
    }
    auto resolver = std::move(*opened);
    co_await base::coro::try_([&]() -> base::coro::Task<void> {
      exit_code = Print(co_await resolver->async_resolve(host, 443));
    }).finally([&]() -> base::coro::Task<void> {
      auto status = co_await resolver->async_close();
      if (!status.ok()) {
        std::cerr << status << '\n';
        exit_code = 1;
      }
    });
    executor.Stop();
  });
#else
  // The resolver remains alive until its deferred close callback runs.
  std::unique_ptr<base::DnsResolver> resolver;
  executor.Post([&] {
    auto opened = base::DnsResolver::Open(executor);
    if (!opened.ok()) {
      std::cerr << opened.status() << '\n';
      exit_code = 1;
      executor.Stop();
      return;
    }
    resolver = std::move(*opened);
    // Register before submitting work; this callback may safely destroy it.
    const auto wait = resolver->WaitClosed([&](base::Status status) {
      if (!status.ok()) {
        std::cerr << status << '\n';
        exit_code = 1;
      }
      resolver.reset();
      executor.Stop();
    });
    BASE_CHECK(wait.ok());  // A fresh resolver has no other close waiter.
    auto request =
        resolver->Resolve(host, 443, [&](base::DnsResolver::Result result) {
          exit_code = Print(result);
          resolver->Close();
        });
    if (!request.ok()) {
      std::cerr << request.status() << '\n';
      exit_code = 1;
      resolver->Close();  // Rejected queries never invoke their callback.
    }
  });
#endif
  executor.Start(true);
  return exit_code;
}

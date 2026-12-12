#include "base/coroutine/dns_awaiter.h"

namespace base {

coro::DnsResolveAwaiter DnsResolver::async_resolve(std::string host,
                                                   uint16_t port,
                                                   int family) {
  return {*this, std::move(host), port, family};
}

coro::SocketCloseAwaiter<DnsResolver> DnsResolver::async_close() {
  return coro::SocketCloseAwaiter<DnsResolver>(*this);
}

namespace coro {

bool DnsResolveAwaiter::await_suspend(corral::Handle continuation) {
  auto submitted = resolver_.Resolve(
      std::move(host_), port_,
      [this](DnsResolver::Result result) {
        id_ = 0;
        Complete(std::move(result));
      },
      family_);
  if (!submitted.ok()) {
    result_ = submitted.status();
    return false;
  }
  id_ = *submitted;
  Register(continuation);
  return true;
}

bool DnsResolveAwaiter::await_cancel(corral::Handle) noexcept {
  if (!id_) {
    return true;
  }
  resolver_.Cancel(id_);
  return false;  // Resume only after the worker has retired this request.
}

}  // namespace coro
}  // namespace base

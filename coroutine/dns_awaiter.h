#ifndef BASE_COROUTINE_DNS_AWAITER_H_
#define BASE_COROUTINE_DNS_AWAITER_H_

#include "base/coroutine/socket_awaiter.h"
#include "base/network/dns_resolver.h"

namespace base::coro {

// Reuse the owner-thread completion/close machinery used by socket awaiters.
class DnsResolveAwaiter : public SocketAwaiter<DnsResolver::Result> {
 public:
  DnsResolveAwaiter(DnsResolver& resolver,
                    std::string host,
                    uint16_t port,
                    int family)
      : resolver_(resolver),
        host_(std::move(host)),
        port_(port),
        family_(family) {}
  DnsResolveAwaiter(DnsResolveAwaiter&&) noexcept = default;

  bool await_suspend(corral::Handle continuation);
  bool await_cancel(corral::Handle) noexcept;
  bool await_must_resume() const noexcept {
    return result_.ok() || !IsCancelled(result_.status());
  }

 private:
  DnsResolver& resolver_;
  std::string host_;
  uint16_t port_;
  int family_;
  DnsResolver::RequestId id_ = 0;
};

}  // namespace base::coro

#endif  // BASE_COROUTINE_DNS_AWAITER_H_

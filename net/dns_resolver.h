#ifndef BASE_NET_DNS_RESOLVER_H_
#define BASE_NET_DNS_RESOLVER_H_

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "base/net/socket_address.h"
#include "base/net/socket_callback.h"

namespace base {
class Executor;
class EventLoop;
namespace coro {
class DnsResolveAwaiter;
template <class T>
class SocketCloseAwaiter;
}  // namespace coro

// System name resolution, with callbacks delivered on the owning Executor.
// Each resolver has one worker for blocking getaddrinfo and a bounded queue.
// Queries use the system resolver/hosts configuration, not a custom DNS server.
// All public operations and destruction belong to the Executor's loop thread.
// Keep the Executor alive until Close + WaitClosed (or async_close) completes.
class DnsResolver final {
 public:
  using Result = StatusOr<std::vector<SocketAddress>>;
  using Callback = internal::SocketCallback<Result>;
  using CloseCallback = internal::SocketCallback<Status>;
  using RequestId = uint64_t;

  // Create on the running Executor's owner thread. max_pending includes active,
  // queued and completed-but-not-delivered queries. Zero is invalid.
  static StatusOr<std::unique_ptr<DnsResolver>> Open(Executor& executor,
                                                     size_t max_pending = 64);
  ~DnsResolver();
  DnsResolver(const DnsResolver&) = delete;
  DnsResolver& operator=(const DnsResolver&) = delete;

  // Return a nonzero request ID on admission; rejection invokes no callback.
  // Accepted callbacks run exactly once, always deferred, including numeric
  // IPs. Host and callback are owned until completion. Empty/embedded-NUL host,
  // zero port or a family other than AF_UNSPEC/AF_INET/AF_INET6 is invalid.
  // Results own their addresses, sorted IPv4 before IPv6, then by address
  // bytes, scope and port, with duplicates removed (not OS connection
  // preference order).
  StatusOr<RequestId> Resolve(std::string host,
                              uint16_t port,
                              Callback completion,
                              int family = AF_UNSPEC);

  // Mark one undelivered request cancelled, without affecting other requests.
  // Returns false for an unknown/already-delivered ID. The callback still runs
  // with Cancelled after the worker retires the request. Native getaddrinfo
  // cannot be interrupted portably; cancellation/Close may wait for its return.
  bool Cancel(RequestId id);

  // Reject new queries, cancel undelivered queries and stop the worker. Neither
  // call blocks on DNS. WaitClosed's callback may destroy this resolver. A
  // throwing query callback initiates Close; WaitClosed reports Internal.
  void Close();
  Status WaitClosed(CloseCallback completion);
  bool closed() const;

#if BASE_ENABLE_COROUTINES
  // Lazy factory; co_await submits through the same callback API. Cancellation
  // drains this query before destroying its awaiter. The resolver is borrowed.
  coro::DnsResolveAwaiter async_resolve(std::string host,
                                        uint16_t port,
                                        int family = AF_UNSPEC);
  // Cannot be abandoned by cancellation; use in coro::try_(...).finally(...).
  coro::SocketCloseAwaiter<DnsResolver> async_close();
#endif

 private:
  friend class DnsResolverTestPeer;
  using Lookup = Result (*)(const std::string&, uint16_t, int);
  static StatusOr<std::unique_ptr<DnsResolver>>
  OpenWithLookup(Executor&, size_t max_pending, Lookup);
  struct Request;
  DnsResolver(EventLoop&, size_t max_pending, Lookup);
  void CheckThread() const;
  void Work();
  void Complete(std::shared_ptr<Request>, Result);
  void NotifyClosed();
  void FinishClose();

 private:
  EventLoop& loop_;
  const size_t max_pending_;
  const Lookup lookup_;
  std::thread worker_;
  std::mutex mutex_;
  std::condition_variable ready_;
  std::deque<std::shared_ptr<Request>> queue_;  // Protected by mutex_.
  bool stopping_ = false;                       // Protected by mutex_.
  // Remaining state is owner-thread-only; Request has its own cancellation
  // flag.
  std::unordered_map<RequestId, std::shared_ptr<Request>> requests_;
  RequestId next_id_ = 1;
  CloseCallback close_callback_;
  Status close_status_;
  size_t dispatching_ = 0;
  bool closing_ = false;
  bool worker_stopped_ = false;
  bool closed_ = true;  // Remains true if startup fails.
#ifdef _WIN32
  bool winsock_started_ = false;
#endif
};
}  // namespace base

#if BASE_ENABLE_COROUTINES
#include "base/coroutine/dns_awaiter.h"
#endif

#endif  // BASE_NET_DNS_RESOLVER_H_

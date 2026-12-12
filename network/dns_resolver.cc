#include "base/network/dns_resolver.h"

#ifndef _WIN32
#include <netdb.h>
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>

#include "base/check.h"
#include "base/executor.h"

namespace base {
namespace {

DnsResolver::Result LookupSystem(const std::string& host,
                                 uint16_t port,
                                 int family) {
  addrinfo hints{};
  hints.ai_family = family;
  hints.ai_socktype = SOCK_DGRAM;
  hints.ai_protocol = IPPROTO_UDP;
  hints.ai_flags = AI_NUMERICSERV;
  addrinfo* raw = nullptr;
  const auto service = std::to_string(port);
  const int error = getaddrinfo(host.c_str(), service.c_str(), &hints, &raw);
  if (error) {
    // Keep the native code; Windows gai_strerror uses shared mutable storage.
    const int native_errno = errno;
    std::string message = "getaddrinfo failed (" + std::to_string(error) + ")";
#ifdef EAI_SYSTEM
    if (error == EAI_SYSTEM) {
      message += ", errno=" + std::to_string(native_errno);
    }
#else
    (void)native_errno;
#endif
    if (error == EAI_NONAME) {
      return NotFoundError(message);
    }
#ifdef EAI_NODATA
    if (error == EAI_NODATA) {
      return NotFoundError(message);
    }
#endif
    if (error == EAI_MEMORY) {
      return ResourceExhaustedError(message);
    }
    return UnavailableError(message);
  }
  const std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> entries(
      raw, freeaddrinfo);
  std::vector<SocketAddress> addresses;
  for (auto* entry = entries.get(); entry; entry = entry->ai_next) {
    if (entry->ai_family != AF_INET && entry->ai_family != AF_INET6) {
      continue;
    }
    auto address = SocketAddress::FromNative(entry->ai_addr, entry->ai_addrlen);
    if (!address.ok()) {
      return address.status();
    }
    addresses.push_back(std::move(*address));
  }
  return addresses;
}

bool AddressLess(const SocketAddress& a, const SocketAddress& b) {
  if (a.host().family() != b.host().family()) {
    return a.host().IsIPv4();
  }
  const int order =
      std::memcmp(a.host().data(), b.host().data(), a.host().IsIPv4() ? 4 : 16);
  if (order) {
    return order < 0;
  }
  if (a.scope_id() != b.scope_id()) {
    return a.scope_id() < b.scope_id();
  }
  return a.port() < b.port();
}

}  // namespace

struct DnsResolver::Request {
  RequestId id;
  std::string host;
  uint16_t port;
  int family;
  Callback callback;  // Accessed/destroyed only on the owner thread.
  std::atomic<bool> cancelled{false};
};

namespace {
template <class F>
void PostCompletion(EventLoop& loop, F&& callback) {
  auto task = loop.PostTask(std::forward<F>(callback));
  // Keep the loop alive until WaitClosed; Executor::Post rejects shutdown work.
  BASE_CHECK(task.IsValid());
  task.Detach();
}
}  // namespace

DnsResolver::DnsResolver(EventLoop& loop, size_t max_pending, Lookup lookup)
    : loop_(loop), max_pending_(max_pending), lookup_(lookup) {}

DnsResolver::~DnsResolver() {
  CheckThread();
  BASE_CHECK(closed_ && !worker_.joinable());
#ifdef _WIN32
  if (winsock_started_) {
    WSACleanup();
  }
#endif
}

void DnsResolver::CheckThread() const {
  BASE_CHECK(loop_.IsOnLoopThread());
}

StatusOr<std::unique_ptr<DnsResolver>> DnsResolver::Open(Executor& executor,
                                                         size_t max_pending) {
  return OpenWithLookup(executor, max_pending, LookupSystem);
}

StatusOr<std::unique_ptr<DnsResolver>> DnsResolver::OpenWithLookup(
    Executor& executor,
    size_t max_pending,
    Lookup lookup) {
  if (!max_pending) {
    return InvalidArgumentError("DNS max_pending must be positive");
  }
  auto resolver = std::unique_ptr<DnsResolver>(
      new DnsResolver(executor.event_loop(), max_pending, lookup));
  resolver->CheckThread();
#ifdef _WIN32
  WSADATA data{};
  const int error = WSAStartup(MAKEWORD(2, 2), &data);
  if (error) {
    return UnavailableError("WSAStartup failed (" + std::to_string(error) +
                            ")");
  }
  resolver->winsock_started_ = true;
#endif
  try {
    resolver->worker_ = std::thread([self = resolver.get()] { self->Work(); });
  } catch (const std::system_error& error) {
    return ResourceExhaustedError(error.what());
  }
  resolver->closed_ = false;
  return resolver;
}

StatusOr<DnsResolver::RequestId> DnsResolver::Resolve(std::string host,
                                                      uint16_t port,
                                                      Callback completion,
                                                      int family) {
  CheckThread();
  if (closing_ || closed_) {
    return FailedPreconditionError("DNS resolver is closing");
  }
  if (host.empty() || host.find('\0') != host.npos || !port || !completion ||
      (family != AF_UNSPEC && family != AF_INET && family != AF_INET6)) {
    return InvalidArgumentError("Invalid DNS query");
  }
  if (requests_.size() >= max_pending_ || !next_id_) {
    return ResourceExhaustedError("DNS request limit reached");
  }
  const auto id = next_id_++;
  auto request = std::make_shared<Request>();
  request->id = id;
  request->host = std::move(host);
  request->port = port;
  request->family = family;
  request->callback = std::move(completion);
  requests_.emplace(id, request);
  try {
    std::lock_guard lock(mutex_);
    queue_.push_back(std::move(request));
  } catch (...) {
    requests_.erase(id);
    throw;
  }
  ready_.notify_one();
  return id;
}

bool DnsResolver::Cancel(RequestId id) {
  CheckThread();
  const auto found = requests_.find(id);
  if (found == requests_.end()) {
    return false;
  }
  found->second->cancelled.store(true);
  return true;
}

void DnsResolver::Work() {
  for (;;) {
    std::shared_ptr<Request> request;
    {
      std::unique_lock lock(mutex_);
      ready_.wait(lock, [&] { return stopping_ || !queue_.empty(); });
      if (queue_.empty()) {
        break;
      }
      request = std::move(queue_.front());
      queue_.pop_front();
    }
    Result result = CancelledError("DNS query cancelled");
    if (!request->cancelled.load()) {
      try {
        result = lookup_(request->host, request->port, request->family);
        if (result.ok()) {
          auto& addresses = *result;
          std::sort(addresses.begin(), addresses.end(), AddressLess);
          addresses.erase(std::unique(addresses.begin(), addresses.end()),
                          addresses.end());
          if (addresses.empty()) {
            result = NotFoundError("DNS query returned no addresses");
          }
        }
      } catch (const std::bad_alloc&) {
        result = ResourceExhaustedError("DNS result allocation failed");
      } catch (...) {
        result = InternalError("DNS lookup threw an exception");
      }
    }
    PostCompletion(loop_, [this, request = std::move(request),
                           result = std::move(result)]() mutable {
      Complete(std::move(request), std::move(result));
    });
  }
  // Posted after every result; joining here never waits on getaddrinfo and
  // fences the worker's last access to this object.
  PostCompletion(loop_, [this] {
    worker_.join();
    worker_stopped_ = true;
    FinishClose();
  });
}

void DnsResolver::Complete(std::shared_ptr<Request> request, Result result) {
  CheckThread();
  if (request->cancelled.load()) {
    result = CancelledError("DNS query cancelled");
  }
  auto callback = std::move(request->callback);
  requests_.erase(request->id);
  ++dispatching_;
  try {
    callback(std::move(result));
  } catch (...) {
    close_status_ = InternalError("DNS completion callback threw an exception");
    Close();
  }
  callback.Reset();
  --dispatching_;
  FinishClose();
}

void DnsResolver::Close() {
  CheckThread();
  if (closing_ || closed_) {
    return;
  }
  closing_ = true;
  for (const auto& [id, request] : requests_) {
    request->cancelled.store(true);
  }
  {
    std::lock_guard lock(mutex_);
    stopping_ = true;
  }
  ready_.notify_one();
}

Status DnsResolver::WaitClosed(CloseCallback completion) {
  CheckThread();
  if (!completion) {
    return InvalidArgumentError("Empty DNS close callback");
  }
  if (close_callback_) {
    return FailedPreconditionError("DNS close waiter already registered");
  }
  close_callback_ = std::move(completion);
  if (closed_) {
    NotifyClosed();
  }
  return {};
}

bool DnsResolver::closed() const {
  CheckThread();
  return closed_;
}

void DnsResolver::NotifyClosed() {
  auto callback = std::move(close_callback_);
  auto status = close_status_;
  PostCompletion(loop_, [callback = std::move(callback),
                         status = std::move(status)]() mutable {
    callback(std::move(status));  // Independent of the resolver's lifetime.
  });
}

void DnsResolver::FinishClose() {
  if (!closing_ || !worker_stopped_ || !requests_.empty() || dispatching_) {
    return;
  }
  closed_ = true;
  if (close_callback_) {
    NotifyClosed();
  }
}

}  // namespace base

#include "base/net/socket.h"

#include <stdexcept>

#include "base/tests/test_support.h"

namespace {

// Exercises shared TCP/UDP handle and drain facilities. Transport pending-I/O
// rules are covered by tcp_socket_test and udp_socket_test.
class TestSocket final : public base::Socket {
 public:
  TestSocket(base::EventLoop& loop, const base::SocketOptions& options)
      : Socket(loop, options) {}

  ~TestSocket() override = default;

  base::Status Open(bool tcp) {
    return PlatformOpen(tcp ? Type::kTcp : Type::kUdp);
  }

  int NativeType() const {
    int type = 0;
#ifdef _WIN32
    int length = sizeof(type);
#else
    socklen_t length = sizeof(type);
#endif
    REQUIRE(getsockopt(fd_, SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&type),
                       &length) == 0);
    return type;
  }

  void Close() override {
    if (closed_) {
      return;
    }
    closing_ = true;
    CloseNative();
    CompleteClose();
  }

 private:
  void OnSocketEvent(base::EventLoop*, base::SocketFd,
                     base::SocketEventMask) override {}
};

void CommonFacilities(int family, bool tcp) {
  auto loop = NewLoop();
  base::SocketOptions options;
  options.address_family = family;
  auto socket = std::make_unique<TestSocket>(*loop, options);
  REQUIRE_OK(socket->Open(tcp));
  REQUIRE(socket->NativeType() == (tcp ? SOCK_STREAM : SOCK_DGRAM));
  REQUIRE(!socket->LocalAddress().ok());
  base::IpAddress host;
  REQUIRE(host.FromString(family == AF_INET ? "127.0.0.1" : "::1"));
  REQUIRE_OK(socket->Bind({host, 0}));
  REQUIRE(socket->LocalAddress()->host() == host);
  REQUIRE(socket->LocalAddress()->port() != 0);
  const auto& caps = socket->capabilities();
  REQUIRE(&caps == &socket->capabilities());
  REQUIRE(caps.receive_buffer_size > 0 && caps.send_buffer_size > 0);
  bool notified = false;
  REQUIRE(!socket->WaitClosed({}).ok());
  REQUIRE_OK(socket->WaitClosed([&](base::Status result) {
    REQUIRE_OK(result);
    REQUIRE(socket->closed());
    notified = true;
  }));
  REQUIRE(!socket->WaitClosed([](base::Status) {}).ok());
  socket->Close();
  socket->Close();
  REQUIRE(socket->closed() && !notified);
  RunUntil(*loop, [&] { return notified; });
  notified = false;
  REQUIRE_OK(socket->WaitClosed([&](base::Status result) {
    REQUIRE_OK(result);
    socket.reset();  // Final notification must own no socket-dependent work.
    notified = true;
  }));
  REQUIRE(!notified);
  RunUntil(*loop, [&] { return notified; });
}

void FailedOpenCanRetire() {
  auto loop = NewLoop();
  base::SocketOptions options;
  options.receive_buffer_size = 0;
  TestSocket socket(*loop, options);
  REQUIRE(!socket.Open(true).ok());
  socket.Close();
  REQUIRE(socket.closed());
}

void SubscriptionStopsAfterInvocation() {
  struct Capture {
    int& destroyed;
    int value = 7;

    ~Capture() { ++destroyed; }
  };

  base::internal::SocketSubscription<int> subscription;
  for (bool error : {false, true}) {
    int destroyed = 0;
    auto capture = std::unique_ptr<Capture>(new Capture{destroyed});
    auto error_capture = std::unique_ptr<Capture>(new Capture{destroyed});
    subscription.Set(
        [&, capture = std::move(capture)](int value) {
          REQUIRE(value == capture->value);
          subscription.Reset();
          REQUIRE(!subscription && subscription.IsInvoking());
          REQUIRE(destroyed == 0 && capture->value == 7);
        },
        [&, capture = std::move(error_capture)](base::Status status) {
          REQUIRE(!status.ok());
          subscription.Reset();
          REQUIRE(!subscription && subscription.IsInvoking());
          REQUIRE(destroyed == 0 && capture->value == 7);
          throw std::runtime_error("subscription callback");
        });
    if (error) {
      bool caught = false;
      try {
        subscription.InvokeError(base::InternalError("test"));
      } catch (const std::runtime_error&) {
        caught = true;
      }
      REQUIRE(caught);
    } else {
      subscription.Invoke(7);
    }
    REQUIRE(destroyed == 2 && !subscription.IsInvoking());
    subscription.Reset();
    REQUIRE(destroyed == 2);
  }
}

void CallbackArguments() {
  std::string observed;
  base::internal::SocketCallback<std::string> text(
      [&](std::string value) { observed = std::move(value); });
  const std::string original = "borrowed";
  text(original);
  REQUIRE(observed == original && original == "borrowed");
  text(std::string("owned"));
  REQUIRE(observed == "owned");
  text("converted");
  REQUIRE(observed == "converted");
  base::internal::SocketCallback<std::unique_ptr<int>> owner(
      [&](std::unique_ptr<int> value) { REQUIRE(*value == 7); });
  auto value = std::make_unique<int>(7);
  owner(std::move(value));
  REQUIRE(!value);
  base::internal::SocketCallback<base::StatusOr<int>> result(
      [](base::StatusOr<int> value) { REQUIRE(value.ok() && *value == 9); });
  result(9);
}

}  // namespace

int main() {
  for (int family : {AF_INET, AF_INET6}) {
    CommonFacilities(family, false);
    CommonFacilities(family, true);
  }
  FailedOpenCanRetire();
  SubscriptionStopsAfterInvocation();
  CallbackArguments();
}

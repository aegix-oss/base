#include "common.h"
#include <optional>
#include <utility>

#if IO_COMPARE_BOOST
#include <boost/asio.hpp>
#include <boost/version.hpp>
#if defined(__linux__) && !defined(BOOST_ASIO_HAS_TIMERFD)
#error "Linux/Android comparison requires Boost.Asio timerfd support"
#endif
namespace net = boost::asio;
using ErrorCode = boost::system::error_code;
#else
#include <asio.hpp>
namespace net = asio;
using ErrorCode = std::error_code;
#endif

#include "workload.h"

namespace {
using namespace io_compare;

void Check(const ErrorCode& error) {
  if (error) throw std::runtime_error(error.message());
}

class AsioAdapter {
 public:
  template <class T> using Task = net::awaitable<T>;
  static constexpr bool kDelayedPost = false;

  static const char* Name() {
#if IO_COMPARE_BOOST
    return "boost_asio";
#else
    return "standalone_asio";
#endif
  }

  static int Version() {
#if IO_COMPARE_BOOST
    return BOOST_VERSION;
#else
    return ASIO_VERSION;
#endif
  }

  template <class F>
  void Post(F&& callback) { net::post(context_, std::forward<F>(callback)); }

  template <class F>
  void Spawn(F&& factory) {
    net::co_spawn(context_, std::forward<F>(factory), [this](std::exception_ptr error) {
      if (error) { exception_ = error; Stop(); }
    });
  }

  template <class F>
  void Run(F&& callback) {
    Post(std::forward<F>(callback));
    context_.run();
  }

  template <class F>
  void RunCoroutine(F&& factory) {
    Spawn(std::forward<F>(factory));
    context_.run();
    if (exception_) std::rethrow_exception(exception_);
  }

  void StartWorker() { worker_ = std::thread([this] { PinThread(1); context_.run(); }); }

  void Stop() { context_.stop(); }

  void Join() {
    worker_.join();
    if (exception_) std::rethrow_exception(exception_);
  }

  auto Yield() { return net::post(context_, net::use_awaitable); }

  template <class F>
  void WaitUntil(Time when, F callback) {
    if (!timer_) timer_.emplace(context_);
    timer_->expires_at(when);
    timer_->async_wait([callback](const ErrorCode& error) {
      Check(error);
      callback();
    });
  }

  auto AsyncTimer(Time when) {
    if (!timer_) timer_.emplace(context_);
    timer_->expires_at(when);
    return timer_->async_wait(net::use_awaitable);
  }

  template <class F>
  Task<void> WithCleanup(F factory) {
    std::exception_ptr error;
    try { co_await factory(); } catch (...) { error = std::current_exception(); }
    Close();
    if (error) std::rethrow_exception(error);
  }

  template <bool Udp, class F>
  void StartNetwork(bool sender, const Options& network, F callback) {
    Open<Udp>(sender, network);
    if constexpr (Udp) {
      callback();
    } else if (sender) {
      tcp_->async_connect({destination_.address(), network.port},
                         [callback](const ErrorCode& error) { Check(error); callback(); });
    } else {
      listener_->async_accept(*tcp_, [this, callback](const ErrorCode& error) {
        Check(error);
        Configure(*tcp_);
        tcp_->set_option(net::ip::tcp::no_delay(true));
        callback();
      });
    }
  }

  template <bool Udp>
  Task<void> OpenNetwork(bool sender, const Options& network) {
    Open<Udp>(sender, network);
    if constexpr (!Udp) {
      if (sender) {
        co_await tcp_->async_connect({destination_.address(), network.port}, net::use_awaitable);
      } else {
        co_await listener_->async_accept(*tcp_, net::use_awaitable);
        Configure(*tcp_);
        tcp_->set_option(net::ip::tcp::no_delay(true));
      }
    }
    co_return;
  }

  template <bool Udp, class F>
  void Send(const std::byte* data, size_t size, F callback) {
    auto complete = [callback](const ErrorCode& error, size_t bytes) {
      Check(error);
      callback(bytes);
    };
    if constexpr (Udp) udp_->async_send_to(net::buffer(data, size), destination_, complete);
    else net::async_write(*tcp_, net::buffer(data, size), complete);
  }

  template <bool Udp>
  auto AsyncSend(const std::byte* data, size_t size) {
    if constexpr (Udp)
      return udp_->async_send_to(net::buffer(data, size), destination_, net::use_awaitable);
    else
      return net::async_write(*tcp_, net::buffer(data, size), net::use_awaitable);
  }

  static size_t Sent(size_t bytes) { return bytes; }

  template <bool Udp, class F>
  void Receive(F callback) {
    auto complete = [this, callback](const ErrorCode& error, size_t bytes) {
      Check(error);
      if (callback(receive_.data(), bytes)) Receive<Udp>(callback);
    };
    if constexpr (Udp) udp_->async_receive_from(net::buffer(receive_), peer_, complete);
    else tcp_->async_read_some(net::buffer(receive_), complete);
  }

  template <bool Udp>
  auto AsyncReceive() {
    if constexpr (Udp) return udp_->async_receive_from(net::buffer(receive_), peer_, net::use_awaitable);
    else return tcp_->async_read_some(net::buffer(receive_), net::use_awaitable);
  }

  template <bool Udp, class F>
  void Received(size_t count, F callback) { callback(receive_.data(), count); }

  void Finish() { Close(); Stop(); }

 private:
  template <class Socket>
  static void Configure(Socket& socket) {
    socket.set_option(net::socket_base::receive_buffer_size(1024 * 1024));
    socket.set_option(net::socket_base::send_buffer_size(1024 * 1024));
  }

  template <bool Udp>
  void Open(bool sender, const Options& network) {
    const net::ip::address_v4 local(ntohl(network.local.s_addr));
    destination_ = {net::ip::address_v4(ntohl(network.remote.s_addr)), network.port};
    if constexpr (Udp) {
      udp_.emplace(context_);
      udp_->open(net::ip::udp::v4());
      Configure(*udp_);
      udp_->bind({local, uint16_t(sender ? 41301 : 41302)});
      if (!sender) std::cout << "LISTEN " << udp_->local_endpoint().port() << std::endl;
    } else if (sender) {
      tcp_.emplace(context_);
      tcp_->open(net::ip::tcp::v4());
      tcp_->bind({local, 0});
      Configure(*tcp_);
      tcp_->set_option(net::ip::tcp::no_delay(true));
    } else {
      tcp_.emplace(context_);
      listener_.emplace(context_);
      listener_->open(net::ip::tcp::v4());
      Configure(*listener_);
      listener_->bind({local, 0});
      listener_->listen(128);
      std::cout << "LISTEN " << listener_->local_endpoint().port() << std::endl;
    }
  }

  void Close() {
    ErrorCode ignored;
    if (udp_) udp_->close(ignored);
    if (tcp_) tcp_->close(ignored);
    if (listener_) listener_->close(ignored);
  }

#if defined(IO_COMPARE_SINGLE_RUNNER)
  net::io_context context_{1};
#else
  net::io_context context_;
#endif
  net::executor_work_guard<net::io_context::executor_type> work_ = net::make_work_guard(context_);
  // Construct only the services required by the selected case. Creating a
  // timer/socket eagerly would add an I/O reactor to an otherwise pure Post test.
  std::optional<net::steady_timer> timer_;
  std::optional<net::ip::udp::socket> udp_;
  net::ip::udp::endpoint destination_, peer_;
  std::optional<net::ip::tcp::socket> tcp_;
  std::optional<net::ip::tcp::acceptor> listener_;
  std::array<std::byte, 65535> receive_;
  std::thread worker_;
  std::exception_ptr exception_;
};
}  // namespace

int main(int argc, char** argv) {
  try {
    io_compare::Workload<AsioAdapter>(io_compare::Options::Parse(argc, argv)).Run();
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

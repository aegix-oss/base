#include <boost/asio.hpp>
#include <boost/version.hpp>

#include "coroutine_extra.h"

namespace {
class BoostCoroutineAdapter {
 public:
  template <class T>
  using Task = boost::asio::awaitable<T>;
  static const char* Name() { return "boost"; }
  static int Version() { return BOOST_VERSION; }

  template <class F>
  void Run(F&& callback) {
    Post(std::forward<F>(callback));
    context_.run();
  }
  template <class F>
  void RunCoroutine(F&& factory) {
    Spawn(std::forward<F>(factory));
    context_.run();
  }
  template <class F>
  void Post(F&& callback) {
    boost::asio::post(context_, std::forward<F>(callback));
  }
  template <class F>
  void Spawn(F&& factory) {
    boost::asio::co_spawn(context_, std::forward<F>(factory),
                         [](std::exception_ptr error) {
                           if (error) std::rethrow_exception(error);
                         });
  }
  void Stop() { context_.stop(); }

 private:
#if defined(IO_COMPARE_SINGLE_RUNNER)
  boost::asio::io_context context_{1};
#else
  boost::asio::io_context context_;
#endif
};
}  // namespace

int main(int argc, char** argv) {
  try {
    io_compare::CoroutineExtra<BoostCoroutineAdapter>(
        io_compare::Options::Parse(argc, argv)).Run();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

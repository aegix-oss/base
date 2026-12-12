#include "base/tests/test_support.h"

#include <cstring>
#include <thread>

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {
struct Receive {
  base::NativeCompletion completion;
  bool done = false;
  uint32_t bytes = 0;
  std::thread::id owner = std::this_thread::get_id();
  char data[128]{};
#if defined(_WIN32)
  SOCKET socket = INVALID_SOCKET;
  DWORD error = 0;
#else
  int socket = -1;
#endif
};

class ReadinessReceive : public base::SocketEventListener {
 public:
  void OnSocketEvent(base::EventLoop* loop,
                     base::SocketFd fd,
                     base::SocketEventMask events) override {
    REQUIRE(loop->IsOnLoopThread());
    REQUIRE(events & base::kSocketEventReadable);
    char buffer[128];
    const auto bytes = recv(fd, buffer, sizeof(buffer), 0);
    REQUIRE(bytes == sizeof("readiness alongside native IO"));
    REQUIRE(std::memcmp(buffer, "readiness alongside native IO", bytes) == 0);
    done = true;
    REQUIRE_OK(loop->UnregisterSocket(fd));
  }
  bool done = false;
};

void OnReceive(base::NativeCompletionEvent* event) {
#if defined(_WIN32)
  auto* receive = reinterpret_cast<Receive*>(event->lpOverlapped);
  DWORD flags = 0, bytes = 0;
  const bool ok = WSAGetOverlappedResult(receive->socket, event->lpOverlapped,
                                         &bytes, FALSE, &flags) != FALSE;
  receive->error = ok ? 0 : WSAGetLastError();
  receive->bytes = bytes;
#elif defined(__APPLE__)
  auto* receive = static_cast<Receive*>(event->udata);
  const auto bytes =
      recv(receive->socket, receive->data, sizeof(receive->data), 0);
  REQUIRE(bytes >= 0);
  receive->bytes = static_cast<uint32_t>(bytes);
#else
  auto* receive = static_cast<Receive*>(event->data.ptr);
  const auto bytes =
      recv(receive->socket, receive->data, sizeof(receive->data), 0);
  REQUIRE(bytes >= 0);
  receive->bytes = static_cast<uint32_t>(bytes);
#endif
  REQUIRE(std::this_thread::get_id() == receive->owner);
  receive->done = true;
}

#if !defined(_WIN32)
void NativeHandleAfterTasks() {
  auto loop = NewLoop();
  int tasks = 0;
  for (int i = 0; i < 16; ++i) {
    loop->PostTask([&] { ++tasks; }).Detach();
    REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  }
  REQUIRE(tasks == 16);
  struct PipeRead {
    base::NativeCompletion completion;
    int fd;
    bool done = false;
  } receive;
  int pipe_fds[2];
  REQUIRE(pipe(pipe_fds) == 0);
  receive.fd = pipe_fds[0];
  receive.completion.callback = [](base::NativeCompletionEvent* event) {
#if defined(__APPLE__)
    auto* pending = static_cast<PipeRead*>(event->udata);
#else
    auto* pending = static_cast<PipeRead*>(event->data.ptr);
#endif
    char value;
    REQUIRE(read(pending->fd, &value, 1) == 1 && value == 'x');
    pending->done = true;
  };
  // An adapter may use the native queue directly, bypassing Register().
  // Exposing the handle must restore polling even after task-only turns.
  const auto port = loop->native_handle();
#if defined(__APPLE__)
  struct kevent change;
  EV_SET(&change, pipe_fds[0], EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, &receive);
  REQUIRE(kevent(port, &change, 1, nullptr, 0, nullptr) == 0);
#else
  epoll_event event{};
  event.events = EPOLLIN;
  event.data.ptr = &receive;
  REQUIRE(epoll_ctl(port, EPOLL_CTL_ADD, pipe_fds[0], &event) == 0);
#endif
  REQUIRE(write(pipe_fds[1], "x", 1) == 1);
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(receive.done);
  close(pipe_fds[0]);
  close(pipe_fds[1]);
}
#endif
}  // namespace

int main() {
#if !defined(_WIN32)
  NativeHandleAfterTasks();
#endif
#if defined(_WIN32)
  WSADATA data;
  REQUIRE(WSAStartup(MAKEWORD(2, 2), &data) == 0);
#endif
  auto loop = NewLoop();
  auto& native_loop = NativeLoop(*loop);
#if defined(__APPLE__)
  for (int i = 0; i < 32; ++i) {
    native_loop.WakeUp();
    native_loop.WakeUp();
    REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  }
#endif
  Receive receive;
  receive.completion.callback = OnReceive;
  receive.socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  auto sender = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
#if defined(_WIN32)
  REQUIRE(receive.socket != INVALID_SOCKET && sender != INVALID_SOCKET);
#else
  REQUIRE(receive.socket >= 0 && sender >= 0);
  REQUIRE(fcntl(receive.socket, F_SETFL, O_NONBLOCK) == 0);
#endif
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  REQUIRE(bind(receive.socket, reinterpret_cast<sockaddr*>(&address),
               sizeof(address)) == 0);
#if defined(_WIN32)
  int address_size = sizeof(address);
#else
  socklen_t address_size = sizeof(address);
#endif
  REQUIRE(getsockname(receive.socket, reinterpret_cast<sockaddr*>(&address),
                      &address_size) == 0);
  // Both styles run on the same loop/owner without consuming each other's data.
  ReadinessReceive readiness;
  auto ready_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  REQUIRE(ready_socket != base::kInvalidSocketFd);
  sockaddr_in ready_address = address;
  ready_address.sin_port = 0;
  REQUIRE(bind(ready_socket, reinterpret_cast<sockaddr*>(&ready_address),
               sizeof(ready_address)) == 0);
  REQUIRE(getsockname(ready_socket, reinterpret_cast<sockaddr*>(&ready_address),
                      &address_size) == 0);
#if !defined(_WIN32)
  REQUIRE(fcntl(ready_socket, F_SETFL, O_NONBLOCK) == 0);
#endif
  REQUIRE_OK(loop->RegisterSocket(ready_socket, base::kSocketEventReadable,
                                  &readiness));
#if defined(_WIN32)
  REQUIRE_OK(
      native_loop.AssociateHandle(reinterpret_cast<HANDLE>(receive.socket)));
  WSABUF buffer{sizeof(receive.data), receive.data};
  DWORD flags = 0, bytes = 0;
  const int result = WSARecv(receive.socket, &buffer, 1, &bytes, &flags,
                             &receive.completion.overlapped, nullptr);
  REQUIRE(result == 0 || WSAGetLastError() == WSA_IO_PENDING);
#elif defined(__APPLE__)
  REQUIRE_OK(native_loop.Register(receive.socket, EVFILT_READ, EV_CLEAR,
                                  receive.completion));
#else
  REQUIRE_OK(native_loop.Register(receive.socket, EPOLLIN | EPOLLET,
                                  receive.completion));
#endif
  const char payload[] = "base native UDP";
  REQUIRE(sendto(sender, payload, sizeof(payload), 0,
                 reinterpret_cast<sockaddr*>(&address),
                 sizeof(address)) == sizeof(payload));
  const char ready_payload[] = "readiness alongside native IO";
  REQUIRE(sendto(sender, ready_payload, sizeof(ready_payload), 0,
                 reinterpret_cast<sockaddr*>(&ready_address),
                 sizeof(ready_address)) == sizeof(ready_payload));
  RunUntil(*loop, [&] { return receive.done && readiness.done; });
  REQUIRE(receive.bytes == sizeof(payload));
  REQUIRE(std::memcmp(receive.data, payload, sizeof(payload)) == 0);
#if defined(_WIN32)
  REQUIRE(receive.error == 0);
  receive.done = false;
  receive.completion.overlapped = {};
  flags = 0;
  REQUIRE(WSARecv(receive.socket, &buffer, 1, &bytes, &flags,
                  &receive.completion.overlapped, nullptr) == SOCKET_ERROR);
  REQUIRE(WSAGetLastError() == WSA_IO_PENDING);
  REQUIRE(CancelIoEx(reinterpret_cast<HANDLE>(receive.socket),
                     &receive.completion.overlapped));
  loop->StopAcceptingTasks();
  RunUntil(*loop, [&] { return receive.done; });
  REQUIRE(receive.error == ERROR_OPERATION_ABORTED);
  closesocket(receive.socket);
  closesocket(ready_socket);
  closesocket(sender);
#else
#if defined(__APPLE__)
  REQUIRE_OK(native_loop.Unregister(receive.socket, EVFILT_READ));
#else
  REQUIRE_OK(native_loop.Unregister(receive.socket));
#endif
  close(receive.socket);
  close(ready_socket);
  close(sender);
#endif
  std::cout << native_loop.wait_mechanism() << ": native UDP passed\n";
  loop.reset();
#if defined(_WIN32)
  WSACleanup();
#endif
}

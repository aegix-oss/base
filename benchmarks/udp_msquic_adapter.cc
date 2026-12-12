#include "base/benchmarks/udp_msquic_adapter.h"

#include "msquic.h"
#include "msquicp.h"
#include "quic_datapath.h"
#include "quic_platform.h"
extern "C" int BaseBenchmarkMsQuicFd(CXPLAT_SOCKET* socket);

#include <cstring>
#include <type_traits>

#include "base/check.h"
#include "base/dispatch_completions.h"
#if defined(__linux__)
#include "base/epoll_event_loop.h"
#else
#include "base/kqueue_event_loop.h"
#endif

static_assert(offsetof(CXPLAT_SQE, Completion) ==
              offsetof(base::NativeCompletion, callback));
static_assert(std::is_same_v<CXPLAT_CQE, base::NativeCompletionEvent>);

struct UdpMsQuicAdapter::Impl : base::SocketEventListener {
  base::EventLoop& loop;
  Receive receive;
  std::function<void()> drained;
  CXPLAT_EVENTQ queue = -1;
  QUIC_EXECUTION* execution = nullptr;
  CXPLAT_WORKER_POOL* workers = nullptr;
  CXPLAT_DATAPATH* datapath = nullptr;
  CXPLAT_SOCKET* socket = nullptr;
  CXPLAT_ROUTE route{};
  uint64_t hook = 0;

  Impl(base::EventLoop& owner, Receive callback, std::function<void()> complete,
       uint16_t port)
      : loop(owner),
        receive(std::move(callback)),
        drained(std::move(complete)) {
    CxPlatSystemLoad();
    BASE_CHECK(QUIC_SUCCEEDED(CxPlatInitialize()));
    BASE_CHECK(CxPlatEventQInitialize(&queue));
    QUIC_EXECUTION_CONFIG execution_config{0, &queue};
    workers = CxPlatWorkerPoolCreateExternal(1, &execution_config, &execution);
    BASE_CHECK(workers);
    CXPLAT_UDP_DATAPATH_CALLBACKS callbacks{
        [](CXPLAT_SOCKET*, void* context, CXPLAT_RECV_DATA* chain) {
          auto& self = *static_cast<Impl*>(context);
          for (auto* data = chain; data; data = data->Next) {
            BASE_CHECK(data->TypeOfService == 0);
            self.receive({reinterpret_cast<const std::byte*>(data->Buffer),
                          data->BufferLength});
          }
          CxPlatRecvDataReturn(chain);
          self.drained();
        },
        [](CXPLAT_SOCKET*, void*, const QUIC_ADDR*) { BASE_CHECK(false); }};
    CXPLAT_DATAPATH_INIT_CONFIG init{};
    init.EnableDscpOnRecv = TRUE;
    BASE_CHECK(QUIC_SUCCEEDED(CxPlatDataPathInitialize(
        0, &callbacks, nullptr, workers, &init, &datapath)));
    QUIC_ADDR address{};
    BASE_CHECK(QuicAddrFromString("::1", port, &address));
    CXPLAT_UDP_CONFIG config{};
    config.LocalAddress = &address;
    config.CallbackContext = this;
    BASE_CHECK(
        QUIC_SUCCEEDED(CxPlatSocketCreateUdp(datapath, &config, &socket)));
    CxPlatSocketGetLocalAddress(socket, &route.LocalAddress);
    route.RemoteAddress = route.LocalAddress;
    route.State = RouteResolved;
    BASE_CHECK(
        loop.RegisterSocket(queue, base::kSocketEventReadable, this).ok());
    const auto registered = loop.RegisterExecution([this] {
      CXPLAT_CQE events[16];
      const auto count = CxPlatEventQDequeue(&queue, events, 16, 0);
      auto context = [](const CXPLAT_CQE& event) {
        return CxPlatCqeGetSqe(&event);
      };
      BASE_CHECK(base::internal::DispatchCompletions<base::NativeCompletion>(
                     events, count, context)
                     .ok());
      const auto wait = CxPlatWorkerPoolWorkerPoll(execution);
      return count == 16          ? base::TimeDelta::Zero()
             : wait == UINT32_MAX ? base::TimeDelta::Infinite()
                                  : base::TimeDelta::FromMilliseconds(wait);
    });
    BASE_CHECK(registered.ok());
    hook = *registered;
  }

  ~Impl() {
    loop.UnregisterExecution(hook);
    BASE_CHECK(loop.UnregisterSocket(queue).ok());
    CxPlatSocketDelete(socket);
    CxPlatDataPathUninitialize(datapath);
    // External worker deletion hands remaining shutdown events to its cleanup
    // thread and joins it; the borrowed native queue stays alive until then.
    CxPlatWorkerPoolDelete(workers, CXPLAT_WORKER_POOL_REF_EXTERNAL);
    CxPlatEventQCleanup(&queue);
    CxPlatUninitialize();
    CxPlatSystemUnload();
  }

  void OnSocketEvent(base::EventLoop*, base::SocketFd,
                     base::SocketEventMask) override {}
};

UdpMsQuicAdapter::UdpMsQuicAdapter(base::EventLoop& loop, Receive receive,
                                   std::function<void()> drained, uint16_t port)
    : impl_(std::make_unique<Impl>(loop, std::move(receive), std::move(drained),
                                   port)) {}

UdpMsQuicAdapter::~UdpMsQuicAdapter() = default;

base::SocketAddress UdpMsQuicAdapter::LocalAddress() const {
  const auto& address = impl_->route.LocalAddress;
  return base::SocketAddress::FromNative(&address.Ip, sizeof(address)).value();
}

int UdpMsQuicAdapter::fd() const {
  return BaseBenchmarkMsQuicFd(impl_->socket);
}

void UdpMsQuicAdapter::Send(std::span<const base::ConstBuffer> packets) {
  size_t index = 0;
  while (index < packets.size()) {
    CXPLAT_SEND_CONFIG config{};
    config.Route = &impl_->route;
    config.MaxPacketSize = static_cast<uint16_t>(packets[index].size());
    auto* send = CxPlatSendDataAlloc(impl_->socket, &config);
    BASE_CHECK(send);
    do {
      auto* buffer = CxPlatSendDataAllocBuffer(
          send, static_cast<uint16_t>(packets[index].size()));
      BASE_CHECK(buffer);
      buffer->Length = static_cast<uint32_t>(packets[index].size());
      std::memcpy(buffer->Buffer, packets[index].data(), buffer->Length);
      ++index;
    } while (index < packets.size() && !CxPlatSendDataIsFull(send));
    CxPlatSocketSend(impl_->socket, &impl_->route, send);
  }
}

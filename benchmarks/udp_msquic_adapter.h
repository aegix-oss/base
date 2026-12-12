#pragma once

#include <functional>
#include <memory>
#include <span>

#include "base/network/udp_packet.h"
#include "base/event_loop.h"
#include "base/network/socket_address.h"

// Benchmark adapter for the real MsQuic UDP datapath, driven by the owner's
// EventLoop through a nested epoll/kqueue and an external execution hook.
class UdpMsQuicAdapter {
 public:
  using Receive = std::function<void(base::ConstBuffer)>;

  UdpMsQuicAdapter(base::EventLoop& loop, Receive receive,
                   std::function<void()> drained, uint16_t port = 0);

  ~UdpMsQuicAdapter();

  base::SocketAddress LocalAddress() const;

  int fd() const;

  // MsQuic owns its send buffers. Copy payload into its allocated buffers and
  // submit each full native batch; macOS's native limit is one message.
  void Send(std::span<const base::ConstBuffer> packets);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

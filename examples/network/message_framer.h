#ifndef BASE_EXAMPLES_NETWORK_MESSAGE_FRAMER_H_
#define BASE_EXAMPLES_NETWORK_MESSAGE_FRAMER_H_

#include <array>
#include <functional>
#include <string_view>
#include <vector>

#include "base/network/socket_types.h"

namespace base {
namespace examples {

// Demo protocol: 4-byte big-endian length followed by at most 64 KiB of bytes.
// TcpSocket intentionally exposes a byte stream; framing belongs to a protocol.
class MessageFramer {
 public:
  static constexpr size_t kMaxMessageSize = 65536;
  using Message = std::function<void(ConstBuffer)>;

  // Consume any chunk size, including partial headers and multiple messages.
  // Message views are borrowed only for the duration of the callback.
  Status Feed(ConstBuffer bytes, const Message& message);
  // EOF in a partial header/body is a protocol error, not a complete message.
  Status Finish() const;

 private:
  std::array<std::byte, 4> header_{};
  size_t header_size_ = 0;
  size_t expected_ = 0;
  std::vector<std::byte> payload_;
};

// Build a complete wire frame; application owns bytes through send completion.
std::vector<std::byte> EncodeMessage(std::string_view message);
// Three messages, later split/coalesced across writes by the TCP client.
std::vector<std::byte> ExampleMessages();
void CheckExampleMessage(size_t index, ConstBuffer message);

}  // namespace examples
}  // namespace base

#endif  // BASE_EXAMPLES_NETWORK_MESSAGE_FRAMER_H_

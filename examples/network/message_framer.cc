#include "base/examples/network/message_framer.h"

#include <algorithm>
#include <cstring>
#include "base/check.h"

namespace base {
namespace examples {
namespace {
constexpr std::array<std::string_view, 3> kMessages{"ping", "second message",
                                                    ""};
}

Status MessageFramer::Feed(ConstBuffer bytes, const Message& message) {
  while (!bytes.empty()) {
    if (header_size_ < header_.size()) {
      const size_t count =
          std::min(bytes.size(), header_.size() - header_size_);
      std::memcpy(header_.data() + header_size_, bytes.data(), count);
      header_size_ += count;
      bytes = bytes.subspan(count);
      if (header_size_ != header_.size()) {
        continue;
      }
      expected_ = 0;
      for (auto byte : header_) {
        expected_ = (expected_ << 8) | std::to_integer<unsigned>(byte);
      }
      if (expected_ > kMaxMessageSize) {
        return OutOfRangeError("TCP example frame too large");
      }
      payload_.clear();
      payload_.reserve(expected_);
    }
    const size_t count = std::min(bytes.size(), expected_ - payload_.size());
    payload_.insert(payload_.end(), bytes.begin(), bytes.begin() + count);
    bytes = bytes.subspan(count);
    if (payload_.size() == expected_) {
      message(payload_);
      header_size_ = 0;
    }
  }
  return {};
}

Status MessageFramer::Finish() const {
  return header_size_ ? DataLossError("TCP EOF inside a frame") : Status{};
}

std::vector<std::byte> EncodeMessage(std::string_view message) {
  BASE_CHECK(message.size() <= MessageFramer::kMaxMessageSize);
  std::vector<std::byte> wire(4 + message.size());
  for (size_t i = 0; i < 4; ++i) {
    wire[i] = std::byte((message.size() >> ((3 - i) * 8)) & 255);
  }
  if (!message.empty()) {
    std::memcpy(wire.data() + 4, message.data(), message.size());
  }
  return wire;
}

std::vector<std::byte> ExampleMessages() {
  std::vector<std::byte> result;
  for (auto message : kMessages) {
    auto frame = EncodeMessage(message);
    result.insert(result.end(), frame.begin(), frame.end());
  }
  return result;
}

void CheckExampleMessage(size_t index, ConstBuffer message) {
  BASE_CHECK(index < kMessages.size());
  BASE_CHECK(message.size() == kMessages[index].size());
  BASE_CHECK(
      message.empty() ||
      !std::memcmp(message.data(), kMessages[index].data(), message.size()));
}

}  // namespace examples
}  // namespace base

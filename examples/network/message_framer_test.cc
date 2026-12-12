#include "base/examples/network/message_framer.h"

#include "base/check.h"

int main() {
  using namespace base;
  using namespace base::examples;
  const auto wire = ExampleMessages();
  // A default-constructed empty string_view may carry a null data pointer.
  BASE_CHECK(EncodeMessage({}) == std::vector<std::byte>(4));
  // Every possible two-chunk boundary includes partial headers and bodies.
  for (size_t split = 0; split <= wire.size(); ++split) {
    MessageFramer framer;
    size_t messages = 0;
    auto on_message = [&](ConstBuffer bytes) {
      CheckExampleMessage(messages++, bytes);
    };
    BASE_CHECK(framer.Feed({wire.data(), split}, on_message).ok());
    BASE_CHECK(
        framer.Feed({wire.data() + split, wire.size() - split}, on_message)
            .ok());
    BASE_CHECK(framer.Finish().ok() && messages == 3);
  }
  MessageFramer incremental;
  size_t messages = 0;
  for (const auto& byte : wire) {
    BASE_CHECK(incremental
                   .Feed({&byte, 1},
                         [&](ConstBuffer bytes) {
                           CheckExampleMessage(messages++, bytes);
                         })
                   .ok());
  }
  BASE_CHECK(incremental.Finish().ok() && messages == 3);
  const auto frame = EncodeMessage("partial");
  for (size_t count = 1; count < frame.size(); ++count) {
    MessageFramer incomplete;
    BASE_CHECK(incomplete.Feed({frame.data(), count}, [](ConstBuffer) {}).ok());
    BASE_CHECK(!incomplete.Finish().ok());
  }
  MessageFramer oversized;
  const std::array<std::byte, 4> header{std::byte{0}, std::byte{1},
                                        std::byte{0}, std::byte{1}};
  BASE_CHECK(
      !oversized.Feed({header.data(), header.size()}, [](ConstBuffer) {}).ok());
  return 0;
}

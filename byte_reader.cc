#include "base/byte_reader.h"

#include <cstring>

namespace base {

bool ByteReader::ReadUInt64(uint64_t* value) {
  if (BytesRemaining() < 8) {
    position_ = size_;
    return false;
  }
  *value =
      (static_cast<uint64_t>(static_cast<unsigned char>(data_[position_ + 0]))
       << 56) |
      (static_cast<uint64_t>(static_cast<unsigned char>(data_[position_ + 1]))
       << 48) |
      (static_cast<uint64_t>(static_cast<unsigned char>(data_[position_ + 2]))
       << 40) |
      (static_cast<uint64_t>(static_cast<unsigned char>(data_[position_ + 3]))
       << 32) |
      (static_cast<uint64_t>(static_cast<unsigned char>(data_[position_ + 4]))
       << 24) |
      (static_cast<uint64_t>(static_cast<unsigned char>(data_[position_ + 5]))
       << 16) |
      (static_cast<uint64_t>(static_cast<unsigned char>(data_[position_ + 6]))
       << 8) |
      (static_cast<uint64_t>(static_cast<unsigned char>(data_[position_ + 7])));
  position_ += 8;
  return true;
}

bool ByteReader::ReadBytes(void* output, size_t size) {
  if (size > BytesRemaining()) {
    position_ = size_;
    return false;
  }
  if (size != 0) {
    std::memcpy(output, data_ + position_, size);
  }
  position_ += size;
  return true;
}

bool ByteReader::ReadStringPiece(absl::string_view* output, size_t size) {
  if (size > BytesRemaining()) {
    position_ = size_;
    return false;
  }
  *output = data_ == nullptr ? absl::string_view()
                             : absl::string_view(data_ + position_, size);
  position_ += size;
  return true;
}

bool ByteReader::Seek(size_t size) {
  if (size > BytesRemaining()) {
    position_ = size_;
    return false;
  }
  position_ += size;
  return true;
}

absl::string_view ByteReader::PeekRemainingPayload() const {
  return data_ == nullptr
             ? absl::string_view()
             : absl::string_view(data_ + position_, BytesRemaining());
}

absl::string_view ByteReader::ReadRemainingPayload() {
  const auto remaining = PeekRemainingPayload();
  position_ = size_;
  return remaining;
}

}  // namespace base

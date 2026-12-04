#include "base/byte_writer.h"

#include <cstring>

namespace base {

bool ByteWriter::WriteUInt8(uint8_t value) {
  if (remaining() < 1) {
    return false;
  }
  data_[position_ + 0] = static_cast<char>(value);
  position_ += 1;
  return true;
}

bool ByteWriter::WriteUInt16(uint16_t value) {
  if (remaining() < 2) {
    return false;
  }
  data_[position_ + 0] = static_cast<char>(value >> 8);
  data_[position_ + 1] = static_cast<char>(value);
  position_ += 2;
  return true;
}

bool ByteWriter::WriteUInt32(uint32_t value) {
  if (remaining() < 4) {
    return false;
  }
  data_[position_ + 0] = static_cast<char>(value >> 24);
  data_[position_ + 1] = static_cast<char>(value >> 16);
  data_[position_ + 2] = static_cast<char>(value >> 8);
  data_[position_ + 3] = static_cast<char>(value);
  position_ += 4;
  return true;
}

bool ByteWriter::WriteUInt64(uint64_t value) {
  if (remaining() < 8) {
    return false;
  }
  data_[position_ + 0] = static_cast<char>(value >> 56);
  data_[position_ + 1] = static_cast<char>(value >> 48);
  data_[position_ + 2] = static_cast<char>(value >> 40);
  data_[position_ + 3] = static_cast<char>(value >> 32);
  data_[position_ + 4] = static_cast<char>(value >> 24);
  data_[position_ + 5] = static_cast<char>(value >> 16);
  data_[position_ + 6] = static_cast<char>(value >> 8);
  data_[position_ + 7] = static_cast<char>(value);
  position_ += 8;
  return true;
}

bool ByteWriter::WriteVarInt62(uint64_t value) {
  // Fixed-width stores avoid a per-byte loop and a read/modify/write of the
  // prefix. Each primitive checks capacity before modifying bytes or position.
  if (value < (uint64_t{1} << 6)) {
    return WriteUInt8(static_cast<uint8_t>(value));
  }
  if (value < (uint64_t{1} << 14)) {
    return WriteUInt16(static_cast<uint16_t>(value) | uint16_t{0x4000});
  }
  if (value < (uint64_t{1} << 30)) {
    return WriteUInt32(static_cast<uint32_t>(value) | uint32_t{0x80000000});
  }
  if (value >= (uint64_t{1} << 62)) {
    return false;
  }
  return WriteUInt64(value | uint64_t{0xc000000000000000});
}

bool ByteWriter::WriteBytes(const void* data, size_t size) {
  if (size > remaining()) {
    return false;
  }
  if (size != 0) {
    std::memcpy(data_ + position_, data, size);
  }
  position_ += size;
  return true;
}

bool ByteWriter::Seek(size_t size) {
  if (size > remaining()) {
    return false;
  }
  position_ += size;
  return true;
}

}  // namespace base

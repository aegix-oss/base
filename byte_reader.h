#ifndef BASE_BYTE_READER_H_
#define BASE_BYTE_READER_H_

#include <cstddef>
#include <cstdint>
#include "absl/strings/string_view.h"

namespace base {

// Reads network-order fields from borrowed storage without allocation.
// Matches QUICHE's per-operation failure semantics: insufficient fixed-width,
// byte, view, or Seek input moves the cursor to the end; ReadVarInt62 failure
// leaves it unchanged. Failed reads preserve their output. Callers must check
// return values; IsDoneReading() reports exhaustion, not parse success.
// Output pointers must be valid. Input storage must outlive all returned views.
// Header field reads are inline so codecs can keep cursors and temporary
// outputs in registers rather than passing their addresses across calls.
class ByteReader {
 public:
  // Borrows the view's bytes; does not extend the underlying buffer lifetime.
  explicit ByteReader(absl::string_view data)
      : ByteReader(data.data(), data.size()) {}
  // Borrows len bytes. A null pointer is valid only when len is zero.
  ByteReader(const char* data, size_t len) : data_(data), size_(len) {}
  // A cursor cannot be copied, matching the existing QUICHE reader contract.
  ByteReader(const ByteReader&) = delete;
  ByteReader& operator=(const ByteReader&) = delete;

  // Reads one byte and advances by one. Insufficient input returns false,
  // preserves result, and moves the cursor to the end.
  bool ReadUInt8(uint8_t* result) {
    if (BytesRemaining() < 1) {
      position_ = size_;
      return false;
    }
    *result =
        static_cast<uint8_t>(static_cast<unsigned char>(data_[position_]));
    position_ += 1;
    return true;
  }
  // Reads a big-endian 16-bit value, including from unaligned input.
  // Insufficient input returns false, preserves result, and exhausts the
  // reader.
  bool ReadUInt16(uint16_t* result) {
    if (BytesRemaining() < 2) {
      position_ = size_;
      return false;
    }
    *result =
        (static_cast<uint16_t>(static_cast<unsigned char>(data_[position_]))
         << 8) |
        static_cast<uint16_t>(static_cast<unsigned char>(data_[position_ + 1]));
    position_ += 2;
    return true;
  }
  // Reads a big-endian 32-bit value; needs four bytes before modifying result.
  // Insufficient input returns false and moves the cursor to the end.
  bool ReadUInt32(uint32_t* result) {
    if (BytesRemaining() < 4) {
      position_ = size_;
      return false;
    }
    *result =
        (static_cast<uint32_t>(static_cast<unsigned char>(data_[position_]))
         << 24) |
        (static_cast<uint32_t>(static_cast<unsigned char>(data_[position_ + 1]))
         << 16) |
        (static_cast<uint32_t>(static_cast<unsigned char>(data_[position_ + 2]))
         << 8) |
        static_cast<uint32_t>(static_cast<unsigned char>(data_[position_ + 3]));
    position_ += 4;
    return true;
  }
  // Reads a big-endian 64-bit value; needs eight bytes before modifying result.
  // Insufficient input returns false and moves the cursor to the end.
  bool ReadUInt64(uint64_t* result);
  // Reads RFC 9000 varint62, accepting nonminimal encodings. Truncation returns
  // false without changing the cursor or result, unlike fixed-width reads.
  // This wire format differs from base::DecodeVarint's legacy format.
  bool ReadVarInt62(uint64_t* result) {
    if (BytesRemaining() == 0) {
      return false;
    }
    const auto first = static_cast<unsigned char>(data_[position_]);
    const size_t size = size_t{1} << (first >> 6);
    if (BytesRemaining() < size) {
      return false;
    }
    const auto* bytes =
        reinterpret_cast<const unsigned char*>(data_ + position_);
    uint64_t decoded;
    // Decode short encodings with 32-bit operations. For eight bytes, assemble
    // two words before combining them, avoiding a 64-bit shift loop on ARMv7.
    // Capacity was checked above; unaligned input never needs a wide load.
    if (size == 1) {
      decoded = first & 0x3f;
    } else if (size == 2) {
      decoded = ((uint32_t{first} & 0x3f) << 8) | bytes[1];
    } else if (size == 4) {
      decoded = ((uint32_t{first} & 0x3f) << 24) | (uint32_t{bytes[1]} << 16) |
                (uint32_t{bytes[2]} << 8) | bytes[3];
    } else {
      const uint32_t high = ((uint32_t{first} & 0x3f) << 24) |
                            (uint32_t{bytes[1]} << 16) |
                            (uint32_t{bytes[2]} << 8) | bytes[3];
      const uint32_t low = (uint32_t{bytes[4]} << 24) |
                           (uint32_t{bytes[5]} << 16) |
                           (uint32_t{bytes[6]} << 8) | bytes[7];
      decoded = (uint64_t{high} << 32) | low;
    }
    *result = decoded;
    position_ += size;
    return true;
  }
  // Copies size bytes to nonoverlapping caller storage, then advances.
  // Insufficient input returns false, preserves output, and exhausts the
  // reader. Zero bytes succeeds without dereferencing either pointer.
  bool ReadBytes(void* result, size_t size);
  // Returns a borrowed size-byte view and advances; no payload is copied.
  // A zero-size view retains the current input pointer unless input is null.
  // Insufficient input preserves the output view and moves the cursor to the
  // end, returning false.
  bool ReadStringPiece(absl::string_view* result, size_t size);
  // Skips size bytes forward. Oversized skips return false and move to the end.
  bool Seek(size_t size);
  // Borrows the unread suffix without advancing; empty input is supported.
  // At the end, retains the input's end pointer unless input is null.
  absl::string_view PeekRemainingPayload() const;
  // Borrows the unread suffix and advances to the end.
  // Preserves the same empty-view pointer semantics as PeekRemainingPayload.
  absl::string_view ReadRemainingPayload();
  // Returns the number of unread bytes. After failure this is zero except when
  // ReadVarInt62 failed with a nonempty truncated encoding.
  size_t BytesRemaining() const { return size_ - position_; }
  // Returns the byte offset from the start of the original input.
  size_t pos() const { return position_; }
  // True only when the cursor reaches the end; not a substitute for checking
  // the result of each read.
  bool IsDoneReading() const { return position_ == size_; }

 private:
  const char* data_;
  size_t size_;
  size_t position_ = 0;
};

}  // namespace base
#endif

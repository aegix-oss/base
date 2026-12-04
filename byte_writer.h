#ifndef BASE_BYTE_WRITER_H_
#define BASE_BYTE_WRITER_H_

#include <cstddef>
#include <cstdint>

namespace base {

// Writes network-order fields into a caller-owned fixed-capacity buffer.
// No allocation or growth occurs. A failed write changes neither the cursor
// nor destination bytes; earlier successful writes are not rolled back.
class ByteWriter {
 public:
  // Matches QuicDataWriter(size, buffer). Borrows size writable bytes; nullptr
  // is allowed only for size zero. The buffer must outlive this writer.
  ByteWriter(size_t size, char* buffer) : data_(buffer), capacity_(size) {}
  // Prevents accidental independent cursors writing into the same buffer.
  ByteWriter(const ByteWriter&) = delete;
  ByteWriter& operator=(const ByteWriter&) = delete;

  // Writes one byte and advances on success.
  bool WriteUInt8(uint8_t value);
  // Writes two bytes in network order; unaligned output is supported.
  bool WriteUInt16(uint16_t value);
  // Writes four bytes in network order after checking capacity.
  bool WriteUInt32(uint32_t value);
  // Writes eight bytes in network order after checking capacity.
  bool WriteUInt64(uint64_t value);
  // Writes the shortest RFC 9000 varint62 encoding. Values above 2^62-1 or
  // insufficient capacity fail. Not the legacy base::EncodeVarint format.
  bool WriteVarInt62(uint64_t value);
  // Copies size bytes from nonoverlapping storage. A zero-size copy succeeds
  // without dereferencing data, so nullptr is valid in that case.
  bool WriteBytes(const void* data, size_t size);
  // Returns 1, 2, 4 or 8 for a valid varint62 value, and zero if out of range.
  static constexpr size_t GetVarInt62Len(uint64_t value) {
    if (value > ((uint64_t{1} << 62) - 1)) {
      return 0;
    }
    return value < (uint64_t{1} << 6)    ? 1
           : value < (uint64_t{1} << 14) ? 2
           : value < (uint64_t{1} << 30) ? 4
                                         : 8;
  }
  // Advances without writing; used to commit bytes filled by a shared codec.
  // Insufficient capacity returns false and leaves the cursor unchanged.
  bool Seek(size_t size);
  // Returns the total capacity supplied to the constructor.
  size_t capacity() const { return capacity_; }
  // Returns writable bytes remaining from the current cursor.
  size_t remaining() const { return capacity_ - position_; }
  // Returns the number of bytes committed by successful writes or Seek.
  size_t length() const { return position_; }
  // Returns the start of the borrowed buffer, without transferring ownership.
  // Only the first length() bytes are committed; Seek does not initialize them.
  char* data() { return data_; }

 private:
  char* data_;
  size_t capacity_;
  size_t position_ = 0;
};

}  // namespace base
#endif

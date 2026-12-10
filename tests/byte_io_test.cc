#include <array>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>

#include "base/byte_reader.h"
#include "base/byte_writer.h"

void Expect(bool condition) {
  if (!condition) {
    std::abort();
  }
}

// QUICHE exhausts the reader on these failures, without a sticky error flag.
void ExpectExhausted(base::ByteReader* reader, size_t size) {
  Expect(reader->pos() == size && reader->BytesRemaining() == 0 &&
         reader->IsDoneReading());
  uint8_t value = 123;
  Expect(!reader->ReadUInt8(&value) && value == 123);
  std::string_view empty;
  Expect(reader->ReadBytes(nullptr, 0) && reader->Seek(0) &&
         reader->ReadStringPiece(&empty, 0) && empty.empty());
  Expect(reader->ReadRemainingPayload().empty());
}

template <typename T>
void ExpectFixedWidthFailures(bool (base::ByteReader::*read)(T*),
                              std::string_view input) {
  // Cover every truncation, both at the start and after a successful read.
  for (size_t prefix : {size_t{0}, size_t{1}}) {
    for (size_t available = 0; available < sizeof(T); ++available) {
      base::ByteReader reader(input.data(), prefix + available);
      uint8_t first = 0;
      if (prefix != 0) {
        Expect(reader.ReadUInt8(&first) && first == 0x12);
      }
      T value = 123;
      Expect(!(reader.*read)(&value) && value == 123);
      ExpectExhausted(&reader, prefix + available);
      Expect(first == (prefix == 0 ? 0 : 0x12));
    }
  }
}

int main() {
  std::array<char, 20> bytes;
  bytes.fill('z');
  base::ByteWriter writer(15, bytes.data() + 1);
  Expect(writer.WriteUInt8(0x12));
  Expect(writer.WriteUInt16(0x3456));
  Expect(writer.WriteUInt32(0x789abcde));
  Expect(writer.WriteUInt64(0x0123456789abcdef));
  const std::string expected(
      "\x12\x34\x56\x78\x9a\xbc\xde\1\x23\x45\x67\x89\xab\xcd\xef", 15);
  Expect(std::string_view(writer.data(), writer.length()) == expected);
  Expect(!writer.WriteUInt8(0) && bytes.front() == 'z' && bytes[16] == 'z');
  base::ByteReader reader(std::string_view(writer.data(), writer.length()));
  uint8_t small = 0;
  uint16_t medium = 0;
  uint32_t large = 0;
  uint64_t largest = 0;
  Expect(reader.ReadUInt8(&small) && small == 0x12);
  Expect(reader.ReadUInt16(&medium) && medium == 0x3456);
  Expect(reader.ReadUInt32(&large) && large == 0x789abcde);
  Expect(reader.ReadUInt64(&largest) && largest == 0x0123456789abcdef);
  Expect(reader.IsDoneReading());
  ExpectFixedWidthFailures(&base::ByteReader::ReadUInt8, expected);
  ExpectFixedWidthFailures(&base::ByteReader::ReadUInt16, expected);
  ExpectFixedWidthFailures(&base::ByteReader::ReadUInt32, expected);
  ExpectFixedWidthFailures(&base::ByteReader::ReadUInt64, expected);
  for (size_t size = 0; size < 8; ++size) {
    const auto previous = bytes;
    base::ByteWriter short_writer(size, bytes.data() + 1);
    Expect(!short_writer.WriteUInt64(1) && short_writer.length() == 0);
    Expect(bytes == previous);
  }
  for (size_t prefix : {size_t{0}, size_t{1}}) {
    for (size_t available = 0; available < 4; ++available) {
      const size_t size = prefix + available;
      std::array<char, 4> output = {'a', 'b', 'c', 'd'};
      const auto before = output;
      base::ByteReader bytes_reader(expected.data(), size);
      Expect(bytes_reader.Seek(prefix));
      Expect(!bytes_reader.ReadBytes(output.data(), output.size()));
      Expect(output == before);
      ExpectExhausted(&bytes_reader, size);

      base::ByteReader view_reader(expected.data(), size);
      Expect(view_reader.Seek(prefix));
      std::string_view view = expected;
      Expect(!view_reader.ReadStringPiece(&view, 4));
      Expect(view.data() == expected.data() && view.size() == expected.size());
      ExpectExhausted(&view_reader, size);

      base::ByteReader seek_reader(expected.data(), size);
      Expect(seek_reader.Seek(prefix));
      Expect(!seek_reader.Seek(available + 1));
      ExpectExhausted(&seek_reader, size);
    }
  }
  for (uint64_t value :
       {uint64_t{0}, uint64_t{63}, uint64_t{64}, uint64_t{16383},
        uint64_t{16384}, (uint64_t{1} << 30) - 1, uint64_t{1} << 30,
        (uint64_t{1} << 62) - 1}) {
    base::ByteWriter encoded(8, bytes.data() + 1);
    Expect(encoded.WriteVarInt62(value));
    base::ByteReader decoded(
        std::string_view(encoded.data(), encoded.length()));
    Expect(decoded.ReadVarInt62(&largest) && largest == value);
    for (size_t size = 0; size < encoded.length(); ++size) {
      base::ByteReader truncated(bytes.data() + 1, size);
      largest = 999;
      Expect(!truncated.ReadVarInt62(&largest) && largest == 999 &&
             truncated.pos() == 0 && truncated.BytesRemaining() == size &&
             truncated.IsDoneReading() == (size == 0));
      std::array<char, 8> output;
      output.fill('x');
      const auto before = output;
      base::ByteWriter too_short(size, output.data());
      Expect(!too_short.WriteVarInt62(value) && output == before);
    }
  }
  // Unlike fixed-width failures, truncated varints retain readable bytes.
  base::ByteReader partial_varint("\0\xc0\1", 3);
  Expect(partial_varint.ReadUInt8(&small) && small == 0);
  largest = 999;
  Expect(!partial_varint.ReadVarInt62(&largest) && largest == 999 &&
         partial_varint.pos() == 1 && partial_varint.BytesRemaining() == 2 &&
         !partial_varint.IsDoneReading());
  Expect(partial_varint.ReadUInt8(&small) && small == 0xc0);
  base::ByteReader nonminimal("\x40\1", 2);
  Expect(nonminimal.ReadVarInt62(&largest) && largest == 1);
  base::ByteWriter quic(8, bytes.data());
  Expect(quic.WriteVarInt62(64) &&
         std::string_view(quic.data(), quic.length()) ==
             std::string("\x40\x40", 2));
  Expect(!quic.WriteVarInt62(uint64_t{1} << 62) && quic.length() == 2);
  base::ByteReader view_reader(expected);
  std::string_view view;
  Expect(view_reader.ReadStringPiece(&view, 3) &&
         view.data() == expected.data());
  Expect(!view_reader.ReadStringPiece(&view, 20) && view.size() == 3 &&
         view.data() == expected.data());
  ExpectExhausted(&view_reader, expected.size());
  base::ByteReader remaining_reader(expected);
  Expect(remaining_reader.Seek(3));
  Expect(remaining_reader.ReadRemainingPayload() ==
         std::string_view(expected).substr(3));
  // Empty views retain their position in non-null storage, including after a
  // failed read exhausts the reader. Null input must not use pointer
  // arithmetic.
  for (size_t position : {size_t{0}, size_t{3}, expected.size()}) {
    base::ByteReader positioned(expected);
    Expect(positioned.Seek(position));
    Expect(positioned.ReadStringPiece(&view, 0) && view.empty() &&
           view.data() == expected.data() + position &&
           positioned.pos() == position);
    const auto peek = positioned.PeekRemainingPayload();
    Expect(peek.data() == expected.data() + position &&
           peek.size() == expected.size() - position &&
           positioned.pos() == position);
    const auto remaining = positioned.ReadRemainingPayload();
    Expect(remaining.data() == peek.data() && remaining.size() == peek.size());
    Expect(positioned.ReadStringPiece(&view, 0) && view.empty() &&
           view.data() == expected.data() + expected.size());
    Expect(positioned.PeekRemainingPayload().data() ==
           expected.data() + expected.size());
    Expect(positioned.ReadRemainingPayload().data() ==
           expected.data() + expected.size());
  }
  Expect(view_reader.ReadStringPiece(&view, 0) && view.empty() &&
         view.data() == expected.data() + expected.size());
  for (const char* input :
       {static_cast<const char*>(nullptr), expected.data()}) {
    base::ByteReader zero_length(input, 0);
    view = expected;
    Expect(zero_length.ReadStringPiece(&view, 0) && view.empty() &&
           view.data() == input);
    const auto peek = zero_length.PeekRemainingPayload();
    const auto remaining = zero_length.ReadRemainingPayload();
    Expect(peek.empty() && peek.data() == input && remaining.empty() &&
           remaining.data() == input && zero_length.pos() == 0);
  }
  base::ByteReader empty(nullptr, 0);
  base::ByteWriter empty_writer(0, nullptr);
  Expect(empty.ReadBytes(nullptr, 0) && empty.Seek(0));
  Expect(empty.ReadRemainingPayload().empty() &&
         empty_writer.WriteBytes(nullptr, 0));
  Expect(std::string_view(empty_writer.data(), empty_writer.length()).empty());
  std::cout << "byte IO vectors, failure, unaligned and varint compatibility "
               "passed\n";
}

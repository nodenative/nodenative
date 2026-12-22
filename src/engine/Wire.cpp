#include "native/engine/Wire.hpp"

#include <algorithm>
#include <cstring>

namespace native::engine::wire {

namespace {

/// Appends a header and a body of bodySize bytes, padded to 8, and returns where the body starts
char *appendFrame(std::string &out, Kind kind, uint64_t sequence, uint64_t bodySize, uint16_t flags = 0) {
  const uint64_t size = sizeof(Header) + align8(bodySize);
  const size_t at = out.size();
  out.resize(at + size, '\0');
  const Header header{uint32_t(size), kind, flags, sequence};
  std::memcpy(out.data() + at, &header, sizeof(header));
  return out.data() + at + sizeof(Header);
}

template <typename T> bool readBody(const Frame &frame, T &out, std::string &error, const char *kind) {
  if (frame.bodySize < sizeof(T)) {
    error = std::string(kind) + " frame of " + std::to_string(frame.header.size) + " bytes: too small";
    return false;
  }
  std::memcpy(&out, frame.body, sizeof(T));
  return true;
}

bool fits(const Frame &frame, uint64_t size, std::string &error, const char *kind) {
  if (sizeof(Header) + size > frame.header.size) {
    error = std::string(kind) + " frame of " + std::to_string(frame.header.size) + " bytes, it needs " +
            std::to_string(sizeof(Header) + size);
    return false;
  }
  return true;
}

} // namespace

void appendHello(std::string &out, uint64_t session, std::string_view publisher, uint16_t recoveryPort) {
  char *body = appendFrame(out, Kind::Hello, 0, sizeof(Hello) + publisher.size());
  const Hello hello{Magic, Protocol, uint16_t(publisher.size()), session, recoveryPort, 0, 0};
  std::memcpy(body, &hello, sizeof(hello));
  std::memcpy(body + sizeof(hello), publisher.data(), publisher.size());
}

void appendName(std::string &out, uint32_t nameId, std::string_view name, const RecordInfo &info) {
  char *body = appendFrame(out, Kind::Name, 0, sizeof(Name) + name.size() + info.type.size());
  const Name header{nameId,
                    info.version,
                    info.id,
                    info.size,
                    info.dims,
                    info.dimsOffset,
                    uint16_t(name.size()),
                    uint16_t(info.type.size())};
  std::memcpy(body, &header, sizeof(header));
  std::memcpy(body + sizeof(header), name.data(), name.size());
  std::memcpy(body + sizeof(header) + name.size(), info.type.data(), info.type.size());
}

void appendSymbol(std::string &out, uint64_t index, const RecordInfo &info, const void *record, uint32_t size) {
  char *body = appendFrame(out, Kind::Symbol, 0, sizeof(Symbol) + size);
  const Symbol header{index, info.id, info.version, info.size, size, 0};
  std::memcpy(body, &header, sizeof(header));
  std::memcpy(body + sizeof(header), record, size);
}

void appendMessage(std::string &out,
                   uint64_t sequence,
                   uint32_t nameId,
                   uint64_t symbol,
                   const void *record,
                   uint32_t size,
                   uint16_t flags) {
  char *body = appendFrame(out, Kind::Message, sequence, sizeof(Message) + size, flags);
  const Message header{nameId, size, symbol};
  std::memcpy(body, &header, sizeof(header));
  std::memcpy(body + sizeof(header), record, size);
}

void appendHeartbeat(std::string &out, uint64_t lastSequence, uint16_t flags) {
  char *body = appendFrame(out, Kind::Heartbeat, 0, sizeof(Heartbeat), flags);
  std::memcpy(body, &lastSequence, sizeof(lastSequence));
}

void appendSnapshot(std::string &out) { appendFrame(out, Kind::Snapshot, 0, 0); }

uint32_t appendPart(std::string &out, uint64_t id, std::span<const std::byte> whole, uint32_t offset, size_t partSize) {
  const size_t room = (partSize - sizeof(Header) - sizeof(Part)) & ~size_t(7); // the next piece starts aligned
  const uint32_t count = uint32_t(std::min(room, whole.size() - offset));
  char *body = appendFrame(out, Kind::Part, 0, sizeof(Part) + count);
  const Part part{id, uint32_t(whole.size()), offset};
  std::memcpy(body, &part, sizeof(part));
  std::memcpy(body + sizeof(part), whole.data() + offset, count);
  return count;
}

ReadResult readFrame(std::span<const std::byte> data, size_t &offset, Frame &frame, std::string &error) {
  if (data.size() - offset < sizeof(Header)) {
    return ReadResult::Incomplete;
  }
  Header header;
  std::memcpy(&header, data.data() + offset, sizeof(header));
  if (header.size < sizeof(Header) || header.size % 8 != 0 || header.size > MaxFrameSize) {
    error = "a frame of " + std::to_string(header.size) + " bytes: from 16 to 64 MiB, a multiple of 8";
    return ReadResult::Invalid;
  }
  if (header.kind < Kind::Hello || header.kind > Kind::Part) {
    error = "a frame of unknown kind " + std::to_string(uint16_t(header.kind));
    return ReadResult::Invalid;
  }
  if (data.size() - offset < header.size) {
    return ReadResult::Incomplete;
  }
  frame.header = header;
  frame.body = data.data() + offset + sizeof(Header);
  frame.bodySize = header.size - uint32_t(sizeof(Header));
  offset += header.size;
  return ReadResult::Ok;
}

bool readHello(const Frame &frame, HelloView &out, std::string &error) {
  Hello hello;
  if (!readBody(frame, hello, error, "Hello") || !fits(frame, sizeof(Hello) + hello.nameLength, error, "Hello")) {
    return false;
  }
  if (hello.magic != Magic || hello.protocol != Protocol) {
    error = "not a nodenative publisher, or another protocol: magic " + std::to_string(hello.magic) + ", protocol " +
            std::to_string(hello.protocol);
    return false;
  }
  out.session = hello.session;
  out.recoveryPort = hello.recoveryPort;
  out.publisher = {reinterpret_cast<const char *>(frame.body) + sizeof(Hello), hello.nameLength};
  return true;
}

bool readName(const Frame &frame, NameView &out, std::string &error) {
  if (!readBody(frame, out.name, error, "Name") ||
      !fits(frame, sizeof(Name) + out.name.nameLength + out.name.typeLength, error, "Name")) {
    return false;
  }
  if (out.name.dims > MaxDims) {
    error = "Name frame with " + std::to_string(out.name.dims) + " arrays, at most 8";
    return false;
  }
  const char *text = reinterpret_cast<const char *>(frame.body) + sizeof(Name);
  out.text = {text, out.name.nameLength};
  out.type = {text + out.name.nameLength, out.name.typeLength};
  return true;
}

bool readSymbol(const Frame &frame, SymbolView &out, std::string &error) {
  if (!readBody(frame, out.symbol, error, "Symbol") ||
      !fits(frame, sizeof(Symbol) + out.symbol.size, error, "Symbol")) {
    return false;
  }
  out.record = frame.body + sizeof(Symbol);
  return true;
}

bool readMessage(const Frame &frame, MessageView &out, std::string &error) {
  if (!readBody(frame, out.message, error, "Message") ||
      !fits(frame, sizeof(Message) + out.message.size, error, "Message")) {
    return false;
  }
  out.record = frame.body + sizeof(Message);
  return true;
}

bool readHeartbeat(const Frame &frame, Heartbeat &out, std::string &error) {
  return readBody(frame, out, error, "Heartbeat");
}

bool readPart(const Frame &frame, PartView &out, std::string &error) {
  if (!readBody(frame, out.part, error, "Part")) {
    return false;
  }
  const Part &part = out.part;
  if (part.total < sizeof(Header) || part.total % 8 != 0 || part.total > MaxFrameSize || part.offset % 8 != 0 ||
      part.offset >= part.total) {
    error = "Part frame of a frame of " + std::to_string(part.total) + " bytes at " + std::to_string(part.offset) +
            ": a frame from 16 bytes to 64 MiB, a multiple of 8, and a piece inside it from a multiple of 8";
    return false;
  }
  // The padding of the last piece is not in the frame: its bytes end at total
  const uint32_t count = std::min(frame.bodySize - uint32_t(sizeof(Part)), part.total - part.offset);
  if (count == 0) {
    error = "Part frame without bytes";
    return false;
  }
  out.bytes = {frame.body + sizeof(Part), count};
  return true;
}

} // namespace native::engine::wire

#include "native/engine/Wire.hpp"

#include <algorithm>
#include <cstring>

namespace native::engine::wire {

namespace {

/// Appends a frame: its header, the body of bodySize bytes that write(body) fills, then zeros up to a multiple of 8.
/// The string grows without filling its new bytes first (resize() would): each byte is written once.
template <typename Write>
void appendFrame(std::string &out, Kind kind, uint64_t sequence, uint64_t bodySize, uint16_t flags, Write &&write) {
  const uint64_t size = sizeof(Header) + align8(bodySize);
  const size_t at = out.size();
  out.resize_and_overwrite(at + size, [&](char *data, size_t n) noexcept {
    char *frame = data + at;
    // The padding is in the last 8 bytes: zeros first, the header or the body overwrite the rest
    std::memset(frame + size - 8, 0, 8);
    const Header header{uint32_t(size), kind, flags, sequence};
    std::memcpy(frame, &header, sizeof(header));
    write(frame + sizeof(Header));
    return n;
  });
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

void appendHello(std::string &out,
                 uint64_t session,
                 std::string_view publisher,
                 uint16_t recoveryPort,
                 std::span<const SymbolLevel> levels,
                 uint32_t identity) {
  const Hello hello{Magic,   Protocol, uint16_t(publisher.size()), session, recoveryPort, uint16_t(levels.size()),
                    identity};
  // The levels after the name, aligned to 8
  const uint64_t levelsAt = sizeof(Hello) + align8(publisher.size());
  const uint64_t size = levels.empty() ? sizeof(Hello) + publisher.size() : levelsAt + levels.size_bytes();
  appendFrame(out, Kind::Hello, 0, size, 0, [&](char *body) {
    std::memcpy(body, &hello, sizeof(hello));
    std::memcpy(body + sizeof(hello), publisher.data(), publisher.size());
    if (!levels.empty()) {
      std::memset(body + sizeof(hello) + publisher.size(), 0, levelsAt - sizeof(hello) - publisher.size());
      std::memcpy(body + levelsAt, levels.data(), levels.size_bytes());
    }
  });
}

namespace {

template <typename T> char *put(char *p, const std::vector<T> &items) {
  if (!items.empty()) { // an empty vector may have no data: memcpy's pointers are non-null (glibc)
    std::memcpy(p, items.data(), items.size() * sizeof(T));
  }
  return p + items.size() * sizeof(T);
}

} // namespace

void appendName(
    std::string &out, uint32_t nameId, std::string_view name, const RecordInfo &info, const NameRefsOut *refs) {
  const Name header{nameId,
                    info.version,
                    info.id,
                    info.size,
                    info.dims,
                    info.dimsOffset,
                    uint16_t(name.size()),
                    uint16_t(info.type.size())};
  // The refs after the texts, aligned to 8
  const uint64_t texts = sizeof(Name) + name.size() + info.type.size();
  const uint64_t refsAt = align8(texts);
  const bool withRefs = refs != nullptr && !refs->tables.empty();
  const uint64_t size =
      !withRefs ? texts
                : refsAt + sizeof(NameRefs) + (refs->refs.size() + refs->tableRefs.size()) * sizeof(NameRef) +
                      refs->tables.size() * sizeof(NameTable) + refs->levels.size() * sizeof(SymbolLevel);
  appendFrame(out, Kind::Name, 0, size, 0, [&](char *body) {
    std::memcpy(body, &header, sizeof(header));
    std::memcpy(body + sizeof(header), name.data(), name.size());
    std::memcpy(body + sizeof(header) + name.size(), info.type.data(), info.type.size());
    if (withRefs) {
      std::memset(body + texts, 0, refsAt - texts);
      const NameRefs counts{uint32_t(refs->refs.size()), uint32_t(refs->tables.size()),
                            uint32_t(refs->tableRefs.size()), uint32_t(refs->levels.size())};
      char *p = body + refsAt;
      std::memcpy(p, &counts, sizeof(counts));
      p = put(p + sizeof(counts), refs->refs);
      p = put(p, refs->tables);
      p = put(p, refs->tableRefs);
      put(p, refs->levels);
    }
  });
}

void appendSymbol(std::string &out,
                  uint64_t index,
                  const RecordInfo &info,
                  const void *record,
                  uint32_t size,
                  uint32_t filled,
                  uint64_t type) {
  const Symbol header{index, type != 0 ? type : info.id, info.version, info.size, size, filled};
  appendFrame(out, Kind::Symbol, 0, sizeof(Symbol) + size, 0, [&](char *body) {
    std::memcpy(body, &header, sizeof(header));
    std::memcpy(body + sizeof(header), record, size);
  });
}

void appendMessage(std::string &out,
                   uint64_t sequence,
                   uint32_t nameId,
                   uint64_t symbol,
                   const void *record,
                   uint32_t size,
                   uint16_t flags) {
  const Message header{nameId, size, symbol};
  appendFrame(out, Kind::Message, sequence, sizeof(Message) + size, flags, [&](char *body) {
    std::memcpy(body, &header, sizeof(header));
    std::memcpy(body + sizeof(header), record, size);
  });
}

void appendHeartbeat(std::string &out, uint64_t lastSequence, uint16_t flags) {
  appendFrame(out, Kind::Heartbeat, 0, sizeof(Heartbeat), flags,
              [&](char *body) { std::memcpy(body, &lastSequence, sizeof(lastSequence)); });
}

void appendSnapshot(std::string &out) {
  appendFrame(out, Kind::Snapshot, 0, 0, 0, [](char *) {});
}

uint32_t appendPart(std::string &out, uint64_t id, std::span<const std::byte> whole, uint32_t offset, size_t partSize) {
  const size_t room = (partSize - sizeof(Header) - sizeof(Part)) & ~size_t(7); // the next piece starts aligned
  const uint32_t count = uint32_t(std::min(room, whole.size() - offset));
  const Part part{id, uint32_t(whole.size()), offset};
  appendFrame(out, Kind::Part, 0, sizeof(Part) + count, 0, [&](char *body) {
    std::memcpy(body, &part, sizeof(part));
    std::memcpy(body + sizeof(part), whole.data() + offset, count);
  });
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
  out.levelCount = hello.levels;
  out.identity = hello.identity;
  if (hello.levels != 0) {
    const uint64_t levelsAt = sizeof(Hello) + align8(hello.nameLength);
    if (hello.levels > MaxSymbolLevels || hello.identity >= hello.levels) {
      error = "Hello frame with " + std::to_string(hello.levels) + " symbol levels, identity " +
              std::to_string(hello.identity) + ": at most " + std::to_string(MaxSymbolLevels) +
              ", and the identity one of them";
      return false;
    }
    if (!fits(frame, levelsAt + hello.levels * sizeof(SymbolLevel), error, "Hello")) {
      return false;
    }
    out.levels = frame.body + levelsAt;
  }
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
  out.refCount = out.tableCount = out.tableRefCount = out.levelCount = 0;
  out.refs = nullptr;
  // The refs, if the frame goes on after the texts (older publishers: only the padding)
  const uint64_t refsAt = align8(sizeof(Name) + out.name.nameLength + out.name.typeLength);
  if (refsAt + sizeof(NameRefs) > frame.bodySize) {
    return true;
  }
  NameRefs counts;
  std::memcpy(&counts, frame.body + refsAt, sizeof(counts));
  if (counts.count > MaxNameRefs || counts.tables > MaxNameRefs || counts.tableRefs > MaxNameRefs ||
      counts.levels > counts.tables * MaxSymbolLevels) {
    error = "Name frame with " + std::to_string(counts.count) + " symbol ID fields, " + std::to_string(counts.tables) +
            " tables of " + std::to_string(counts.tableRefs) + " fields and " + std::to_string(counts.levels) +
            " levels: at most " + std::to_string(MaxNameRefs) + " fields of each, tables, and " +
            std::to_string(MaxSymbolLevels) + " levels a table";
    return false;
  }
  if (!fits(frame,
            refsAt + sizeof(NameRefs) + (uint64_t(counts.count) + counts.tableRefs) * sizeof(NameRef) +
                uint64_t(counts.tables) * sizeof(NameTable) + uint64_t(counts.levels) * sizeof(SymbolLevel),
            error, "Name")) {
    return false;
  }
  NameView view = out;
  view.refCount = counts.count;
  view.tableCount = counts.tables;
  view.tableRefCount = counts.tableRefs;
  view.levelCount = counts.levels;
  view.refs = frame.body + refsAt + sizeof(NameRefs);
  const auto badRef = [&](const NameRef &ref, int32_t dims) {
    return ref.table >= view.tableCount || ref.dim < -1 || ref.dim >= dims;
  };
  for (uint32_t i = 0; i < view.refCount; ++i) {
    if (const NameRef ref = view.ref(i); badRef(ref, int32_t(out.name.dims))) {
      error = "Name frame: symbol ID field " + std::to_string(i) + " has table " + std::to_string(ref.table) + " of " +
              std::to_string(view.tableCount) + ", array " + std::to_string(ref.dim) + " of " +
              std::to_string(out.name.dims);
      return false;
    }
  }
  for (uint32_t i = 0; i < view.tableCount; ++i) {
    const NameTable table = view.table(i);
    if (table.levelCount == 0 || table.levelCount > MaxSymbolLevels || table.identity >= table.levelCount ||
        uint64_t(table.firstLevel) + table.levelCount > view.levelCount ||
        uint64_t(table.firstRef) + table.refCount > view.tableRefCount) {
      error = "Name frame: table " + std::to_string(i) + " has levels " + std::to_string(table.firstLevel) + " to " +
              std::to_string(uint64_t(table.firstLevel) + table.levelCount) + " of " + std::to_string(view.levelCount) +
              ", identity " + std::to_string(table.identity) + ", fields " + std::to_string(table.firstRef) + " to " +
              std::to_string(uint64_t(table.firstRef) + table.refCount) + " of " + std::to_string(view.tableRefCount) +
              ": from 1 to " + std::to_string(MaxSymbolLevels) + " levels, the identity one of them";
      return false;
    }
    for (uint32_t r = 0; r < table.refCount; ++r) {
      // A symbol has its arrays in the dims of its type: any of MaxDims
      if (const NameRef ref = view.tableRef(table.firstRef + r); badRef(ref, int32_t(MaxDims))) {
        error = "Name frame: symbol ID field " + std::to_string(r) + " of table " + std::to_string(i) + " has table " +
                std::to_string(ref.table) + " of " + std::to_string(view.tableCount) + ", array " +
                std::to_string(ref.dim) + " of " + std::to_string(MaxDims);
        return false;
      }
    }
  }
  out = view;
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

#pragma once

#include "Record.hpp"

#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

/// The frames that the network nodes send (TcpPublisher, UdpPublisher) and read (TcpSubscriber, UdpSubscriber):
/// records as they are in memory, little endian, with a header. A TCP connection is a stream of frames; a UDP
/// datagram holds whole frames.
///
/// Every frame starts with a Header and is a multiple of 8 bytes, so the records in it stay aligned to 8 when frames
/// follow each other in an aligned buffer. The publisher numbers its Message frames 1, 2, 3...: the same sequence for
/// every connection and for UDP, so that a subscriber sees the messages it missed. The other frames have the sequence
/// 0.
///
///   Hello       first frame of a TCP connection; UDP: with each announcement. The session changes when the publisher
///               starts again, so a subscriber starts its sequence and its names and symbols again. It has the levels
///               of the publisher's symbol type, so a subscriber of a parent type reads its symbols.
///   Name        a message name and its type: the publisher's number for it, the type ID and version, the sizes;
///               then, when the publisher has symbols, the tables its SymbolRef fields name (NameRefs)
///   Symbol      a symbol of the publisher's table: its index there and its record, so a subscriber finds or adds
///               the same symbol in its own table. filled: the bytes of the struct that the publisher's table filled
///               (SymbolStore::filled()), the rest is 0 and not set; sent again when more is filled. Its type names
///               the table: the one of the symbols of the messages, or one that SymbolRef fields name
///   Message     a message: the number of its name, the index of its symbol, the record with its arrays compacted
///   Heartbeat   the sequence of the last Message, sent when there is nothing else to send
///   Snapshot    the only frame a subscriber sends: a TcpSubscriber with snapshot asks for the latest values after it
///               connects. Only a header.
///   Part        a piece of a frame larger than a datagram (QUIC's, or maxDatagram), alone in its datagram. The pieces
///               of a frame go one after the other, in order: the subscriber puts them together, and handles the frame
///               when it has all.
///               A piece lost loses the frame (a Message: a gap). An older subscriber counts the datagram as invalid.
///
/// Conflation: a Message with the flag Conflated is the latest message of its name and symbol, with the sequence it
/// had, sent instead of the messages a slow TCP subscriber would have waited for, or in the snapshot of a UDP recovery.
/// Its sequence is not checked for gaps. A Heartbeat with the flag Conflated ends such a run: the subscriber has the
/// latest value of every name and symbol up to its lastSequence (TCP: the stream goes on from there). The answer to a
/// Snapshot is such a run, in the stream of the connection.
///
/// A publisher sends the Name of a message name, and the Symbol of a symbol, before the first Message with them: on
/// each TCP connection, and again every announcement interval on UDP for subscribers that start later.

namespace native::engine::wire {

inline constexpr uint32_t Magic = 0x5757'4E4E; ///< "NNWW"
inline constexpr uint16_t Protocol = 1;
/// The largest frame a reader accepts
inline constexpr uint32_t MaxFrameSize = 64u << 20;
/// Message::symbol and Symbol::index for a message without symbol
inline constexpr uint64_t NoSymbol = UINT64_MAX;

enum class Kind : uint16_t { Hello = 1, Name = 2, Symbol = 3, Message = 4, Heartbeat = 5, Snapshot = 6, Part = 7 };

/// Header::flags
inline constexpr uint16_t Conflated = 1;

struct Header {
  uint32_t size; ///< of the frame, the header included: a multiple of 8
  Kind kind;
  uint16_t flags;    ///< Conflated, or 0
  uint64_t sequence; ///< Message: 1, 2, 3... of the publisher; 0 for the other kinds
};

struct Hello {
  uint32_t magic;
  uint16_t protocol;
  uint16_t nameLength;   ///< of the publisher's name, which follows
  uint64_t session;      ///< random, new at each start of the publisher
  uint16_t recoveryPort; ///< UDP: the TCP port that sends the latest values (a snapshot) after a gap, 0 for none
  uint16_t levels;       ///< SymbolLevel of the publisher's table that follow the name, aligned to 8; 0: none (older)
  uint32_t identity;     ///< which of the levels tells the symbols apart
};

struct Name {
  uint32_t nameId; ///< the publisher's number of the message name, used by the Message frames
  uint32_t version;
  uint64_t type;      ///< TypeId
  uint32_t fixedSize; ///< of the publisher's struct
  uint32_t dims;
  uint32_t dimsOffset;
  uint16_t nameLength; ///< the name then the type text follow
  uint16_t typeLength;
};

/// After the texts of a Name, aligned to 8, when the publisher has symbols, and the message type or the symbols have
/// SymbolRef fields (detail::symbolRefPlaces()): NameRefs, the NameRef of the message's fields, the NameTable, the
/// NameRef of the tables' fields, then the SymbolLevel of all the tables. Each NameRef names the publisher's table that
/// its IDs are of, whose symbols come in the Symbol frames of its type. The tables: those the message's fields name,
/// the one of the messages' symbols if its symbols have SymbolRef fields, and those that the fields of their symbols
/// name. Older readers read no further than the texts.
struct NameRefs {
  uint32_t count;     ///< NameRef of the message
  uint32_t tables;    ///< NameTable
  uint32_t tableRefs; ///< NameRef of the tables
  uint32_t levels;    ///< SymbolLevel, of all the tables
};
struct NameRef {
  uint32_t offset; ///< of the first value, in the struct or in an element of the array dim
  uint32_t count;  ///< values one after the other
  int32_t dim;     ///< -1: in the struct
  uint32_t table;  ///< index of its NameTable
};
/// A table of the publisher: the type of the Symbol frames of its symbols; its levels, from its type to the root
/// (symbolLevels()), and the one that tells its symbols apart (identityLevel()), as the Hello has them for the table of
/// the messages' symbols; the SymbolRef fields of its symbols
struct NameTable {
  uint64_t frames;     ///< Symbol::type of its symbols: its TypeId, or refFramesType() of it
  uint32_t firstLevel; ///< index of its first SymbolLevel
  uint16_t levelCount;
  uint16_t identity; ///< index in its levels
  uint32_t firstRef; ///< index of its first NameRef, in those of the tables
  uint32_t refCount;
};
/// The most NameRef, and NameTable, a reader accepts in a Name
inline constexpr uint32_t MaxNameRefs = 4096;
/// The type of the Symbol frames of a table that only SymbolRef fields name: not its TypeId, so that older subscribers,
/// which read every Symbol frame as a symbol of the messages, find no type in common with their table and skip them
inline constexpr uint64_t refFramesType(uint64_t type) { return type ^ 0x9e3779b97f4a7c15ULL; }

struct Symbol {
  uint64_t index; ///< in the publisher's table
  uint64_t type;  ///< TypeId of the table, or refFramesType() of it (NameTable)
  uint32_t version;
  uint32_t fixedSize; ///< of the publisher's struct
  uint32_t size;      ///< of the record that follows, its arrays compacted
  uint32_t filled;    ///< bytes of the struct that are set; 0: all of them (older publishers)
};

struct Message {
  uint32_t nameId;
  uint32_t size;   ///< of the record that follows, its arrays compacted
  uint64_t symbol; ///< index in the publisher's table, or NoSymbol
};

struct Heartbeat {
  uint64_t lastSequence;
};

struct Part {
  uint64_t id;     ///< the publisher's number of the frame in parts: 1, 2, 3... on each connection
  uint32_t total;  ///< bytes of the whole frame
  uint32_t offset; ///< of this piece in the frame, a multiple of 8; its bytes follow, up to the end of the Part
};

static_assert(sizeof(Header) == 16 && sizeof(Hello) == 24 && sizeof(Name) == 32 && sizeof(Symbol) == 32 &&
              sizeof(Message) == 16 && sizeof(Heartbeat) == 8 && sizeof(Part) == 16 && sizeof(NameRefs) == 16 &&
              sizeof(NameRef) == 16 && sizeof(NameTable) == 24);

// Writing: each appends one frame

/// levels: symbolLevels() of the publisher's table, identity: identityLevel()
void appendHello(std::string &out,
                 uint64_t session,
                 std::string_view publisher,
                 uint16_t recoveryPort = 0,
                 std::span<const SymbolLevel> levels = {},
                 uint32_t identity = 0);
/// The tables of SymbolRef fields after the texts of a Name (NameRefs): none for a publisher without symbols
struct NameRefsOut {
  std::vector<NameRef> refs; ///< of the message
  std::vector<NameTable> tables;
  std::vector<NameRef> tableRefs;
  std::vector<SymbolLevel> levels;
};
void appendName(std::string &out,
                uint32_t nameId,
                std::string_view name,
                const RecordInfo &info,
                const NameRefsOut *refs = nullptr);
/// filled: the bytes of the struct that are set, 0 for all. type: of the frame, 0 for info.id.
void appendSymbol(std::string &out,
                  uint64_t index,
                  const RecordInfo &info,
                  const void *record,
                  uint32_t size,
                  uint32_t filled = 0,
                  uint64_t type = 0);
void appendMessage(std::string &out,
                   uint64_t sequence,
                   uint32_t nameId,
                   uint64_t symbol,
                   const void *record,
                   uint32_t size,
                   uint16_t flags = 0);
void appendHeartbeat(std::string &out, uint64_t lastSequence, uint16_t flags = 0);
void appendSnapshot(std::string &out);
/// A piece of the frame whole (aligned to 8): its bytes from offset, as many as fit in a Part of at most partSize
/// bytes. Returns how many went.
uint32_t appendPart(std::string &out, uint64_t id, std::span<const std::byte> whole, uint32_t offset, size_t partSize);

// Reading

/// A frame in a buffer. body is aligned to 8 if the buffer and the frames before it are.
struct Frame {
  Header header;
  const std::byte *body;
  uint32_t bodySize;
};

enum class ReadResult { Ok, Incomplete, Invalid };

/// The frame at offset, which then moves after it. Incomplete: data ends inside the frame (TCP: read more). Invalid: a
/// size that is not a multiple of 8, too small or above MaxFrameSize, or an unknown kind; error says which.
ReadResult readFrame(std::span<const std::byte> data, size_t &offset, Frame &frame, std::string &error);

struct HelloView {
  uint64_t session;
  uint16_t recoveryPort;
  std::string_view publisher;
  uint16_t levelCount = 0; ///< of the publisher's table, 0 from older publishers
  uint32_t identity = 0;
  const std::byte *levels = nullptr;

  SymbolLevel level(uint32_t i) const {
    SymbolLevel level;
    std::memcpy(&level, levels + i * sizeof(SymbolLevel), sizeof(level));
    return level;
  }
};
struct NameView {
  Name name;
  std::string_view text; ///< the message name
  std::string_view type;
  /// After the texts (NameRefs): none from older publishers, and from those without symbols. readName() checked that
  /// each ref has a table, and each table its levels and refs.
  uint32_t refCount = 0, tableCount = 0, tableRefCount = 0, levelCount = 0;
  const std::byte *refs = nullptr;

  NameRef ref(uint32_t i) const { return at<NameRef>(sizeof(NameRef) * i); }
  NameTable table(uint32_t i) const { return at<NameTable>(tablesAt() + sizeof(NameTable) * i); }
  /// i from 0 to tableRefCount
  NameRef tableRef(uint32_t i) const { return at<NameRef>(tableRefsAt() + sizeof(NameRef) * i); }
  SymbolLevel level(uint32_t i) const {
    return at<SymbolLevel>(tableRefsAt() + sizeof(NameRef) * tableRefCount + sizeof(SymbolLevel) * i);
  }

private:
  size_t tablesAt() const { return sizeof(NameRef) * refCount; }
  size_t tableRefsAt() const { return tablesAt() + sizeof(NameTable) * tableCount; }
  template <typename T> T at(size_t offset) const {
    T value;
    std::memcpy(&value, refs + offset, sizeof(value));
    return value;
  }
};
struct SymbolView {
  Symbol symbol;
  const std::byte *record;
};
struct MessageView {
  Message message;
  const std::byte *record;
};
struct PartView {
  Part part;
  std::span<const std::byte> bytes; ///< of the piece
};

/// The body of a frame of that kind; false (and error) if it doesn't hold what its header says
bool readHello(const Frame &frame, HelloView &out, std::string &error);
bool readName(const Frame &frame, NameView &out, std::string &error);
bool readSymbol(const Frame &frame, SymbolView &out, std::string &error);
bool readMessage(const Frame &frame, MessageView &out, std::string &error);
bool readHeartbeat(const Frame &frame, Heartbeat &out, std::string &error);
/// Also checks the whole frame's size, and that the piece is inside it
bool readPart(const Frame &frame, PartView &out, std::string &error);

} // namespace native::engine::wire

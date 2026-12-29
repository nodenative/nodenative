#pragma once

// The IPC of kdb+, what q sends and receives on a connection: the messages, the objects they carry and how q compresses
// them. What the kdb nodes read and write, without a server. Internal: not installed with the headers.
//
// Little endian only: q writes in the byte order of its machine, and every machine it runs on is little endian.
// A message is at most 2 GiB (capabilities up to 3 of the handshake).

#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

namespace native::engine::kdb {

/// The types of q's objects. An atom has the type of its vector, negated in the message: -7 is a long.
enum class Type : int8_t {
  List = 0, ///< a general list: objects of any type
  Boolean = 1,
  Guid = 2, ///< 16 bytes
  Byte = 4,
  Short = 5,
  Int = 6,
  Long = 7,
  Real = 8,  ///< float
  Float = 9, ///< double
  Char = 10,
  Symbol = 11,    ///< text that ends with a '\0'
  Timestamp = 12, ///< nanoseconds since 2000-01-01
  Month = 13,     ///< months since 2000-01
  Date = 14,      ///< days since 2000-01-01
  Datetime = 15,  ///< days since 2000-01-01, a double
  Timespan = 16,  ///< nanoseconds
  Minute = 17,
  Second = 18,
  Time = 19, ///< milliseconds
  Table = 98,
  Dict = 99,
  Lambda = 100, ///< a function: its context and its text
  Unary = 101,  ///< a primitive of q: its code. Unary 0 is the generic null, `::`
  Binary = 102,
  Ternary = 103,
  Projection = 104,  ///< a function and some of its arguments
  Composition = 105, ///< functions
  Each = 106,        ///< an iterator and its function: '
  Over = 107,        ///< /
  Scan = 108,        ///< \  (a backslash)
  EachPrior = 109,   ///< ':
  EachRight = 110,   ///< /:
  EachLeft = 111,    ///< \:  (a backslash and a colon)
  SortedDict = 127,  ///< a dict with the attribute sorted
  Error = -128,      ///< text that ends with a '\0'
};

/// The attribute of a vector or a list
enum class Attribute : uint8_t { None = 0, Sorted = 1, Unique = 2, Parted = 3, Grouped = 4 };

enum class MessageType : uint8_t { Async = 0, Sync = 1, Response = 2 };

constexpr size_t HeaderSize = 8;

/// The width of an item of a vector, or of an atom, of a type: 0 for the others (symbols too)
constexpr size_t widthOf(Type type) {
  constexpr uint8_t Widths[20] = {0, 1, 16, 0, 1, 2, 4, 8, 4, 8, 1, 0, 8, 4, 4, 8, 8, 4, 4, 4};
  const int t = int(type);
  return t >= 0 && t < 20 ? Widths[t] : 0;
}

/// The letter of a type in meta: 'j' for a long, ' ' for a general list or a type without one
char codeOf(Type type);
/// "float (f)", from a letter of meta: 'C' a string, ' ' any
std::string describeType(char code);

/// The first 8 bytes of a message
struct Header {
  MessageType type = MessageType::Async;
  bool compressed = false;
  uint32_t size = 0; ///< of the whole message, its header included
};
/// The header of a message, from its first 8 bytes. Throws std::runtime_error for one that q doesn't send.
Header readHeader(std::span<const std::byte> bytes);

/// An object of a message: a view into its bytes, valid as long as they are. readMessage() checks all of them first,
/// so that an object and the ones in it are within the message. Accessors don't check the type: test it first.
class Object {
public:
  /// The type; an atom's is the one of its vector, and isAtom() is true
  Type type() const { return _type; }
  bool isAtom() const { return _atom; }
  Attribute attribute() const { return _attribute; }
  /// The count of q: the items of a vector or a general list, the rows of a table, the keys of a dict, the parts of a
  /// projection or a composition; 1 for the others
  uint32_t size() const { return _size; }

  /// Item i of a vector of a fixed width, or with i = 0 the value of an atom (Unary, Binary and Ternary: the code of
  /// the primitive, a uint8_t). T has the width of the type.
  template <class T> T at(size_t i) const {
    static_assert(std::is_trivially_copyable_v<T>);
    T value;
    std::memcpy(&value, _data + i * sizeof(T), sizeof(T));
    return value;
  }
  /// The items of a vector of a fixed width, size() * widthOf(type()) bytes
  const std::byte *data() const { return _data; }
  /// The text of a symbol atom, an error, a char vector or a char atom; of a lambda, its source. Empty for the others.
  std::string_view text() const;

  /// The items of a symbol vector, in order
  class Symbols;
  Symbols symbols() const;
  /// The objects in this one, in order: the items of a general list, a projection or a composition; the keys and the
  /// values of a dict; the dict of a table (flip); the text of a lambda (a char vector); the function of an iterator
  /// (Each...). None for atoms and vectors.
  class Objects;
  Objects objects() const;
  /// Of a dict (Dict or SortedDict): its keys and its values. Of a table: its column names (a symbol vector) and its
  /// columns (a general list of vectors and lists, of size() items each).
  Object keys() const;
  Object values() const;

  /// All its bytes in the message
  std::span<const std::byte> bytes() const { return {_begin, size_t(_end - _begin)}; }

private:
  friend class Reader;
  const std::byte *_begin = nullptr; ///< its type
  const std::byte *_data = nullptr;  ///< its first item, or its first object
  const std::byte *_end = nullptr;
  uint32_t _size = 0;
  uint32_t _objects = 0; ///< the objects in it, the first at _data
  Type _type = Type::List;
  Attribute _attribute = Attribute::None;
  bool _atom = false;
};

class Object::Symbols {
public:
  class iterator {
  public:
    using value_type = std::string_view;
    using difference_type = std::ptrdiff_t;
    std::string_view operator*() const { return {reinterpret_cast<const char *>(_at), _size}; }
    iterator &operator++();
    iterator operator++(int) {
      iterator before = *this;
      ++*this;
      return before;
    }
    bool operator==(const iterator &other) const { return _left == other._left; }

  private:
    friend class Symbols;
    iterator(const std::byte *at, uint32_t left);
    const std::byte *_at = nullptr;
    size_t _size = 0;
    uint32_t _left = 0;
  };
  iterator begin() const { return {_at, _count}; }
  iterator end() const { return {_at, 0}; }
  uint32_t size() const { return _count; }

private:
  friend class Object;
  Symbols(const std::byte *at, uint32_t count) : _at(at), _count(count) {}
  const std::byte *_at;
  uint32_t _count;
};

class Object::Objects {
public:
  class iterator {
  public:
    using value_type = Object;
    using difference_type = std::ptrdiff_t;
    const Object &operator*() const { return _object; }
    const Object *operator->() const { return &_object; }
    iterator &operator++();
    iterator operator++(int) {
      iterator before = *this;
      ++*this;
      return before;
    }
    bool operator==(const iterator &other) const { return _left == other._left; }

  private:
    friend class Objects;
    iterator(const std::byte *at, const std::byte *end, uint32_t left);
    Object _object;
    const std::byte *_end = nullptr;
    uint32_t _left = 0;
  };
  iterator begin() const { return {_at, _end, _count}; }
  iterator end() const { return {_end, _end, 0}; }
  uint32_t size() const { return _count; }
  /// Object i: reads the ones before it
  Object operator[](uint32_t i) const;

private:
  friend class Object;
  Objects(const std::byte *at, const std::byte *end, uint32_t count) : _at(at), _end(end), _count(count) {}
  const std::byte *_at;
  const std::byte *_end;
  uint32_t _count;
};

inline Object::Symbols Object::symbols() const { return {_data, _size}; }
inline Object::Objects Object::objects() const { return {_data, _end, _objects}; }

/// Nested objects deeper than this are refused
constexpr int MaxDepth = 256;

/// The object of a message that isn't compressed, its header included. Throws std::runtime_error for a message that
/// isn't one of q: a count, a type or a size that doesn't fit, objects nested deeper than MaxDepth, a table that isn't
/// a dict of symbols to columns of one size.
Object readMessage(std::span<const std::byte> message);

/// The message that a compressed one expands to, its header included, into out (replaced). Throws std::runtime_error
/// for one that isn't q's, or that would be larger than maxSize.
void uncompress(std::span<const std::byte> message, std::string &out, size_t maxSize);

/// Compresses a message as q does, into out (replaced): false when it wouldn't take half of its size or less, then
/// q sends it as it is. q compresses the messages of more than 2000 bytes that go to another host.
bool compress(std::span<const std::byte> message, std::string &out);

/// Writes messages at the end of a string: begin(), one object, end(). An object is written in its order: a list
/// header, then its objects. Until end(), the string is longer than what is written: it grows ahead, so that a small
/// write is a copy, without a call.
class Writer {
public:
  explicit Writer(std::string &out) : _out(out), _size(out.size()) {}

  void begin(MessageType type);
  /// Sets the size of the message begun, and of the string. Throws std::length_error for one of more than 2 GiB.
  void end();

  /// An atom of a fixed width: T has the width of the type
  template <class T> void atom(Type type, const T &value) {
    static_assert(std::is_trivially_copyable_v<T>);
    if (widthOf(type) != sizeof(T)) [[unlikely]] {
      badWidth(type, sizeof(T));
    }
    char *at = room(1 + sizeof(T));
    at[0] = char(-int8_t(type));
    std::memcpy(at + 1, &value, sizeof(T));
  }
  /// A symbol atom: text up to its first '\0', which q's symbols can't have
  void symbol(std::string_view text) {
    *room(1) = char(-int8_t(Type::Symbol));
    symbolItem(text);
  }
  /// A char vector
  void chars(std::string_view text) {
    checkCount(text.size());
    char *at = room(6 + text.size());
    header(at, Type::Char, Attribute::None, uint32_t(text.size()));
    std::memcpy(at + 6, text.data(), text.size());
  }
  /// An error: text up to its first '\0'
  void error(std::string_view text) {
    *room(1) = char(int8_t(Type::Error));
    symbolItem(text);
  }
  /// A vector of count items of a fixed width (not Symbol): where they go, count * widthOf(type) bytes of zeros,
  /// until the next write
  std::byte *vector(Type type, uint32_t count, Attribute attribute = Attribute::None) {
    const size_t width = widthOf(type);
    if (width == 0) [[unlikely]] {
      badWidth(type, 0);
    }
    checkCount(count);
    char *at = room(6 + size_t(count) * width);
    header(at, type, attribute, count);
    return reinterpret_cast<std::byte *>(at + 6);
  }
  /// A symbol vector of count items: count symbolItem() follow
  void symbols(uint32_t count, Attribute attribute = Attribute::None) {
    checkCount(count);
    header(room(6), Type::Symbol, attribute, count);
  }
  /// An item of a symbol vector: text up to its first '\0'
  void symbolItem(std::string_view text) {
    char *to = room(text.size() + 1);
    size_t size = 0;
    for (; size < text.size() && text[size] != '\0'; ++size) { // symbols are short: a loop costs less than calls
      to[size] = text[size];
    }
    to[size] = '\0';
    _size -= text.size() - size;
  }
  /// A general list: count objects follow
  void list(uint32_t count) {
    checkCount(count);
    header(room(6), Type::List, Attribute::None, count);
  }
  /// A dict: its keys and its values follow, two objects. sorted: q's attribute s, as of a keyed table sorted by its
  /// keys
  void dict(bool sorted = false) { *room(1) = char(sorted ? Type::SortedDict : Type::Dict); }
  /// A table: a symbol vector of column names and a general list of as many columns of one size follow
  void table() {
    char *at = room(3);
    at[0] = char(Type::Table);
    at[1] = char(Attribute::None);
    at[2] = char(Type::Dict);
  }

private:
  /// Where the next size bytes go: zeros
  char *room(size_t size) {
    if (size > _out.size() - _size) [[unlikely]] {
      grow(size);
    }
    char *at = _out.data() + _size;
    _size += size;
    return at;
  }
  void grow(size_t size);
  static void header(char *at, Type type, Attribute attribute, uint32_t count) {
    at[0] = char(type);
    at[1] = char(attribute);
    std::memcpy(at + 2, &count, 4);
  }
  static void checkCount(size_t count) {
    if (count > size_t(INT32_MAX)) [[unlikely]] {
      tooLong(count);
    }
  }
  [[noreturn]] static void badWidth(Type type, size_t width);
  [[noreturn]] static void tooLong(size_t count);

  std::string &_out;
  size_t _size;      ///< the bytes written: the string is longer until end()
  size_t _start = 0; ///< of the message begun
};

} // namespace native::engine::kdb

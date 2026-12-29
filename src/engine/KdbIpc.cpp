#include "KdbIpc.hpp"

#include "native/util/Cpu.hpp"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <string>

namespace native::engine::kdb {

static_assert(std::endian::native == std::endian::little, "the IPC of q is read and written in little endian");

namespace {

[[noreturn]] NN_NOINLINE NN_COLD void fail(const std::string &what) { throw std::runtime_error("q IPC: " + what); }

// The errors of the reader take numbers, so that its checks are a compare and a jump, and inlined

[[noreturn]] NN_NOINLINE NN_COLD void failEnd(int type) {
  fail("the message ends in an object of type " + std::to_string(type));
}

[[noreturn]] NN_NOINLINE NN_COLD void failTextEnd(int type) {
  fail("the message ends in the text of an object of type " + std::to_string(type));
}

[[noreturn]] NN_NOINLINE NN_COLD void failCount(int32_t count, int type) {
  fail("a count of " + std::to_string(count) + " in an object of type " + std::to_string(type));
}

[[noreturn]] NN_NOINLINE NN_COLD void failDepth() { fail("objects nested deeper than " + std::to_string(MaxDepth)); }

[[noreturn]] NN_NOINLINE NN_COLD void failLambda(int type) {
  fail("a lambda of an object of type " + std::to_string(type) + ", not of its text");
}

/// An object of a type that the reader doesn't know
[[noreturn]] NN_NOINLINE NN_COLD void failType(int type) {
  if (std::abs(type) >= 20 && std::abs(type) <= 76) {
    fail("an enumeration (type " + std::to_string(type) + "): value in q gives its symbols");
  }
  fail("an object of type " + std::to_string(type));
}

constexpr int8_t SymbolType = int8_t(Type::Symbol);
constexpr uint8_t Widths[20] = {0, 1, 16, 0, 1, 2, 4, 8, 4, 8, 1, 0, 8, 4, 4, 8, 8, 4, 4, 4};
constexpr size_t MaxMessage = size_t(std::numeric_limits<int32_t>::max());

/// A vector of q: 1 to 19, but 3
bool isVector(int type) { return type >= 1 && type <= 19 && type != 3; }

uint32_t load32(const std::byte *at) {
  uint32_t value;
  std::memcpy(&value, at, sizeof value);
  return value;
}

void store32(char *at, uint32_t value) { std::memcpy(at, &value, sizeof value); }

/// The size of a text that ends with a '\0', which the reader checked: symbols are short, a call costs more
size_t textSize(const std::byte *at) {
  size_t size = 0;
  while (at[size] != std::byte{0}) {
    ++size;
  }
  return size;
}

} // namespace

char codeOf(Type type) {
  constexpr std::string_view Codes = " bg xhijefcspmdznuvt";
  const int t = int(type);
  return t >= 0 && t < int(Codes.size()) ? Codes[size_t(t)] : ' ';
}

std::string describeType(char code) {
  struct Name {
    char code;
    const char *name;
  };
  constexpr Name Names[] = {{'b', "boolean"},   {'g', "guid"},   {'x', "byte"},  {'h', "short"},    {'i', "int"},
                            {'j', "long"},      {'e', "real"},   {'f', "float"}, {'c', "char"},     {'s', "symbol"},
                            {'p', "timestamp"}, {'m', "month"},  {'d', "date"},  {'z', "datetime"}, {'n', "timespan"},
                            {'u', "minute"},    {'v', "second"}, {'t', "time"},  {'C', "string"},   {' ', "any"}};
  for (const Name &name : Names) {
    if (name.code == code) {
      return std::string(name.name) + " (" + (code == ' ' ? std::string("' '") : std::string(1, code)) + ")";
    }
  }
  return std::string("'") + code + "'";
}

Header readHeader(std::span<const std::byte> bytes) {
  if (bytes.size() < HeaderSize) {
    fail("a header of " + std::to_string(bytes.size()) + " bytes");
  }
  const auto byte = [&](size_t i) { return unsigned(uint8_t(bytes[i])); };
  if (byte(0) != 1) {
    fail(byte(0) == 0 ? "a message in big endian" : "a message of byte order " + std::to_string(byte(0)));
  }
  if (byte(1) > 2) {
    fail("a message of type " + std::to_string(byte(1)));
  }
  if (byte(2) > 1) {
    fail("a message of compression " + std::to_string(byte(2)));
  }
  const Header header{MessageType(byte(1)), byte(2) == 1, load32(bytes.data() + 4)};
  if (header.size > MaxMessage) {
    fail("a message of " + std::to_string(header.size) + " bytes, more than 2 GiB");
  }
  if (header.size < HeaderSize + (header.compressed ? 4 : 2)) {
    fail("a message of " + std::to_string(header.size) + " bytes, too short for " +
         (header.compressed ? "its size" : "an object"));
  }
  return header;
}

/// Reads objects, and checks that they are within end
class Reader {
public:
  explicit Reader(const std::byte *end) : _end(end) {}

  /// The object at at. lastEnd: the end of the object that holds it, when it is its last: then lists and vectors are
  /// not walked to find their end, they were checked when the message was read.
  Object read(const std::byte *at, int depth, const std::byte *lastEnd = nullptr) const;

private:
  void need(const std::byte *at, size_t size, int type) const {
    if (size > size_t(_end - at)) [[unlikely]] {
      failEnd(type);
    }
  }
  const std::byte *afterText(const std::byte *at, int type) const {
    const void *zero = std::memchr(at, 0, size_t(_end - at));
    if (zero == nullptr) [[unlikely]] {
      failTextEnd(type);
    }
    return static_cast<const std::byte *>(zero) + 1;
  }
  /// After the count-th '\0' from at: the end of a symbol vector, 8 bytes at a time
  const std::byte *afterTexts(const std::byte *at, uint32_t count, int type) const {
    constexpr uint64_t Low7 = 0x7F7F7F7F7F7F7F7FULL;
    while (count > 0 && _end - at >= 8) {
      uint64_t word;
      std::memcpy(&word, at, sizeof word);
      const uint64_t zeros = ~(((word & Low7) + Low7) | word | Low7); // the high bit of each byte that is 0
      const auto found = uint32_t(std::popcount(zeros));
      if (found >= count) {
        break; // the end is in these 8 bytes
      }
      count -= found;
      at += 8;
    }
    for (; count > 0; ++at) {
      if (at == _end) [[unlikely]] {
        failTextEnd(type);
      }
      count -= *at == std::byte{0} ? 1 : 0;
    }
    return at;
  }
  uint32_t count(const std::byte *&at, int type) const {
    need(at, 4, type);
    const auto value = int32_t(load32(at));
    if (value < 0) [[unlikely]] {
      failCount(value, type);
    }
    at += 4;
    return uint32_t(value);
  }
  /// A table: the dict of its column names and its columns, which are vectors or lists of one size
  void readTable(Object &table, const std::byte *at, int depth, const std::byte *lastEnd) const;
  /// The end of an object of a list: a char vector, the items of a column of strings, without a call of read()
  const std::byte *afterItem(const std::byte *at, int depth) const {
    if (_end - at >= 6 && int8_t(*at) == int8_t(Type::Char)) {
      const auto size = int32_t(load32(at + 2));
      if (size >= 0 && size <= _end - at - 6) {
        return at + 6 + size;
      }
    }
    return read(at, depth)._end;
  }

  const std::byte *_end;
};

Object Reader::read(const std::byte *at, int depth, const std::byte *lastEnd) const {
  if (depth > MaxDepth) [[unlikely]] {
    failDepth();
  }
  need(at, 1, 0);
  Object object;
  object._begin = at;
  const int type = int8_t(*at++);
  object._data = at;
  object._size = 1;
  if (type < 0 && type != int8_t(Type::Error)) {
    if (!isVector(-type)) {
      failType(type);
    }
    object._type = Type(-type);
    object._atom = true;
    if (type == -SymbolType) {
      object._end = afterText(at, type);
    } else {
      need(at, Widths[-type], type);
      object._end = at + Widths[-type];
    }
    return object;
  }
  object._type = Type(type);
  switch (object._type) {
  case Type::Error:
    object._end = afterText(at, type);
    return object;
  case Type::Table:
    readTable(object, at, depth, lastEnd);
    return object;
  case Type::Dict:
  case Type::SortedDict: {
    const Object keys = read(at, depth + 1);
    object._end = lastEnd != nullptr ? lastEnd : read(keys._end, depth + 1)._end;
    object._size = keys._size;
    object._objects = 2;
    return object;
  }
  case Type::Lambda: {
    const std::byte *text = afterText(at, type); // its context
    const Object source = read(text, depth + 1, lastEnd);
    if (source._type != Type::Char || source._atom) {
      failLambda(int8_t(*source._begin));
    }
    object._data = text;
    object._objects = 1;
    object._end = source._end;
    return object;
  }
  case Type::Unary:
  case Type::Binary:
  case Type::Ternary:
    need(at, 1, type);
    object._end = at + 1;
    return object;
  case Type::Each:
  case Type::Over:
  case Type::Scan:
  case Type::EachPrior:
  case Type::EachRight:
  case Type::EachLeft:
    object._objects = 1;
    object._end = read(at, depth + 1, lastEnd)._end;
    return object;
  default:
    break;
  }
  if (type == int8_t(Type::Projection) || type == int8_t(Type::Composition) || type == int8_t(Type::List)) {
    if (type == int8_t(Type::List)) {
      need(at, 1, type);
      object._attribute = Attribute(*at++);
    }
    object._size = count(at, type);
    object._objects = object._size;
    object._data = at;
    if (lastEnd != nullptr) {
      object._end = lastEnd;
      return object;
    }
    for (uint32_t i = 0; i < object._size; ++i) {
      at = afterItem(at, depth + 1);
    }
    object._end = at;
    return object;
  }
  if (!isVector(type)) {
    failType(type);
  }
  need(at, 1, type);
  object._attribute = Attribute(*at++);
  object._size = count(at, type);
  object._data = at;
  if (lastEnd != nullptr) {
    object._end = lastEnd;
  } else if (type == SymbolType) {
    object._end = afterTexts(at, object._size, type);
  } else {
    need(at, size_t(object._size) * Widths[type], type);
    object._end = at + size_t(object._size) * Widths[type];
  }
  return object;
}

void Reader::readTable(Object &table, const std::byte *at, int depth, const std::byte *lastEnd) const {
  need(at, 2, int8_t(Type::Table));
  table._attribute = Attribute(*at++);
  table._data = at;
  table._objects = 1;
  if (int8_t(*at) != int8_t(Type::Dict)) {
    fail("a table of an object of type " + std::to_string(int8_t(*at)) + ", not of a dict");
  }
  const Object names = read(at + 1, depth + 2);
  if (names._type != Type::Symbol || names._atom) {
    fail("a table whose column names are an object of type " + std::to_string(int8_t(*names._begin)));
  }
  const Object columns = read(names._end, depth + 2, lastEnd != nullptr ? lastEnd : _end);
  if (columns._type != Type::List || columns._atom) {
    fail("a table whose columns are an object of type " + std::to_string(int8_t(*columns._begin)));
  }
  if (columns._size != names._size) {
    fail("a table of " + std::to_string(names._size) + " column names and " + std::to_string(columns._size) +
         " columns");
  }
  table._size = 0;
  if (lastEnd != nullptr) { // checked when the message was read: its rows are the size of its first column
    table._end = lastEnd;
    if (columns._size > 0) {
      table._size = read(columns._data, depth + 3, lastEnd)._size; // without walking it
    }
    return;
  }
  at = columns._data;
  for (uint32_t i = 0; i < columns._size; ++i) {
    const Object column = read(at, depth + 3);
    if (column._atom || (column._type != Type::List && !isVector(int(column._type)))) {
      fail("a table whose column " + std::to_string(i) + " is an object of type " +
           std::to_string(int8_t(*column._begin)));
    }
    if (i == 0) {
      table._size = column._size;
    } else if (column._size != table._size) {
      fail("a table of columns of " + std::to_string(table._size) + " and " + std::to_string(column._size) + " rows");
    }
    at = column._end;
  }
  table._end = at;
}

std::string_view Object::text() const {
  const auto *chars = reinterpret_cast<const char *>(_data);
  switch (_type) {
  case Type::Symbol:
    return _atom ? std::string_view(chars, textSize(_data)) : std::string_view();
  case Type::Error:
    return {chars, textSize(_data)};
  case Type::Char:
    return {chars, _size}; // 1 for an atom
  case Type::Lambda:
    return objects()[0].text();
  default:
    return {};
  }
}

Object Object::keys() const {
  if (_type == Type::Table) {
    return Reader(_end).read(_data + 1, 0); // after the type of its dict
  }
  return Reader(_end).read(_data, 0);
}

Object Object::values() const {
  // the last object of a dict, and the dict is the last of a table: it ends with them
  return Reader(_end).read(keys()._end, 0, _end);
}

Object::Symbols::iterator::iterator(const std::byte *at, uint32_t left) : _at(at), _left(left) {
  if (_left > 0) {
    _size = textSize(_at);
  }
}

Object::Symbols::iterator &Object::Symbols::iterator::operator++() {
  _at += _size + 1;
  if (--_left > 0) {
    _size = textSize(_at);
  }
  return *this;
}

Object::Objects::iterator::iterator(const std::byte *at, const std::byte *end, uint32_t left) : _end(end), _left(left) {
  if (_left > 0) {
    _object = Reader(_end).read(at, 0, _left == 1 ? _end : nullptr);
  }
}

Object::Objects::iterator &Object::Objects::iterator::operator++() {
  if (--_left > 0) {
    _object = Reader(_end).read(_object._end, 0, _left == 1 ? _end : nullptr);
  }
  return *this;
}

Object Object::Objects::operator[](uint32_t i) const {
  iterator it = begin();
  while (i-- > 0) {
    ++it;
  }
  return *it;
}

Object readMessage(std::span<const std::byte> message) {
  const Header header = readHeader(message);
  if (header.compressed) {
    fail("a compressed message: uncompress() it first");
  }
  if (header.size != message.size()) {
    fail("a message of " + std::to_string(message.size()) + " bytes whose header says " + std::to_string(header.size));
  }
  const Object object = Reader(message.data() + message.size()).read(message.data() + HeaderSize, 0);
  const size_t after = message.size() - HeaderSize - object.bytes().size();
  if (after > 0) {
    fail(std::to_string(after) + " bytes after the object of a message");
  }
  return object;
}

// Compression: the algorithm of q, as the Java client of KX writes it (c.java, compress() and uncompress()).
// A flag byte tells for each of the next 8 parts whether it is a byte or a copy. A copy has 2 bytes: the XOR of the
// 2 bytes it starts with, the index of a table of the last place of each pair, and how many bytes it copies after
// those 2.

void uncompress(std::span<const std::byte> message, std::string &out, size_t maxSize) {
  const Header header = readHeader(message);
  if (!header.compressed) {
    fail("uncompress() of a message that isn't compressed");
  }
  if (header.size != message.size()) {
    fail("a message of " + std::to_string(message.size()) + " bytes whose header says " + std::to_string(header.size));
  }
  const size_t n = message.size();
  const uint32_t size = load32(message.data() + HeaderSize);
  if (size < HeaderSize + 2 || size > maxSize || size > MaxMessage) {
    fail("a compressed message that expands to " + std::to_string(size) + " bytes, more than " +
         std::to_string(std::min(maxSize, MaxMessage)) + " or less than 10");
  }
  if (size - HeaderSize > (n - HeaderSize - 4) * 129) { // a copy of 2 bytes gives 257 at most
    fail("a compressed message of " + std::to_string(n) + " bytes can't expand to " + std::to_string(size));
  }
  out.assign(size, '\0');
  auto *dst = reinterpret_cast<uint8_t *>(out.data());
  const auto *src = reinterpret_cast<const uint8_t *>(message.data());
  std::memcpy(dst, src, 4);
  dst[2] = 0;
  store32(out.data() + 4, size);
  uint32_t last[256] = {}; // where each pair was last, by the XOR of its bytes
  size_t d = HeaderSize + 4;
  size_t s = HeaderSize;
  size_t p = s;
  unsigned flags = 0;
  unsigned bit = 0;
  while (s < size) {
    if (bit == 0) {
      if (d >= n) {
        fail("a compressed message that ends early");
      }
      flags = src[d++];
      bit = 1;
    }
    size_t copied = 0;
    if ((flags & bit) != 0) {
      if (d + 2 > n) {
        fail("a compressed message that ends early");
      }
      size_t r = last[src[d++]];
      copied = src[d++];
      if (r < HeaderSize || r >= s - 1) {
        fail("a compressed message that copies bytes it hasn't written");
      }
      if (copied + 2 > size - s) {
        fail("a compressed message that writes past its size");
      }
      dst[s++] = dst[r++];
      dst[s++] = dst[r++];
      for (size_t m = 0; m < copied; ++m) { // one by one: the bytes copied may be the ones it writes
        dst[s + m] = dst[r + m];
      }
    } else {
      if (d >= n) {
        fail("a compressed message that ends early");
      }
      dst[s++] = src[d++];
    }
    for (; p + 1 < s; ++p) {
      last[dst[p] ^ dst[p + 1]] = uint32_t(p);
    }
    if ((flags & bit) != 0) {
      s += copied;
      p = s;
    }
    bit = (bit << 1) & 0xFF;
  }
}

bool compress(std::span<const std::byte> message, std::string &out) {
  const size_t t = message.size();
  const size_t e = t / 2; // q sends it as it is when it would take more
  out.clear();
  if (t < HeaderSize || e < HeaderSize + 4 + 17) {
    return false;
  }
  const auto *y = reinterpret_cast<const uint8_t *>(message.data());
  out.assign(e, '\0');
  auto *w = reinterpret_cast<uint8_t *>(out.data());
  std::memcpy(w, y, 4);
  w[2] = 1;
  store32(out.data() + HeaderSize, uint32_t(t));
  uint32_t last[256] = {};   // as in uncompress()
  size_t c = HeaderSize + 4; // the flag byte of the 8 parts being written
  size_t d = c;
  size_t s1 = HeaderSize;
  size_t s0 = 0; // a byte written as it is: its pair goes into last at the next part
  size_t p = 0;
  unsigned h = 0;
  unsigned h0 = 0;
  unsigned flags = 0;
  unsigned bit = 0;
  for (; s1 < t; bit = (bit << 1) & 0xFF) {
    if (bit == 0) {
      if (d + 17 > e) { // 8 parts of 2 bytes and the next flags
        out.clear();
        return false;
      }
      bit = 1;
      w[c] = uint8_t(flags);
      c = d++;
      flags = 0;
    }
    bool literal = s1 + 3 > t; // the last 2 bytes
    if (!literal) {
      h = y[s1] ^ y[s1 + 1];
      p = last[h];
      literal = p == 0 || y[s1] != y[p];
    }
    if (s0 > 0) {
      last[h0] = uint32_t(s0);
      s0 = 0;
    }
    if (literal) {
      h0 = h;
      s0 = s1;
      w[d++] = y[s1++];
    } else {
      last[h] = uint32_t(s1);
      flags |= bit;
      p += 2;
      s1 += 2;
      const size_t r = s1;
      const size_t q = std::min(s1 + 255, t);
      while (y[p] == y[s1] && ++s1 < q) {
        ++p;
      }
      w[d++] = uint8_t(h);
      w[d++] = uint8_t(s1 - r);
    }
  }
  w[c] = uint8_t(flags);
  store32(out.data() + 4, uint32_t(d));
  out.resize(d);
  return true;
}

void Writer::begin(MessageType type) {
  _start = _size;
  char *at = room(HeaderSize);
  at[0] = 1;
  at[1] = char(type);
}

void Writer::end() {
  const size_t size = _size - _start;
  if (size > MaxMessage) {
    throw std::length_error("q IPC: a message of " + std::to_string(size) + " bytes, more than 2 GiB");
  }
  store32(_out.data() + _start + 4, uint32_t(size));
  _out.resize(_size);
}

void Writer::grow(size_t size) {
  // twice what is written, so that a small message fills little; within the capacity when it holds the bytes
  const size_t needed = _size + size;
  size_t target = std::max({needed, 2 * _size, size_t(256)});
  if (target > _out.capacity() && needed <= _out.capacity()) {
    target = _out.capacity();
  }
  _out.resize(target);
}

void Writer::badWidth(Type type, size_t width) {
  throw std::logic_error("q IPC: type " + std::to_string(int(type)) + " has " + std::to_string(widthOf(type)) +
                         " bytes, not " + std::to_string(width));
}

void Writer::tooLong(size_t count) {
  throw std::length_error("q IPC: a count of " + std::to_string(count) + ", more than 2^31 - 1");
}

} // namespace native::engine::kdb

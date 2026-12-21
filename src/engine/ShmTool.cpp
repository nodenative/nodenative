#include "native/engine/ShmTool.hpp"
#include "native/engine/SharedMemory.hpp"
#include "native/engine/Symbol.hpp"
#include "native/util/LastValueCache.hpp"
#include "native/util/NanoTime.hpp"

#include <charconv>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace native::engine {

namespace {

/// A wrong command line
struct UsageError : std::invalid_argument {
  using std::invalid_argument::invalid_argument;
};

constexpr uint32_t ReadAttempts = 100000; // then the publisher is taken for dead in the middle of a write

std::string usage(const char *program) {
  return std::string("usage: ") + program +
         " [--dir DIR] COMMAND\n"
         "  ls [INSTANCE]                                 instances, their state and segments\n"
         "  symbols INSTANCE TYPE [--json]                the symbols of a table\n"
         "  lvc INSTANCE NODE [MESSAGE] [--symbol S] [--json]\n"
         "                                                the latest messages of an LVC node, S a name or #ID\n"
         "  --dir DIR     where the instances are, by default " +
         SharedMemory::defaultDir() + "\n";
}

std::string jsonString(std::string_view text) {
  std::string out = "\"";
  for (const char c : text) {
    if (c == '"' || c == '\\') {
      out += '\\';
      out += c;
    } else if (static_cast<unsigned char>(c) < 0x20) {
      static constexpr char Hex[] = "0123456789abcdef";
      out += "\\u00";
      out += Hex[(c >> 4) & 15];
      out += Hex[c & 15];
    } else {
      out += c;
    }
  }
  return out + "\"";
}

struct Options {
  std::string dir;
  std::vector<std::string> words; // the command and its arguments
  std::string symbol;
  bool json = false;
};

Options parse(int argc, const char *const *argv) {
  Options options;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    const auto next = [&]() -> std::string {
      if (i + 1 >= argc) {
        throw UsageError(arg + " needs a value");
      }
      return argv[++i];
    };
    if (arg == "--dir") {
      options.dir = next();
    } else if (arg == "--symbol") {
      options.symbol = next();
    } else if (arg == "--json") {
      options.json = true;
    } else if (arg == "-h" || arg == "--help") {
      options.words = {"help"};
      return options;
    } else if (arg.starts_with("-")) {
      throw UsageError("unknown option " + arg);
    } else {
      options.words.push_back(arg);
    }
  }
  if (options.dir.empty()) {
    options.dir = SharedMemory::defaultDir();
  }
  if (options.words.empty()) {
    throw UsageError("no command");
  }
  return options;
}

/// The registered layout of the records of a segment
const RecordInfo &recordOf(const Registry &registry, const ShmSegment &segment, bool symbol) {
  const ShmHeader &header = segment.header();
  const std::string_view type = header.text(header.typeName);
  const RecordInfo *info = symbol ? registry.symbol(type, header.version) : registry.message(type, header.version);
  if (info == nullptr) {
    throw std::runtime_error(segment.path() + ": " + (symbol ? "symbol" : "message") + " type " + std::string(type) +
                             " version " + std::to_string(header.version) +
                             " is not registered in this tool: build it with the types of the application");
  }
  if (info->id != header.type || info->size != header.recordSize || info->dims != header.dims) {
    throw std::runtime_error(segment.path() + ": " + std::string(type) + " version " + std::to_string(header.version) +
                             " has another layout in this tool (" + std::to_string(info->size) + " bytes, " +
                             std::to_string(header.recordSize) + " in the engine)");
  }
  return *info;
}

ShmInstance findInstance(const Options &options, const std::string &instance, std::ostream &err) {
  std::optional<ShmInstance> found = findSharedMemory(options.dir, instance);
  if (!found) {
    throw std::runtime_error("no shared memory of instance " + instance + " in " + options.dir);
  }
  if (!found->running) {
    err << "instance " << instance << " doesn't run (process " << found->pid
        << " ended without removing it): its last state\n";
  }
  return std::move(*found);
}

/// A symbol table in a segment
class SymbolsReader {
public:
  SymbolsReader(const Registry &registry, ShmSegment segment)
      : _segment(std::move(segment)), _info(recordOf(registry, _segment, true)), _capacity(_segment.header().params[0]),
        _slotSize(_segment.header().params[1]) {
    if (_segment.header().kind != ShmKind::Symbols || _capacity * _slotSize > _segment.payloadSize()) {
      throw std::runtime_error(_segment.path() + ": not a symbol table");
    }
  }
  const RecordInfo &info() const { return _info; }
  uint64_t capacity() const { return _capacity; }
  uint64_t size() const { return std::min(_segment.header().counters[0].load(std::memory_order_acquire), _capacity); }
  const void *slot(SymbolId id) const { return static_cast<const std::byte *>(_segment.payload()) + id * _slotSize; }
  /// The name of the symbol, else "#ID"
  std::string name(SymbolId id) const {
    if (id >= size()) {
      return "#" + std::to_string(id);
    }
    std::string text = symbolName(_info, slot(id));
    return text.empty() ? "#" + std::to_string(id) : text;
  }
  /// The ID of a name or of "#ID", UndefinedSymbol if none
  SymbolId find(std::string_view text) const {
    for (SymbolId id = 0, end = size(); id < end; ++id) {
      if (symbolName(_info, slot(id)) == text) {
        return id;
      }
    }
    return UndefinedSymbol;
  }

private:
  ShmSegment _segment;
  const RecordInfo &_info;
  uint64_t _capacity, _slotSize;
};

/// An LVC in a segment
class LvcReader {
public:
  explicit LvcReader(ShmSegment segment)
      : _segment(std::move(segment)), _cache(std::string(_segment.header().text(_segment.header().name)),
                                             uint32_t(_segment.header().params[0]),
                                             uint32_t(_segment.header().params[1]),
                                             uint32_t(_segment.header().params[2])) {
    if (_segment.header().kind != ShmKind::Lvc || _cache.memoryBytes() > _segment.payloadSize()) {
      throw std::runtime_error(_segment.path() + ": not an LVC");
    }
    _cache.attach(_segment.payload());
    _reader.emplace(_cache.addSubscriber("nnshm"));
    _buffer.resize(_cache.valueSize() / 8 + 1);
  }
  const ShmSegment &segment() const { return _segment; }
  const ShmHeader &header() const { return _segment.header(); }
  uint32_t cells() const { return _cache.cells(); }
  uint64_t version(uint32_t cell) const { return _reader->version(cell); }
  /// The latest value of a cell, in buffer()
  util::LastValueCache::Value read(uint32_t cell) {
    return _reader->tryRead(cell, _buffer.data(), uint32_t(_buffer.size() * 8), ReadAttempts);
  }
  const void *buffer() const { return _buffer.data(); }
  uint32_t set() const {
    uint32_t count = 0;
    for (uint32_t cell = 0; cell < cells(); ++cell) {
      count += version(cell) != 0 ? 1 : 0;
    }
    return count;
  }

private:
  ShmSegment _segment;
  util::LastValueCache _cache;
  std::optional<util::LastValueCache::Subscriber> _reader;
  std::vector<uint64_t> _buffer;
};

std::string stateText(const ShmHeader &header) {
  switch (header.state.load(std::memory_order_acquire)) {
  case ShmState::Starting:
    return ", starting";
  case ShmState::Stopped:
    return ", stopped";
  case ShmState::Running:
    break;
  }
  return "";
}

std::string describeSegment(const Registry &registry, const std::string &path) {
  ShmSegment segment = ShmSegment::open(path);
  const ShmHeader &header = segment.header();
  const std::string type = std::string(header.text(header.typeName)) + " version " + std::to_string(header.version);
  switch (header.kind) {
  case ShmKind::Symbols: {
    const std::string name(header.text(header.name));
    const SymbolsReader symbols(registry, std::move(segment));
    return "symbols " + name + ": " + type + ", " + std::to_string(symbols.size()) + " of " +
           std::to_string(symbols.capacity()) + stateText(header);
  }
  case ShmKind::Lvc: {
    recordOf(registry, segment, false);
    const std::string text =
        "lvc " + std::string(header.text(header.node)) + " " + std::string(header.text(header.name)) + ": " + type +
        ", " + std::to_string(header.params[0]) + " cells by " + std::string(header.text(header.symbolTypeName));
    LvcReader lvc(std::move(segment));
    return text + ", " + std::to_string(lvc.set()) + " set" + stateText(lvc.header());
  }
  }
  return std::string(shmKindName(header.kind)) + " " + std::string(header.text(header.name));
}

void list(const Registry &registry, const Options &options, std::ostream &err, std::ostream &out) {
  if (options.words.size() > 2) {
    throw UsageError("ls takes one instance at most");
  }
  bool any = false;
  for (const ShmInstance &instance : listSharedMemory(options.dir)) {
    if (options.words.size() == 2 && instance.instance != options.words[1]) {
      continue;
    }
    any = true;
    out << instance.instance << ": " << (instance.running ? "running" : "ended") << ", process " << instance.pid << ", "
        << instance.path << "\n";
    for (const std::string &file : instance.segments) {
      try {
        out << "  " << describeSegment(registry, instance.path + "/" + file) << "\n";
      } catch (const std::exception &e) {
        out << "  " << file << ": " << e.what() << "\n";
      }
    }
  }
  if (!any && options.words.size() == 2) {
    throw std::runtime_error("no shared memory of instance " + options.words[1] + " in " + options.dir);
  }
  if (!any) {
    err << "no instance in " << options.dir << "\n";
  }
}

void printSymbols(const Registry &registry, const Options &options, std::ostream &err, std::ostream &out) {
  if (options.words.size() != 3) {
    throw UsageError("symbols takes an instance and a symbol type");
  }
  const ShmInstance instance = findInstance(options, options.words[1], err);
  const SymbolsReader symbols(
      registry, ShmSegment::open(instance.path + "/" + SharedMemory::fileName({"symbols", options.words[2]})));
  for (SymbolId id = 0, end = symbols.size(); id < end; ++id) {
    if (options.json) {
      out << (symbols.info().fields != nullptr ? toJson(symbols.info(), symbols.slot(id)) : "{}") << "\n";
    } else {
      out << id << " " << symbols.name(id) << "\n";
    }
  }
}

void printLvc(const Registry &registry, const Options &options, std::ostream &err, std::ostream &out) {
  if (options.words.size() != 3 && options.words.size() != 4) {
    throw UsageError("lvc takes an instance, a node, and maybe a message name");
  }
  const ShmInstance instance = findInstance(options, options.words[1], err);
  const std::string &node = options.words[2];
  std::vector<std::string> files;
  if (options.words.size() == 4) {
    files.push_back(SharedMemory::fileName({"lvc", node, options.words[3]}));
  } else {
    const std::string prefix = SharedMemory::fileName({"lvc", node}) + ".";
    for (const std::string &file : instance.segments) {
      if (file.starts_with(prefix)) {
        files.push_back(file);
      }
    }
    if (files.empty()) {
      throw std::runtime_error("instance " + instance.instance + " has no LVC node " + node + " in shared memory");
    }
  }
  std::optional<SymbolsReader> symbols;
  for (const std::string &file : files) {
    LvcReader lvc(ShmSegment::open(instance.path + "/" + file));
    const ShmHeader &header = lvc.header();
    const RecordInfo &info = recordOf(registry, lvc.segment(), false);
    if (!symbols) {
      const std::string table = SharedMemory::fileName({"symbols", header.text(header.symbolTypeName)});
      try {
        symbols.emplace(registry, ShmSegment::open(instance.path + "/" + table));
      } catch (const std::system_error &) {
        // no table: the symbols are shown by ID
      }
    }
    uint32_t first = 0, end = lvc.cells();
    if (!options.symbol.empty()) {
      SymbolId id = UndefinedSymbol;
      if (options.symbol.starts_with("#")) {
        const char *begin = options.symbol.data() + 1, *last = options.symbol.data() + options.symbol.size();
        if (std::from_chars(begin, last, id).ptr != last) {
          throw UsageError("--symbol #ID takes a number, not " + options.symbol);
        }
      } else {
        const std::string table(header.text(header.symbolTypeName));
        id = symbols ? symbols->find(options.symbol) : UndefinedSymbol;
        if (id == UndefinedSymbol) {
          throw std::runtime_error("lvc " + node + ": no symbol " + options.symbol + " in the table " + table);
        }
      }
      if (id >= lvc.cells()) {
        throw std::runtime_error("lvc " + node + " has no cell for the symbol " + options.symbol);
      }
      first = uint32_t(id);
      end = first + 1;
    }
    const std::string message(header.text(header.name));
    for (uint32_t cell = first; cell < end; ++cell) {
      if (lvc.version(cell) == 0) {
        continue;
      }
      const util::LastValueCache::Value value = lvc.read(cell);
      const std::string symbol = symbols ? symbols->name(cell) : "#" + std::to_string(cell);
      std::string text;
      if (value.size == UINT32_MAX) {
        text = options.json ? "null" : "(written for too long: the engine stopped in the middle of a write?)";
      } else if (info.fields == nullptr) {
        text = options.json ? "null" : std::to_string(value.size) + " bytes, no NN_FIELDS";
      } else {
        text = options.json ? toJson(info, lvc.buffer()) : prettyPrint(info, lvc.buffer());
      }
      if (options.json) {
        out << "{\"message\":" << jsonString(message) << ",\"symbol\":" << jsonString(symbol)
            << ",\"version\":" << value.version << ",\"value\":" << text << "}\n";
      } else {
        out << message << " " << symbol << " v" << value.version << ": " << text << "\n";
      }
    }
  }
}

} // namespace

int runShmTool(int argc, const char *const *argv, Registry &registry, std::ostream &err, std::ostream &out) {
  const char *program = argc > 0 ? argv[0] : "nnshm";
  try {
    const Options options = parse(argc, argv);
    const std::string &command = options.words[0];
    if (command == "help") {
      out << usage(program);
    } else if (command == "ls") {
      list(registry, options, err, out);
    } else if (command == "symbols") {
      printSymbols(registry, options, err, out);
    } else if (command == "lvc") {
      printLvc(registry, options, err, out);
    } else {
      throw UsageError("unknown command " + command);
    }
    return 0;
  } catch (const UsageError &e) {
    err << program << ": " << e.what() << "\n" << usage(program);
    return 2;
  } catch (const std::exception &e) {
    err << program << ": " << e.what() << "\n";
    return 1;
  }
}

} // namespace native::engine

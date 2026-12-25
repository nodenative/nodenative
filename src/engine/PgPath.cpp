#include "PgPath.hpp"

#include "PgWire.hpp"
#include "native/engine/Record.hpp"
#include "native/engine/RecordText.hpp"
#include "native/engine/Symbol.hpp"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <stdexcept>

namespace native::engine::pg {

namespace {

[[noreturn]] void fail(const std::string &why) { throw std::invalid_argument(why); }

const RecordFields &fieldsOf(const RecordInfo &info) {
  if (info.fields == nullptr) {
    fail("type " + std::string(info.type) + " has no NN_FIELDS");
  }
  return info.fields();
}

/// The parent of a symbol: its first field h, a struct
bool isParent(const Field &field) { return field.name == "h" && field.offset == 0 && field.type == FieldType::Record; }

/// A field of a struct by its name, in a symbol also one of its parent h: its offset in the struct
const Field *findField(const RecordFields &fields, std::string_view name, bool symbol, uint32_t &offset) {
  for (const Field &field : fields.fields) {
    if (field.name == name) {
      offset = field.offset;
      return &field;
    }
  }
  if (symbol && !fields.fields.empty() && isParent(fields.fields[0])) {
    return findField(fields.fields[0].fields(), name, true, offset); // h is at 0
  }
  return nullptr;
}

/// A text in an array of PostgreSQL: quoted, with \ before " and \ (the escape for COPY comes after)
void appendArrayText(std::string &out, std::string_view text) {
  out += '"';
  for (const char c : text) {
    if (c == '"' || c == '\\') {
      out += '\\';
    }
    out += c;
  }
  out += '"';
}

/// Which of the arrays of a vector record has this name, else -1
int32_t dimOf(const RecordInfo *dims, std::string_view name) {
  for (uint32_t k = 0; dims != nullptr && k < dims->dims; ++k) {
    if (dims->dimName[k] == name) {
      return int32_t(k);
    }
  }
  return -1;
}

Dim dimAt(const std::byte *record, uint32_t dimsOffset, int32_t k) {
  Dim dim;
  std::memcpy(&dim, record + dimsOffset + uint32_t(k) * sizeof(Dim), sizeof(Dim));
  return dim;
}

} // namespace

Path::Path(const RecordInfo &info, std::string_view path, const SymbolTables &tables) {
  if (path.empty()) {
    fail("an empty path");
  }
  // Where the path is: in a struct, an array that needs an index, a SymbolRef, or a value
  enum class At { Struct, Array, Dim, Ref, Value } at = At::Struct;
  const RecordFields *fields = &fieldsOf(info);
  bool symbol = info.parent != nullptr;                     // the fields of its parent h go without "h."
  const RecordInfo *dims = info.dims > 0 ? &info : nullptr; // the record whose arrays (NN_VSYM, NN_VMSG) it may name
  const Field *field = nullptr;                             // the last field named
  int32_t dim = -1;
  uint32_t pos = 0;  // from where the steps so far lead
  int32_t open = -1; // the Symbol step whose struct the path reads
  uint32_t abs = 0;  // the offset in that struct
  uint32_t end = 0;  // and the end of what it reads there
  std::string done;  // the path so far, for the errors
  const auto offset = [&] {
    if (pos != 0) {
      if (!_steps.empty() && _steps.back().kind == Step::Kind::Offset) {
        _steps.back().offset += pos;
      } else {
        _steps.push_back({Step::Kind::Offset, pos});
      }
      pos = 0;
    }
  };
  const auto close = [&] { // the struct of the symbol is read up to here
    if (open >= 0) {
      _steps[size_t(open)].need = end;
      open = -1;
    }
  };
  const auto reads = [&](uint32_t from, uint32_t size) {
    if (open >= 0) {
      end = std::max(end, from + size);
    }
  };
  const auto tableOf = [&](const Field &ref) {
    const SymbolStore *store = tables.find(ref.symbol());
    if (store == nullptr) {
      fail(done + " names symbols of " + std::string(ref.symbol().type) + ", which have no table here");
    }
    return store;
  };
  // The element of the array just named, or the field itself
  const auto value = [&](const Field &f) {
    if (f.type == FieldType::Record) {
      fields = &f.fields();
      at = At::Struct;
    } else {
      at = f.type == FieldType::SymbolRef ? At::Ref : At::Value;
    }
  };
  const auto index = [&](std::string_view text) {
    const bool all = text.empty();
    uint32_t i = 0;
    if (!all) {
      const auto [ptr, error] = std::from_chars(text.data(), text.data() + text.size(), i);
      if (error != std::errc() || ptr != text.data() + text.size()) {
        fail(done + ": " + std::string(text) + " is not an index");
      }
    }
    if (all && _many) {
      fail(done + ": one [] in a path");
    }
    _many = _many || all;
    if (at == At::Array) {
      if (all) {
        _steps.push_back({Step::Kind::All, pos, 0, field->count, field->size});
        pos = 0;
      } else if (i >= field->count) {
        _steps.push_back({Step::Kind::Null}); // past the array: NULL
      } else {
        pos += i * field->size;
        abs += i * field->size;
      }
      symbol = false;
      dims = nullptr;
      value(*field);
      return;
    }
    if (at != At::Dim) {
      fail(done + " is not an array");
    }
    offset();
    close(); // the elements are in its slot
    Step step{all ? Step::Kind::All : Step::Kind::Element};
    step.index = i;
    step.dim = dim;
    step.dimsOffset = dims->dimsOffset;
    _steps.push_back(step);
    if (dims->elemFields[size_t(dim)] == nullptr) {
      fail("the elements of " + done + " have no NN_FIELDS");
    }
    fields = &dims->elemFields[size_t(dim)]();
    symbol = false;
    dims = nullptr;
    field = nullptr;
    at = At::Struct;
  };

  for (size_t from = 0; from <= path.size();) {
    size_t to = path.find('.', from);
    if (to == std::string_view::npos) {
      to = path.size();
    }
    const std::string_view segment = path.substr(from, to - from);
    from = to + 1;
    const size_t bracket = segment.find('[');
    const std::string_view name = segment.substr(0, bracket);
    std::string_view element;
    bool indexed = bracket != std::string_view::npos;
    if (indexed) {
      if (segment.back() != ']' || segment.find('[', bracket + 1) != std::string_view::npos) {
        fail(std::string(path) + ": a segment is name, name[i] or name[]");
      }
      element = segment.substr(bracket + 1, segment.size() - bracket - 2);
    }
    if (name.empty() && indexed) {
      fail(std::string(path) + ": a segment is name, name[i] or name[]");
    }
    if (!name.empty() && name.find_first_not_of("0123456789") == std::string_view::npos) {
      // "levels.2": an index, as in the columns of a CSV
      if (indexed || done.empty()) {
        fail(std::string(path) + ": " + std::string(name) + " is not a field");
      }
      index(name);
      done += '.';
      done += name;
      continue;
    }
    if (name.empty()) {
      fail(std::string(path) + ": an empty field");
    }
    if (at == At::Ref) { // the symbol it names
      const SymbolStore *store = tableOf(*field);
      offset();
      close();
      _steps.push_back({Step::Kind::Symbol});
      _steps.back().store = store;
      _steps.back().copy = uint32_t(_copies.size());
      _copies.emplace_back();
      open = int32_t(_steps.size() - 1);
      abs = end = 0;
      const RecordInfo &type = store->info();
      fields = &fieldsOf(type);
      symbol = type.parent != nullptr;
      dims = type.dims > 0 ? &type : nullptr;
      at = At::Struct;
    }
    if (at == At::Array || at == At::Dim) {
      fail(done + " is an array: name an element, " + done + "[1], or all of them, " + done + "[]");
    }
    if (at == At::Value) {
      fail(done + " is a value: it has no field " + std::string(name));
    }
    uint32_t at0 = 0;
    if (const Field *found = findField(*fields, name, symbol, at0); found != nullptr) {
      field = found;
      pos += at0;
      abs += at0;
      reads(abs, found->size * found->count);
      const bool parent = symbol && at0 == 0 && isParent(*found); // keeps the arrays of the record
      if (!parent) {
        symbol = false;
        dims = nullptr;
      }
      if (found->count > 1) {
        at = At::Array;
      } else {
        value(*found);
      }
    } else if (const int32_t k = dimOf(dims, name); k >= 0) {
      dim = k;
      at = At::Dim;
    } else {
      fail((done.empty() ? std::string() : done + " has ") + "no field " + std::string(name));
    }
    done += done.empty() ? "" : ".";
    done += name;
    if (indexed) {
      index(element);
      done += '[';
      done += element;
      done += ']';
    }
  }
  if (at == At::Struct) {
    fail(done + " is a struct: name one of its fields");
  }
  if (at == At::Array || at == At::Dim) {
    fail(done + " is an array: name an element, " + done + "[1], or all of them, " + done + "[]");
  }
  if (at == At::Ref) {
    _names = tableOf(*field);
  }
  offset();
  close();
  _field = field;
  for (const Step &step : _steps) {
    if (step.kind == Step::Kind::Symbol) {
      _copies[step.copy].resize((step.need + 7) / 8);
    }
  }
}

std::string Path::columnType() const { return std::string(pg::columnType(*_field)) + (_many ? "[]" : ""); }

template <typename V, typename E>
void Path::walk(size_t s, const std::byte *at, const std::byte *record, uint64_t size, V &&value, E &&elements) const {
  for (; s < _steps.size(); ++s) {
    const Step &step = _steps[s];
    switch (step.kind) {
    case Step::Kind::Offset:
      at += step.offset;
      break;
    case Step::Kind::Null:
      value(nullptr);
      return;
    case Step::Kind::Symbol: {
      SymbolId id;
      std::memcpy(&id, at, 8);
      if (id >= step.store->size()) {
        value(nullptr); // UndefinedSymbol, or none of its table
        return;
      }
      record = static_cast<const std::byte *>(step.store->slot(id));
      size = step.store->slotSize();
      at = record;
      if (step.need != 0) {
        std::vector<uint64_t> &copy = _copies[step.copy];
        if (step.store->read(id, copy.data(), step.need) < step.need) {
          value(nullptr); // the level of these fields isn't filled yet
          return;
        }
        at = reinterpret_cast<const std::byte *>(copy.data());
      }
      break;
    }
    case Step::Kind::Element: {
      const Dim dim = dimAt(record, step.dimsOffset, step.dim);
      if (step.index >= dim.count || dim.offset + uint64_t(step.index + 1) * dim.elemSize > size) {
        value(nullptr);
        return;
      }
      at = record + dim.offset + uint64_t(step.index) * dim.elemSize;
      break;
    }
    case Step::Kind::All: {
      uint32_t count = step.count, stride = step.stride;
      const std::byte *first = at + step.offset;
      if (step.dim >= 0) {
        const Dim dim = dimAt(record, step.dimsOffset, step.dim);
        count = dim.offset + uint64_t(dim.count) * dim.elemSize <= size ? dim.count : 0;
        stride = dim.elemSize;
        first = record + dim.offset;
      }
      elements(count);
      for (uint32_t i = 0; i < count; ++i) {
        walk(s + 1, first + uint64_t(i) * stride, record, size, value, elements);
      }
      return;
    }
    }
  }
  value(at);
}

void Path::appendValue(std::string &out, const std::byte *p, bool element) const {
  if (_field->type == FieldType::SymbolRef) {
    SymbolId id;
    std::memcpy(&id, p, 8);
    if (id >= _names->size()) {
      out += element ? "NULL" : "\\N";
    } else if (element) {
      appendArrayText(out, symbolText(*_names, id));
    } else {
      appendCopyText(out, symbolText(*_names, id));
    }
  } else if (_field->type == FieldType::String && element) {
    const auto *text = reinterpret_cast<const char *>(p);
    appendArrayText(out, std::string_view(text, strnlen(text, _field->size)));
  } else {
    appendCopyValue(out, *_field, p); // no character to escape but in a String
  }
}

void Path::append(std::string &out, const void *record, uint64_t size) const {
  const auto *bytes = static_cast<const std::byte *>(record);
  if (!_many) {
    walk(
        0, bytes, bytes, size,
        [&](const std::byte *p) {
          if (p == nullptr) {
            out += "\\N";
          } else {
            appendValue(out, p, false);
          }
        },
        [](uint32_t) {});
    return;
  }
  bool array = false; // a NULL before the array makes the value NULL
  _array.clear();
  walk(
      0, bytes, bytes, size,
      [&](const std::byte *p) {
        if (!array) {
          return;
        }
        if (_array.size() > 1) {
          _array += ',';
        }
        if (p == nullptr) {
          _array += "NULL";
        } else {
          appendValue(_array, p, true);
        }
      },
      [&](uint32_t) {
        array = true;
        _array = "{";
      });
  if (!array) {
    out += "\\N";
    return;
  }
  _array += '}';
  appendCopyText(out, _array);
}

} // namespace native::engine::pg

#include "FieldPath.hpp"

#include "native/engine/RecordText.hpp"

#include <algorithm>
#include <charconv>
#include <stdexcept>
#include <string>

namespace native::engine {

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

/// Which of the arrays of a vector record has this name, else -1
int32_t dimOf(const RecordInfo *dims, std::string_view name) {
  for (uint32_t k = 0; dims != nullptr && k < dims->dims; ++k) {
    if (dims->dimName[k] == name) {
      return int32_t(k);
    }
  }
  return -1;
}

} // namespace

FieldPath::FieldPath(const RecordInfo &info, std::string_view path, const SymbolTables &tables) {
  if (path.empty()) {
    fail("an empty path");
  }
  // Where the path is: in a struct, an array that needs an index, a SymbolIdOf, or a value
  enum class At { Struct, Array, Dim, Id, Value } at = At::Struct;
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
      at = f.type == FieldType::SymbolIdOf ? At::Id : At::Value;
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
    if (at == At::Id) { // the symbol it names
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
  if (at == At::Id) {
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
  _direct = _steps.empty() || (_steps.size() == 1 && _steps[0].kind == Step::Kind::Offset);
}

FieldPath::FieldPath(const detail::RecordColumn &column, const SymbolTables &tables)
    : _field(column.field), _direct(true) {
  _steps.push_back({Step::Kind::Offset, column.offset});
  if (column.field->type == FieldType::SymbolIdOf) {
    _names = tables.find(column.field->symbol());
    if (_names == nullptr) {
      fail(column.name + " names symbols of " + std::string(column.field->symbol().type) +
           ", which have no table here");
    }
  }
}

} // namespace native::engine

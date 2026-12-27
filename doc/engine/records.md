# Records

Messages and symbols are records: structs of plain data, so that they can be copied, or cast from memory received from
the network or from shared memory. They can have methods. `include/native/engine/Record.hpp` has what they share.

## Rules

- Trivially copyable and standard layout, aligned to 8 bytes at most.
- Explicit padding fields (`_pad0`), so the layout is the same on every compiler.
- Little endian only (x86, ARM), checked at compile time: records are sent as they are in memory.
- Times are `NanoTimestamp` and durations `NanoDuration` (`std::chrono` in nanoseconds, 8 bytes like an `int64_t`,
  see [util](../util.md#time)). A message with a field `NanoTimestamp time` says when it happened: `RecordInfo::timeOffset`
  is where the field is (`NoTimeField` without one), and a [throttle](threads.md#throttledisruptor-node) needs it.

## Type names and IDs

Each record type has a name, written in its struct: `NN_MSG("trading.Order", 1)`. The name is the type that config
files use (`Orders: trading.Order`) and that logs show. The ID is computed from the name at compile time:
`typeIdOf("trading.Order")`, the 64-bit FNV-1a hash of the name. So the ID is a `constexpr`, nobody chooses or
maintains numbers, and every process and build computes the same ID: it can be sent with the data (network, shared
memory). Versions of a type share its name, and so its ID.

Two different names with the same ID (a hash collision: with 10,000 types, about 3 chances in 10^12) are refused when
the engine starts, like one name with two layouts that don't match. Renaming a type changes its ID: for the other
processes it is a new type.

## Constants

A macro first in the struct adds `static constexpr` members, which don't change the layout:

| Message | Symbol | Meaning |
|---|---|---|
| `MSG_TYPE` | `SYM_TYPE` | the name, e.g. `"md.Book"` |
| `MSG_ID` | `SYM_ID` | `uint64_t`, `typeIdOf()` of the name |
| `MSG_VERSION` | `SYM_VERSION` | starts at 1 |
| `MSG_DIMS` | `SYM_DIMS` | number of arrays: 0 is a simple struct |

```cpp
struct OrderMsg {
  NN_MSG("trading.Order", 1)
  uint64_t orderId;
  int64_t price;
  uint32_t qty;
  uint32_t _pad0;

  int64_t notional() const { return price * qty; }
};
```

## Versions

Several structs with the same type are versions of it. A new version:

- only adds fields at the end: fields are never removed, reordered or changed;
- gives each new field the value that a copy from an older version gets: its member initializer, else 0, or what its
  `upgrade(uint32_t fromVersion)` computes after the copy;
- doesn't put a new field in the padding at the end of the old version, which a copy of the old version would fill
  with its padding bytes. A `static_assert` checks it:

```cpp
struct OrderV2Msg {
  NN_MSG("trading.Order", 2)
  uint64_t orderId;
  int64_t price;
  uint32_t qty;
  uint32_t _pad0;
  uint32_t flags; // new in version 2
  uint32_t _pad1;
};
static_assert(sizeof(OrderMsg) == offsetof(OrderV2Msg, flags), "no tail padding a new field could use");
```

Reading another version:

- a newer record is read as it is: an older reader sees the beginning of it (`readsAsIs()`);
- an older record is copied into the newer layout, the new fields with their defaults, then the `upgrade()` of the
  newer struct if it has one (`convertRecord()`, `RecordInfo::defaults`, `RecordInfo::upgrade`). The defaults are the
  member initializers of the newer struct, 0 for a field without one: `T{}`. Those of the elements of an array too.

A record that the engine makes has these defaults as well: a `MsgBuffer`, an element of `push()`, a message read from
JSON without some keys, a row of a table or of PostgreSQL without some values. A symbol has none
(`RecordInfo::defaults` is null): the fields that its table hasn't filled are 0, which tells them from the filled
ones ([filling the levels](symbols.md#filling-the-levels)).

## Arrays

A vector record has up to 8 arrays after the struct. `NN_VMSG` / `NN_VSYM` comes first in the struct, or after the
parent `h` of a derived symbol: it declares one descriptor per array (`dims[]`) and a method for each array. The
descriptors stay at the same place in all versions of a type (`RecordInfo::dimsOffset`):

```cpp
struct Dim { uint32_t offset; uint32_t count; uint32_t capacity; uint32_t elemSize; };

struct BookLevel { int64_t price; uint32_t qty; uint32_t _pad0; };
struct TradeItem { int64_t price; uint32_t qty; uint32_t side; };

struct BookMsg {
  NN_VMSG("md.Book", 1, (BookLevel, levels), (TradeItem, trades))   // MSG_DIMS = 2
  uint64_t instrumentId;
  uint64_t seq;
};

MsgBuffer<BookMsg> book(64, 256);             // capacities, allocated once
book->trades().push()->price = 7;             // an element with its defaults, TradeItem{}; nullptr when full
for (const BookLevel &level : book->levels()) { ... }
```

Memory: the struct, then each array aligned to 8 bytes. `requiredSize<BookMsg>(64, 256)` gives the size.

- The descriptors are at the start, so they never move between versions. A reader finds an array through its
  descriptor, never at a compile time offset: when the struct gets a new field, the arrays move.
- `elemSize` lets an element struct get new fields at the end too: `levels()` steps with the writer's element size.
- All versions of a type have the same arrays.
- `count <= capacity`.

## Bytes from other processes

`validRecord(dims, fixedSize, bytes, size)` checks received bytes before they are read as a record: the buffer is
aligned to 8, it holds the sender's struct, and every array is inside the size and after the struct. The frame from
the network or shared memory carries the ID, the version and the size of the sender's struct, which may be a version
this process doesn't know.

## Fields and text forms

`NN_FIELDS`, last in a struct, lists its fields by name, in their order. It gives the struct static methods to print it
and to read and write JSON and CSV:

```cpp
struct OrderMsg {
  NN_MSG("trading.Order", 1)
  uint64_t orderId;
  int64_t price;
  uint32_t qty;
  uint32_t _pad0;
  NN_FIELDS(OrderMsg, orderId, price, qty)      // padding is not listed: it is not in the text
};

OrderMsg::PrettyPrint(order);       // trading.Order{orderId: 7, price: 70, qty: 7}
OrderMsg::ToJson(order);            // {"orderId":7,"price":70,"qty":7}
OrderMsg::FromJson(json, order);
OrderMsg::CsvHeader();              // orderId,price,qty
OrderMsg::ToCsv(order);             // 7,70,7
OrderMsg::FromCsv(line, order);
```

The text forms are for logs, tests, configs, tools and replays, not for the hot path: they allocate strings, and
between threads and processes a record goes as its bytes.

Field types: `bool`, integers, enums (their number), `float`, `double`, `char[N]` (a text up to its first 0),
`NanoTimestamp`, `NanoDuration`, a struct with `NN_FIELDS` (an object), and arrays of one dimension of these. Another
type doesn't compile. A field listed out of order, or twice, doesn't compile either.

Vector records: the elements need `NN_FIELDS` too (checked at compile time), and the arrays come after the fields:

```cpp
struct BookLevel { int64_t price; uint32_t qty; uint32_t _pad0; NN_FIELDS(BookLevel, price, qty) };
struct BookMsg {
  NN_VMSG("md.Book", 1, (BookLevel, levels))
  uint64_t instrumentId;
  NN_FIELDS(BookMsg, instrumentId)
};
BookMsg::ToJson(*book);             // {"instrumentId":1,"levels":[{"price":100,"qty":5}]}
```

| Value | Pretty print | JSON | CSV |
|---|---|---|---|
| number | `-70`, `0.1` (the shortest text that reads back the same) | the same | the same |
| `bool` | `true` | `true` | `true` (reads `1`, `0` too) |
| `char[N]` | `"AAPL"` | `"AAPL"` | `AAPL`, quoted if it has `,` `"` or a line break |
| `NanoTimestamp` | `2025-12-20T10:00:00.5Z` | the same, quoted (reads nanoseconds too) | the same |
| `NanoDuration` | `1.5s` | the same, quoted (reads nanoseconds too) | the same |
| NaN, infinities | `nan`, `inf`, `-inf` | `"nan"`, `"inf"`, `"-inf"` | `nan`, `inf`, `-inf` |
| struct | `{a: 1, b: 2}` | `{"a":1,"b":2}` | columns `field.a`, `field.b` |
| array of values | `[1, 2, 3]` | `[1,2,3]` | columns `field.0`, `field.1`, `field.2` |
| array of a vector record | `[{...}, {...}]` | `[{...},{...}]` | one column with the JSON array |

Reading sets every field: what the JSON doesn't have gets its default (0 in a symbol), an empty CSV cell is 0, `""`,
false or `UndefinedSymbol`, and padding is 0. A vector record must have its arrays (a `MsgBuffer`): reading replaces
their elements, up to the capacity. JSON keys that are not fields are refused, so a typo in a hand-written message
doesn't go unseen. Errors throw `std::invalid_argument` and name the field: `levels[2].price: 1.5 is not an integer`,
`qty: -1 is not an unsigned integer`, `i8: 128 doesn't fit in 1 byte`.

The fields are also in the `RecordInfo` (`fields`, `elemFields`), so code that has only the `RecordInfo` and the bytes
of a record, such as a node that logs or records any message ([MsgPrinter](nodes.md#msgprinter-logging-messages)),
calls `prettyPrint(info, record)`, `toJson()`, `toCsv()` and the readers (`RecordText.hpp`). A type without
`NN_FIELDS` throws `std::logic_error` there.

`NN_FIELDS` lists the fields by hand because C++23 has no reflection. With the reflection of C++26 the list can be
made from the struct, and the methods stay the same.

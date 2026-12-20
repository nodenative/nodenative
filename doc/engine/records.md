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

## Type IDs

The types of an application are an X-macro list. The position in the list is the ID, counted at compile time from a
first value. IDs are sent with the data, so the list only grows at the end:

```cpp
// Only add at the end: the position is the ID
#define APP_MSG_TYPES(X)       \
  X(Order, "trading.Order")    \
  X(Book, "md.Book")           \
  X(Bool, "bool")
NN_MSG_TYPES(AppMsg, 100, APP_MSG_TYPES)     // AppMsg::Order = 100, AppMsg::Book = 101, AppMsg::Bool = 102

#define APP_SYM_TYPES(X) X(Venue, "venue") X(Stock, "equity.Stock")
NN_SYM_TYPES(AppSym, 100, APP_SYM_TYPES)     // a separate list: a symbol and a message can have the same number
```

The IDs 1 to 99 are nodenative's own types, such as `MainSymbol`: applications start at 100 (`FirstAppTypeId`).
Several lists can start at different IDs. One ID with two types, or one type with two IDs, is refused when the engine
starts.

## Constants

A macro first in the struct adds `static constexpr` members, which don't change the layout:

| Message | Symbol | Meaning |
|---|---|---|
| `MSG_ID` | `SYM_ID` | `uint64_t` from the list |
| `MSG_TYPE` | `SYM_TYPE` | the text of the list, e.g. `"md.Book"` |
| `MSG_VERSION` | `SYM_VERSION` | starts at 1 |
| `MSG_DIMS` | `SYM_DIMS` | number of arrays: 0 is a simple struct |

```cpp
struct OrderMsg {
  NN_MSG(AppMsg::Order, 1)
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
- gives each new field a meaning for 0, "not set", because a copy from an older version has 0 there;
- doesn't put a new field in the padding at the end of the old version, which a copy of the old version would fill
  with its padding bytes. A `static_assert` checks it:

```cpp
struct OrderV2Msg {
  NN_MSG(AppMsg::Order, 2)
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
- an older record is copied into the newer layout, with the new fields 0 (`convertRecord()`).

## Arrays

A vector record has up to 8 arrays after the struct. `NN_VMSG` / `NN_VSYM` comes first in the struct, or after the
parent `h` of a derived symbol: it declares one descriptor per array (`dims[]`) and a method for each array. The
descriptors stay at the same place in all versions of a type (`RecordInfo::dimsOffset`):

```cpp
struct Dim { uint32_t offset; uint32_t count; uint32_t capacity; uint32_t elemSize; };

struct BookLevel { int64_t price; uint32_t qty; uint32_t _pad0; };
struct TradeItem { int64_t price; uint32_t qty; uint32_t side; };

struct BookMsg {
  NN_VMSG(AppMsg::Book, 1, (BookLevel, levels), (TradeItem, trades))   // MSG_DIMS = 2
  uint64_t instrumentId;
  uint64_t seq;
};

MsgBuffer<BookMsg> book(64, 256);             // capacities, allocated once
book->trades().push()->price = 7;             // a zeroed element, nullptr when full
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

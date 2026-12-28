# kdb+

The kdb nodes talk to q, the language of kdb+, over its IPC: TCP connections that carry messages of q objects. This
page describes that layer, `src/engine/KdbIpc.hpp` (internal, not installed with the headers): how a message is read
and written, and what is refused.

## Messages

A message has a header of 8 bytes, then one object:

| Byte | |
|---|---|
| 0 | the byte order: 1, little endian |
| 1 | `Async` (0), `Sync` (1: the sender waits for the answer) or `Response` (2) |
| 2 | 1 when compressed |
| 4-7 | the size of the message, its header included |

`readHeader()` checks the first 8 bytes of a connection's stream and gives the size of the message to wait for.
Only little endian is read and written: q writes in the order of its machine, and every machine it runs on now is
little endian. A message is at most 2 GiB, the limit of the handshake's capabilities up to 3.

## Objects

| Type | What | In the message |
|---|---|---|
| atoms | `Boolean`, `Guid`, `Byte`, `Short`, `Int`, `Long`, `Real`, `Float`, `Char`, `Symbol`, `Timestamp`, `Month`, `Date`, `Datetime`, `Timespan`, `Minute`, `Second`, `Time` | the type negated, the value (a symbol: its text and a `'\0'`) |
| vectors | the same types | the type, an attribute, a count, the items |
| `List` | a general list: objects of any type | the type, an attribute, a count, the objects |
| `Dict`, `SortedDict` | keys and values | the type, two objects |
| `Table` | column names and columns | the type, an attribute, a dict of a symbol vector to a list of columns |
| `Error` | what q answers when a query fails | the type, the text and a `'\0'` |
| functions | `Lambda`, primitives (`Unary`, `Binary`, `Ternary`), `Projection`, `Composition`, iterators (`Each`, `Over`...) | read, to be skipped |

q's times count from 2000-01-01: a `Timestamp` in nanoseconds, a `Date` in days. Nulls are values: the smallest of
an integer type (`0Nj` is `INT64_MIN`), a NaN for floats, an empty symbol. Enumerations (types 20 to 76) are refused:
`value` in q gives their symbols.

`readMessage()` checks a whole message before it gives its object: each count, each size, the types, the end of each
text, and that a table is a dict of symbols to vectors or lists of one size. Objects nested deeper than 256 are
refused. A message that isn't q's throws `std::runtime_error` with what is wrong, as `q IPC: a table of columns of 2
and 3 rows`.

An `Object` is a view into the message, valid as long as its bytes are: nothing is copied or converted. `at<T>(i)`
reads item `i` of a vector, `symbols()` the texts of a symbol vector, `objects()` the objects in a list, `keys()` and
`values()` those of a dict or a table:

```cpp
const kdb::Object update = kdb::readMessage(bytes); // (`upd; `trade; columns)
const kdb::Object columns = update.objects()[2];
for (const kdb::Object &column : columns.objects()) {
  if (column.type() == kdb::Type::Long) {
    int64_t first = column.at<int64_t>(0);
  }
}
```

`Writer` writes objects in that order at the end of a `std::string`: `begin()`, an object, `end()`, which sets the
size of the message and of the string. Until then the string grows ahead of what is written, by twice that at most,
so that a small write is a copy and not a call. `vector()` gives where the items go, so that a column is copied once:

```cpp
std::string out;
kdb::Writer writer(out);
writer.begin(kdb::MessageType::Async);
writer.list(3);              // .u.upd[`trade; columns]
writer.chars(".u.upd");
writer.symbol("trade");
writer.list(2);
std::memcpy(writer.vector(kdb::Type::Timestamp, count), times, count * 8);
writer.symbols(count);
for (std::string_view sym : syms) writer.symbolItem(sym);
writer.end();
```

## Compression

q compresses a message of more than 2000 bytes that goes to another host, when that halves it at least.
`uncompress()` expands one; it checks that each copy stays within what was written, and refuses a message that would
be larger than the size its caller gives. `compress()` writes the bytes that q writes, and returns false when they
would not take half the size or less: q then sends the message as it is. The algorithm is the one of KX's Java client
(`c.java`); the tests compare both directions with messages that q compressed.

## Speed

`kdb_ipc_benchmark`: a batch of 4096 trades of 4 columns is written in 6.3 ns a row, checked in 1.2 and read, all of
its values, in 7.4 to 8.9 (the check included). A message of one row: 33 to 39 ns to write, 118 to 154 to read. q's
compression takes about 50 ns a row, 600 MB/s: faster than a link of 1 Gb/s, slower than one of 10. See
[benchmarks](../benchmarks.md#kdb-ipc).

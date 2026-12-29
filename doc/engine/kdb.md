# kdb+

The kdb nodes talk to q, the language of kdb+, over its IPC: TCP connections that carry messages of q objects. They are
in every build: the IPC is the engine's own code, without a library of KX.

| Node | Does |
|---|---|
| **KdbPublisher** | sends the messages of a ring node to the tables of a q process, as a feed sends them to a tickerplant: a call of `.u.upd` per table and buffer of rows |

```
engine                                                                     q (a tickerplant)
Trades ──> ring ──> KdbPublisher ── (`.u.upd; `trade; columns) ─────────> .u.upd ──> trade
         (Disruptor)  (thread "kdb": buffers   async, a message per buffer
                       of q's bytes)
```

The second part of this page describes the IPC, `src/engine/KdbIpc.hpp` (internal, not installed with the headers):
how a message is read and written, and what is refused. The files of a q database, without q: the DuckDbPublisher
writes them, and DuckDB reads them, through an extension ([duckdb.md](duckdb.md#kdb-a-q-database)).

## Publisher

```yaml
threads:
  - { name: kdb }                      # the node's thread: it writes the rows into q's bytes
  - { name: kdbio }                    # optional: a thread that sends them
nodes:
  - type: Disruptor                    # or ThrottleDisruptor, ConflatedDisruptor
    name: toKdb
    params: { capacity: 8192, messages: [Trades, Quotes] }
  - type: KdbPublisher
    name: toTp
    thread: kdb                        # required
    params:
      ring: toKdb                      # the ring node that carries the messages
      address: tp:5010                 # host:port of the q process
      user: engine                     # optional: for q's -u or -U
      password: ${env:KDB_PASSWORD}    # optional, with a user
      messages:
        Trades: {table: trade}          # table: the message name in lower case by default
        Quotes: {table: quote, symbol: ticker, columns: {bidPrice: bid}}  # other names of columns
      function: .u.upd                 # optional: what q calls with the table's name and its columns (.u.upd)
      format: list                     # optional: list (the columns, as tick.q takes them) or table (list)
      buffer: {size: 4096, copies: 4}  # optional: the rows of a buffer, and the buffers of each table
      flushInterval: 0                 # optional: how long a buffer that isn't full waits for more rows (0)
      sendThread: kdbio                # optional: the thread that sends the buffers (the node's own)
      symbols: main                    # optional: the symbol table that names the symbols (main)
      compress: false                  # optional: compresses a buffer of more than 2000 bytes, when that halves it
      reconnect: 1s                    # optional: wait before connecting again (1s)
      timeout: 10s                     # optional: of the connection, the login and the questions to q (10s)
      sendBuffer: 4194304              # optional: SO_SNDBUF of the connection, in bytes (the system's default)
```

A table gets the columns of the [other formats](tables.md#records-into-a-table-columns-and-paths): `sym`, the name of
the message's symbol (`symbol` names it otherwise), then a column per value of the record (`price`, `inner.x`,
`levels.0`), renamed by `columns`, then a column per path that `columns` adds (`riskFlow.maxQty`, `legs[1].qty`).
The record must have `NN_FIELDS`.

### The columns of q

At the start the node asks q `meta` of each table, and sends the values in the order of q's columns, as vectors of
their types. Each column of q needs a value, and each value a column; a table that doesn't exist, a column without
its value or a value without its column fails the start, which says which: `table trade of q at tp:5010: no column
size for message Trades`. But the first column, if it is a timespan without a value: a tickerplant's tables start with
`time`, which `.u.upd` (tick.q) fills with the time it got the message. The node then sends the others.

| q's column (meta's `t`) | Takes | Sent as |
|---|---|---|
| `b` boolean | `bool` | |
| `x` byte, `h` short, `i` int, `j` long | integers, `bool` (0, 1) | a value out of its range: null (0 for a byte), counted in `outOfRange()` |
| `e` real, `f` float | numbers, `bool` | |
| `s` symbol, `C` string | any value: its text, as in a [CSV](records.md#fields-and-text-forms); the column of the symbol's name | a symbol: text up to a `'\0'`, which q's symbols can't have |
| `p` timestamp, `d` date, `z` datetime | `NanoTimestamp` | since 2000-01-01, q's start of time; a date: the day in UTC |
| `n` timespan, `t` time | `NanoDuration` | a time: milliseconds, toward 0 |
| `" "` (a general column: `([] a:())`) | any value | of its own type: `bool` b, integers j, numbers f, text s, times p, durations n |

Other types (guid, month, minute, second, char, lists of other types) take no value: the start fails. A value without
one is q's null (`0N`, `0n`, an empty symbol or string): a path through `UndefinedSymbol`, a symbol without a name. A
`SymbolIdOf` field is the name of its symbol; a path with `[]` a JSON array, as text. The names of the symbols are
written into q's bytes once per symbol, then copied: a symbol table's name is read once.

### Rings, buffers and connections

The node reads the messages from a ring node, which decides what a publisher does while q is slow: a
[Disruptor](threads.md#disruptor-node) waits, a ThrottleDisruptor drops the messages of a symbol within an interval, a
ConflatedDisruptor keeps the latest of each symbol. A publisher only copies its message into the ring: the node's
thread writes the rows into q's bytes.

Each table has `copies` buffers of `size` rows: a vector per column of q, of the column's type, at its place in the
message ``(function; `table; columns)``, which q evaluates as ``function[`table; columns]``. A row goes straight from
the ring into the buffer, its values cast to the types of the columns: a field at a fixed place of the message, into a
column of its own type (`j i f e b p n`, a text into `C` or `s`), is copied as it is; the others are converted (a
path, another type, the name of a symbol). A buffer goes to q when it is full, or:

- `flushInterval: 0`: at the end of the batch that the ring gave, if no buffer waits to be sent. On an idle
  connection, a message goes in the round of the thread that its rows came in; while q reads slowly, the next rows
  wait in the buffer, and batches grow.
- `flushInterval: 10ms`: when that long passed since its first row (later by a quarter of it at most, 1 ms at
  least, unless the thread is busy).

Then its counts and its size are set, and it goes with one vectored write (`sendmsg`, `WSASend` on Windows): nothing
is copied. `format: table` sends a table of the columns, ``+`sym`price!(...)``: the same bytes after a header, for a
function that takes one (`.u.upd` of tick.q takes a list). Rows keep their order within a table; across tables a
buffer goes when it closes. When all the buffers of a table wait for q, the node stops reading the ring (counted in
`stalls()`) until q took one.

With `sendThread`, that thread owns the connection: it sends the buffers in their order and gives them back, while
the node's thread fills the next ones. It costs a wakeup more per message ([below](#speed)).

Async messages have no answer: a call that q refuses (a `'type` in the function) shows only in q's console. That is
why the node checks the columns first, and checks them again after a reconnect: a table whose columns changed gets
nothing (logged), until a later reconnect finds those of the start.

A connection that is lost, or refused, is logged; the node connects again every `reconnect`. It then sends again the
buffer that didn't go whole: q drops a message that it didn't get whole. One that went whole may be lost with the
connection, as TCP doesn't say what the other side read. Meanwhile rows wait in the buffers, then in the ring. On
stop, the node sends what is left, for up to 5 seconds; then what is left is counted in `dropped()`.

`compress: true` compresses a buffer of more than 2000 bytes when that halves it, as q does for another host; q
expands it. It costs about 1.5 ns a byte ([below](#speed)): for links slower than about 1 Gb/s.

Counters: `written()` (rows of messages that went whole), `messages()`, `dropped()`, `outOfRange()`,
`disconnections()`, `stalls()`.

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

`kdb_publisher_benchmark`: a KdbPublisher sends trades of 12 columns to q over loopback in 72 ns a row in batches of
4096, 93 in batches of 256 (`-O2`), half of what its first version took; the values at a fixed offset of the message,
into columns of their own type, are copied without a conversion. A publish costs the publisher 35 ns in a batch, a
copy into the ring, and 0.8 µs alone: it wakes the node's libuv thread. A trade alone reaches the socket in 11 µs from
a libuv thread, 5 µs from a busy one; a `sendThread` adds a wakeup, 5 µs. See
[benchmarks](../benchmarks.md#kdbpublisher).

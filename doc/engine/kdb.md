# kdb+

The kdb nodes talk to q, the language of kdb+, over its IPC: TCP connections that carry messages of q objects. They are
in every build: the IPC is the engine's own code, without a library of KX.

| Node | Does |
|---|---|
| **KdbPublisher** | sends the messages of a ring node to the tables of a q process, as a feed sends them to a tickerplant: a call of `.u.upd` per table and buffer of rows (`append`), or q's `upsert` of the latest row of each symbol (`latest`) |
| **KdbSubscriber** | publishes the rows of the tables of a q process, as a subscriber of a tickerplant gets them: `.u.sub`, then the updates, read in place |

```
engine                                                                     q (a tickerplant)
Trades ──> ring ──> KdbPublisher ── (`.u.upd; `trade; columns) ─────────> .u.upd ──> trade
         (Disruptor)  (thread "kdb": buffers   async, a message per buffer
                       of q's bytes)

Trades <── KdbSubscriber <── (`upd; `trade; rows) ─────────────────────── .u.pub
            (thread "kdb": the rows read    async, after (`.u.sub; `trade; `)
             where they are in the message)
```

A table of reference data can also come from q, the answer of a query at the load, read in place: the table format
[kdb](tables.md#kdb-a-query-of-q).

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
        Positions: {table: positions, mode: latest}  # q's upsert of the latest of each symbol (append)
        Fills: {table: fills, function: .u.fill}     # a function of its own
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

### Modes: append and latest

`messages` takes what [PgPublisher](postgresql.md#publisher) takes: `table`, `symbol`, `columns` and `mode`, and a
`function` of its own, which replaces the node's for that table.

- **append** (the default) sends every message, a row each: ``(function; `table; columns)``, `.u.upd` by default.
- **latest** keeps a row per symbol in q, as a last value cache: a call of q's `upsert`,
  ``("upsert"; `positions; table)``, which updates the rows whose key is in the table and inserts the others. The
  table of q must be keyed by the symbol's column alone, ``positions:([sym:`$()] qty:`float$())``: the node asks
  ``(keys `positions;meta `positions)`` at the start, which fails for another key, and again after a reconnect, as
  it does the columns. `upsert` fills no time: each column needs a value. It is a keyword of q, not a name of the
  root, so the node sends it as a string, which q evaluates.

With `latest`, the node keeps the last message of each symbol, a copy, and writes the symbols that changed into a
buffer at the end of the ring's batch, or after `flushInterval`: a row per symbol in a message, in the order the
symbols first changed, as q's `upsert` doesn't say which of two rows of a key wins. Rows go as a table, whatever the
`format`. While q is slow, the copies take the next messages: a symbol that changed again sends only its latest, and
the node never stalls the ring. A message without a symbol has no row (counted in `dropped()`). With a `function`,
q calls it with the table instead of `upsert`, and the node asks no keys: the function decides what a row does.

## Subscriber

```yaml
nodes:
  - type: KdbSubscriber
    name: fromTp
    thread: kdb                        # required: the node reads q's messages and publishes on it
    params:
      address: tp:5010                 # host:port of the q process
      user: engine                     # optional: for q's -u or -U
      password: ${env:KDB_PASSWORD}    # optional, with a user
      tables:
        trade: {message: Trades, type: Trade}                  # q's table: the message and its record type
        quote: {message: Quotes, type: Quote, symbol: ticker,  # symbol: the column of the symbols' names (sym)
                columns: {bidPrice: bid}, syms: [AAPL, MSFT]}  # other names of columns; the symbols (all)
      function: .u.sub                 # optional: what q calls with a table and its symbols (.u.sub)
      symbols: main                    # optional: the symbol table where the symbols are added (main)
      unknownSymbols: ignore           # optional: a symbol the table doesn't have: add (default), ignore or fail
      reconnect: 1s                    # optional: wait before connecting again (1s)
      timeout: 10s                     # optional: of the connection, the login and the answers of q (10s)
      receiveBuffer: 4194304           # optional: SO_RCVBUF of the connection, in bytes (the system's default)
```

At each connection the node calls the function once per table, ``(function; `table; syms)``: `` ` `` for all the
symbols, or the list of `syms`. tick.q's `.u.sub` answers ``(`table; rows)``: the empty table, or the rows of a keyed
table, filtered by the symbols. A function of the config may answer the same, or the rows alone: a table, or a keyed
table, whose columns are those of its keys, then of its values (`select by sym from trade`). Its rows are published
first: a snapshot, without a gap before the updates, as q runs one call at a time. Then q sends the updates,
``(`upd; `table; rows)``: a table, or a list of the columns of the answer, in their order. Anything else, `.u.end`
or a table not subscribed to, is counted in `ignored()`; a sync call of q gets an error, as q would wait for an answer.

Each column of q fills the field of its name, as in the
[other formats](tables.md#records-into-a-table-columns-and-paths) (`price`, `inner.x`, `levels.0`, renamed by
`columns`); the column `sym` (`symbol`) names the message's symbol, added to the table if it isn't there. A field of
a symbol's parent reads the column of its short name when there is no column of its full name: `name` for `h.name`, so
the rows of a table of q can fill a symbol table through a
[SymbolSubscriber](symbols.md#symbols-from-messages-symbolsubscriber). Other columns, a tickerplant's `time`, are not
read; a field without a column keeps its default. The record must have `NN_FIELDS`, without arrays of variable size.

| q's column | Fills | |
|---|---|---|
| `b` boolean, `x` byte, `h` short, `i` int, `j` long | integers, `bool` (0, 1), numbers | out of the field's range: the row is dropped |
| `e` real, `f` float | numbers | |
| `p` timestamp, `d` date, `z` datetime | `NanoTimestamp` | from 2000-01-01, q's start of time |
| `n` timespan, `t` time, `v` second, `u` minute | `NanoDuration` | |
| `s` symbol, `C` string, `c` char | text (`char[N]`) | longer than the field: the row is dropped |
| `s` symbol | `SymbolIdOf`: the symbol of that name in its table | not there: the row is dropped; not added |

With `unknownSymbols: ignore`, a row whose symbol, or the name in a `SymbolIdOf` column, isn't in its table is dropped
and counted in `unknownSymbols()`, not in `dropped()`, and the symbol isn't added. `fail` fails the engine at the first,
as over the [network](network.md#unknown-symbols). A row with several values that don't fit counts once, for the first
of its columns in q's order. A name longer than the table's names is a drop in each mode.

A null of q (`0N`, `0n`, `0Np`, an empty symbol or string, `" "`) leaves the field's default, `UndefinedSymbol` in a
`SymbolIdOf`. A row with a value that its field can't hold is dropped and counted in `dropped()`, the others are
published; the first reason of each batch is logged once. The type of each column is read from each message: a column
of no type in the answer's empty table (`([] note:())`) takes its type from the updates.

The rows are read where they are, in the bytes that q sent (only a compressed message is expanded first): a column is
a vector of q, and each one that fills a field has a function chosen for its type and the field's, which decodes the
column into the field of each record. The rows go in chunks of 1024: the records get their defaults, then each column
is decoded into them, a loop without a branch on the type, then they are published in their order. A symbol's name is
looked up once while the next rows have the same.

At the start, the node connects, calls the function for each table and checks the answer: a table that q refuses
(``'trade``), a column that the config names and q doesn't have, or a column that its field can't take fails the start.
Then it closes that connection: q forgets the subscriptions. A connection that is lost, or refused, or a function that
doesn't answer within `timeout`, is logged; the node connects again every `reconnect` and subscribes again: what q
published meanwhile is lost, the snapshot of a function brings it back. A table whose answer the record can't take
gets nothing (logged) until a later connection.

Counters: `received()` (rows published), `dropped()`, `unknownSymbols()`, `ignored()`, `answers()`,
`disconnections()`, `streaming()` (all the tables answered).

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
a libuv thread, 5 µs from a busy one; a `sendThread` adds a wakeup, 5 µs. With `mode: latest` a row costs 80 ns,
the copy of the message 10 of it, and a trade of a symbol that changes again in its batch 14 ns. See
[benchmarks](../benchmarks.md#kdbpublisher).

`kdb_subscriber_benchmark`: a KdbSubscriber reads tick.q's updates of trades of 12 columns from loopback to its
subscribers in 74 ns a row in batches of 4096 (`-O2`), of which TCP takes 13: about 5 ns a value, decoded in place
from the message. A lookup of the symbol's name for each row adds about 30 ns. A trade alone reaches the subscriber
16 µs after q wrote it, of which loopback takes 10: the node adds 1 µs on a busy thread, 6 µs when its libuv thread
sleeps. A string of a list is skipped without a call of the reader: the walks of the message were 29% of a row. See
[benchmarks](../benchmarks.md#kdbsubscriber).

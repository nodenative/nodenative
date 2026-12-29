# Shared memory

An engine instance can put its symbol tables, the cells of its LVC nodes, the rings of its Disruptor nodes and the
cells of its ConflatedDisruptor nodes in shared memory. Tools and other processes on the host can then read them while the engine runs, without asking the engine and
without slowing it down. Readers never write to this memory, and the engine never waits for them.

```yaml
shm: true                      # or { dir: /dev/shm }
symbols:
  - { type: main, capacity: 10000 }
nodes:
  - name: prices
    type: LVC
    params: { symbols: main, messages: [Quotes], shm: true }
  - name: events
    type: Disruptor
    params: { capacity: 4096, messages: [Quotes, Trades], shm: true }
```

```
engine_sample -c engine.yaml -i demo
nnshm_sample ls
nnshm_sample lvc demo prices --symbol AAPL
nnshm_sample tail demo events -f
```

## The instance and its folder

The shared memory takes its name from the instance: `-i NAME` on the command line, `Engine::setInstance()` in code.
A config with `shm` and no instance is refused. All the files of an instance are in one folder,
`<dir>/nodenative.<instance>`:

| | |
|---|---|
| `dir` | `/dev/shm` on Linux (a tmpfs, kept in memory), `$TMPDIR` on macOS, the temporary folder of the user on Windows, or `shm: { dir: ... }` |
| `lock` | the lock of the instance, and the pid of its process |
| `symbols.<type>` | a symbol table |
| `lvc.<node>.<message>` | the cells of one message name of an LVC node |
| `disruptor.<node>` | the ring of a Disruptor node, and the message names it carries; or the cells and keys of a ConflatedDisruptor node |

Bytes of a node or message name other than letters, digits, `-` and `_` become `%XX` in the file name: `lvc.prices.a%2Fb`.

The engine holds the lock (`flock`, `LockFileEx` on Windows) while it runs. The system releases it when the process
ends, however it ends, so a tool can always tell a running instance from one whose process ended. A second process with
the same instance is refused: `shared memory: instance demo runs already, in process 4242`. A crashed process leaves its
files. Tools can still read its last state, and the next start of the instance removes them. A normal stop removes the
folder.

## Segments

Each file is a segment. Its first 4 KiB are a header (`ShmHeader`, `SharedMemory.hpp`):
- a magic number and a layout version,
- the kind of segment, the pid, and the creation time,
- the cache line size of the engine,
- the state: starting, running or stopped,
- the record type: ID, name, version, size, and the capacities of its arrays,
- the parameters of the container, such as cells and copies.

The engine writes a segment under a hidden name (`.new.` and its name), and renames it once the first fields of its
header are written: a reader finds no file, or one with its magic number and size. It then waits for the state
running before it reads the rest.

The container comes after the header. It uses offsets in the segment, never pointers, so every process can map the file
at its own address.

- **Symbol table**: the slots of the symbols, one after the other, then the bytes of each symbol that keys filled
  (`uint32_t`, at the offset `params[2]` of the payload; 0 in segments of older builds, which have none), then the
  levels of its type (`SymbolLevel`, `params[4]` of them from the offset `params[3]`, `params[5]` the one that tells
  symbols apart) for the tables of another level ([between processes](symbols.md#between-processes)). A new symbol
  is written first, then the size of the table in the header (release), so a reader sees only complete symbols. Fields
  that a later key fills are written before their filled size (release): a reader that loads it first (acquire) reads
  them whole. Other fields the engine changes later (`at(id)`) can be read while they change: tools show them as they
  are.
- **LVC**: the cells of `util::LastValueCache`. The publishers run the same code as without shared memory. Readers read
  the cells the way the LVC subscribers in the engine do: they copy, check the version of the copy, and retry if a
  publisher wrote meanwhile. A reader in another process gives up after a bounded number of tries (`tryRead()`), in
  case its publisher died in the middle of a write.
- **Disruptor**: a table of the message names it carries (name, type, version, size, capacities: the type of a frame
  is the index of its name), then the ring of `util::Disruptor`, see below.
- **ConflatedDisruptor**: the same table of message names, the cells of each name (a `util::LastValueCache` of a cell
  per symbol), then a ring of keys, see [Conflated rings](#conflated-rings).

## Disruptor rings

A Disruptor node with `shm: true` puts its ring in shared memory. It then needs no subscriber in the engine, and it is
never an SPSC ring. Its subscribers in the engine work as before, and the publishers still wait for them. Readers in
other processes (`util::DisruptorReader`) never hold the publishers back:

- A reader copies a frame, then reads how far the publishers claimed. If they claimed the frame's slot again meanwhile,
  or the reader finds a newer frame in the slot it expected, the publishers lapped it. It skips to half a ring behind
  them and counts the frames it lost (`lost()`). It never passes on a frame that was overwritten while it copied it.
- For that, the publishers of a shared ring store how far they claimed (one publisher: one more store; several: the
  counter of their CAS is in the segment). On arm64 they also order that store before the frame with a fence
  (`dmb`). On x86 the fence is no instruction. A ring that isn't shared runs no such code: the branch on `shared()`
  is always the same, so the CPU predicts it.

Every frame is a SymbolId, then the record in the version of its message name, with its arrays compacted, as in the
ring of the engine.

## Conflated rings

A [ConflatedDisruptor node](threads.md#conflateddisruptor-node) with `shm: true` puts its cells in shared memory: the
latest message of each name and symbol. Readers in other processes can't use the queues of the subscribers of the
engine, because clearing a key's flag would write to the memory. So the segment has a ring of keys too, (name,
symbol): a publisher writes the cell, then the key into the ring. The ring has about one slot per key (from 64 to
2^18), and nothing waits for its readers. Its subscribers in the engine work as before; it needs none.

A reader in another process (`ConflatedReader`, `ConflatedDisruptorNode.hpp`) follows the ring and reads the cell of
each key, unless it already read that version of the cell. When the publishers lap it, it can't tell which keys it
missed, so it reads every cell again and delivers the ones whose version changed (`scans()`). Either way it gets the
latest message of each key, never an older one after a newer, and never the same one twice. It misses only the
messages that a newer one replaced, like a subscriber in the engine. `From::Snapshot` first delivers every cell that
has a message, then the changes; `From::Latest` delivers only the changes.

Publishing costs one more frame in a ring than without `shm`: a ConflatedDisruptor without `shm` runs no such code.

## Subscribing from another instance

A ShmSubscriber node publishes in its engine the messages of a Disruptor or ConflatedDisruptor node of another
instance on the host, which it reads in that instance's shared memory. It is the shared memory counterpart of the
TcpSubscriber node:

```yaml
nodes:
  - name: fromMd
    type: ShmSubscriber
    thread: md-in                   # its own thread: it reads the ring and publishes on it
    params:
      instance: md                  # the other instance (-i md)
      disruptor: events             # its Disruptor or ConflatedDisruptor node, with shm: true
      messages: [Quotes, "/Book.*/"]  # optional: some of its message names (default: all)
      symbols: main                 # optional: the local table where its symbols get local IDs
      remoteSymbols: main           # optional: its table, of this type or another level (default: the type of symbols)
      unknownSymbols: ignore        # optional: a symbol the local tables don't have: add (default), ignore or fail
      from: latest                  # optional: or oldest, the messages still in its ring first
      wait: 10s                     # optional: how long the start waits for the instance (default 0)
      dir: /dev/shm                 # optional (default: the dir of this engine's shm, or the default)
      latency: true                 # optional: from the read of a message to its handlers' end, see latency.md
threads:                            # optional: the options of its thread, see threads.md
  - name: md-in
    io: libuv                       # or busy: reads without sleeping, on a core of its own (cpu: 3)
    interval: 1ms                   # libuv: how often it reads when nothing woke the thread (1ms at least)
```

The node reads the ring in a periodic poller of its thread: nothing in this process announces a message of another
one, so a thread in libuv mode reads every `interval`, and after each of its events; a busy thread reads in every
round.

- In `init()` it maps the ring and registers its message names here, with the same names. The types come from the
  registry of this process, in any version: an older or newer record is converted, as from the network. A type this
  process doesn't register, or a name that matches nothing, fails the start. So does an instance that doesn't run,
  unless it starts within `wait`.
- The publishers of the other instance never wait for it. When they lap it, it counts the messages it lost (`lost()`)
  and logs how many, at most once a second.
- **ConflatedDisruptor.** It publishes the latest message of each name and symbol that changed, with a
  `ConflatedReader`, and loses none: `from: oldest` publishes every cell that has a message first (a snapshot), and
  `from: latest` only the changes. After a restart of the instance, it starts with a snapshot.
- **Symbols.** The messages carry the IDs of the other instance. The node maps them to local IDs in a vector, by remote
  ID. When a message comes with a remote ID beyond the vector, the node reads the size of the remote table. It adds
  the remote symbols up to that one to the local table, in their order, with their arrays, and extends the vector.
  The other instance wrote a symbol before any message about it, so its ID is always in its table. A symbol that the
  local table has no room for drops its messages (`dropped()`), and the node logs it once. Without `symbols`, messages
  are published with `UndefinedSymbol`. With `unknownSymbols: ignore` the node adds no symbol: the messages that name
  one the local tables don't have, by their symbol or by a symbol ID field, are dropped and counted by
  `unknownSymbols()`, and a symbol's field that names one is `UndefinedSymbol`. `fail` fails the engine at the first
  such message, as over the [network](network.md#unknown-symbols). A symbol is looked up once: one that the local
  table gets later is found after the next restart of the instance. A symbol is copied with the bytes the instance
  [filled](symbols.md#filling-the-levels). One that was partly filled is checked again at each of its messages: a fill
  there before the message was published is in the local table when the message is handled.
- **Symbol ID fields.** With `symbols`, the [SymbolIdOf](symbols.md#a-symbol-in-a-field-symbolidof) fields of the
  messages, and of the symbols that name other symbols (an option's underlying stock), get local IDs too. Each names a
  table of the instance, of the field's type or the only one of a type derived from it, as the instance's engine
  finds it. The node reads it into its own table of that type (or the only one derived from it) as it reads the table
  of the messages' symbols: in the instance's order, and a symbol after those that its identity and its arrays name,
  which the instance had before it. A field out of the identity may name a later symbol, which a fill set: the
  symbol is added filled up to that field, and filled once the one it names is added. So two symbols that name each
  other both get the other one, which the network can't do. An array that names a symbol added after its own names
  `UndefinedSymbol`: the arrays come with a symbol.
- A message that names a symbol the instance doesn't have is dropped (`dropped()`), and so is one that names a symbol of
  a type the instance has no table of (logged when the node maps it); a symbol's field names `UndefinedSymbol`. A
  field that is `UndefinedSymbol` in the instance stays so. Each type the fields name needs a table in this engine,
  and one table in the instance: the start fails otherwise. Without `symbols` the fields keep the IDs of the instance.
  Messages with such fields are copied to be written, with a lookup per field, but those that name only symbols with
  the same ID in both tables: a table that only this node fills has the instance's IDs, since it adds the instance's
  symbols in their order. Those messages are published as they came, of the local version: `translated()` counts the
  others ([benchmarks](../benchmarks.md#symbol-id-fields-in-shared-memory)). A symbol of the local table's own ends that
  for the symbols after it. A symbol that the instance filled partly ends it until the node read the rest: each of its
  messages checks for a fill.
- A message of an older version gets local IDs in the fields that its version has, in its struct and in the elements
  of its arrays, before the `upgrade()` of the local version, which may copy them. A field that its version doesn't
  have gets its default, `UndefinedSymbol`, unless `upgrade()` sets it.
- **Restarts.** Every second, the node checks that the ring still runs, that a process holds the lock of the instance,
  and that the ring's file is still the one it maps: a process killed with `kill -9` doesn't mark its ring stopped, and
  may run again before the node looks. A new run makes new files; its pid is no proof, since the first process of a
  container has pid 1 at each start. When the instance stops or its process ends, the node waits for it, and checks
  again every second. When the instance runs again, the node reads its new ring from the start and maps its symbols
  again: the instance gave them new IDs. `attaches()` counts the times the node mapped the instance. Message names whose
  type or capacities changed can't be published anymore: the node logs an error, and this engine has to restart.

## Reading the LVC of another instance

An LVC node with `from` keeps no cells: its readers (`Engine::addLvcSubscriber()`) read the cells of an LVC node of
another instance, which has `shm: true`. Nothing is published or subscribed in this engine:

```yaml
nodes:
  - name: prices
    type: LVC
    params:
      symbols: main                 # the local table: the readers give its IDs
      messages: [Quotes]            # optional: the names routed to this node (default: all)
      from:
        instance: md                # the other instance (-i md)
        node: prices                # its LVC node
        wait: 10s                   # optional: how long the start waits for the instance (default 0)
        dir: /dev/shm               # optional (default: the dir of this engine's shm, or the default)
```

- When the engine starts, after `init()`, the node maps the segments of the names its readers read. The types come from
  the registry of this process. The start fails if the instance doesn't run within `wait`, if its LVC doesn't keep a
  name that is read, or if its symbol type and the type of the local table don't share a level with the same identity
  ([between processes](symbols.md#between-processes)).
- **Versions.** The readers get a name in the version of the other instance, or in the local one when it is newer: the
  version of the name in the config, else the newest one the registry of this process has. The cells of an older version
  are converted at each read that copies them, with the `upgrade()` of the local version. A record without arrays is
  copied once, into the reader's buffer, and its new fields are 0 until `upgrade()` sets them. A record with arrays is
  copied to a buffer of the thread, then `convertRecord()` writes it in the local layout. `valueSize()` is the size in
  the local version. A reader may use that version or an older one, like any LVC reader. When the other instance runs
  again with a newer version, its cells are converted only while they are older than the local one.
- **Symbols.** A reader gives the local ID of a symbol. The node keeps, for each local ID, the remote ID it found, in
  a vector of the size of the local table. A known ID costs one load. The first read of a symbol takes a lock. The
  node adds the remote symbols it hasn't seen to a private index (never to the local table) and finds the symbol
  there. A symbol that the other instance doesn't have reads `Unset`. The node stores the size of the remote table
  next to it: until that size grows, the next reads of the symbol cost two loads and take no lock.
- The cells are read as in the other instance: the reader copies a cell and checks its version, and never writes. If
  its publisher died in the middle of a write, the read gives up after many attempts and returns `Unset`.
- **Symbols that name symbols.** A symbol whose identity has symbol ID fields (an option told apart by its name and
  its stock) is looked for with the remote IDs of those symbols, found the same way in the tables of the instance that
  their types have. Without one of them, the instance doesn't have the symbol either: the read is `Unset` until its
  table grows.
- **Symbol ID fields.** The symbol ID fields of the messages, in their struct and in the elements of their arrays, hold
  the IDs of the other instance: each read that copies a message writes the local IDs there. For each table that the
  fields name, the node finds the table of the instance as its engine does (of the field's type, else the only one of a
  type derived from it), and keeps a vector of the size of that table: remote ID -> local ID, filled at the first read
  of each, never added to the local table. The remote symbol's identity is looked for in the local table (its own
  `SymbolIdOf` fields first, the same way). A symbol that the local table doesn't have reads `UndefinedSymbol`, until
  the local table grows; a field of a type that the instance has no table of always does, with a warning at the start.
  The start fails without a local table of the type, or with two tables of the instance of types derived from it. A
  message of an older version is translated in the copy of the other instance's record, before its conversion: the
  fields that its version has, which `upgrade()` may then copy. A field it doesn't have gets its default, or the
  value of `upgrade()`. A read cut to the capacity of the reader's buffer translates the fields of the
  struct, not those of the arrays it cut, unless it converts: then the whole record, before it cuts it. An
  `LvcCycleCache` copies again, at each cycle, a message with a field it didn't find, and `changed()` is true when the
  field is found, though the message is the same. The reads of names without symbol ID fields gain one instruction: a
  byte next to what they load sends the others to a function of their own. With two fields, a read that copies a message
  costs 8 ns more, the check of a message that didn't change, in a cycle, 2-4 ns more
  ([benchmarks](../benchmarks.md#symbol-id-fields-of-an-lvc-with-from)).
- **Restarts.** A thread of the node checks every second that the cells still run, that a process holds the lock of the
  instance, and that the cells' file is still the one it maps (a new run makes new files). While the instance is
  stopped, the readers read its last values (`attached()` is false). When it runs again, the node maps its new cells and
  symbols. The readers switch to them with one atomic store; the versions start from 1 again (an `LvcCycleCache`
  copies every symbol again at its next cycle). The memory of an earlier run stays mapped until the node is gone,
  because a reader may still be reading it. `attaches()` counts the runs.

Every page is written once when the engine creates the segment, so the first messages don't page-fault. On Linux,
`/dev/shm` never goes to the disk. On macOS, the system writes `$TMPDIR` files back to the disk from time to time, but
the threads that publish never wait for that.

## The tool

Records are read with the types of the registry, as in the engine. So each application builds its own tool: link
`nodenative_shm_main` with the libraries of its messages and symbols, as its engine does. The tool refuses a type that
it doesn't know, and a known type whose size differs from the segment's.

```cmake
add_executable(nnshm-myapp)
target_link_libraries(nnshm-myapp PRIVATE nodenative_shm_main $<LINK_LIBRARY:WHOLE_ARCHIVE,mymessages>)
```

An application with its own `main()` calls `native::engine::runShmTool(argc, argv)`. The sample builds `nnshm_sample`
from the types of `samples/engine/nodes.cpp`.

```
nnshm [--dir DIR] ls [INSTANCE]
nnshm [--dir DIR] symbols INSTANCE TYPE [--json]
nnshm [--dir DIR] lvc INSTANCE NODE [MESSAGE] [--symbol NAME|#ID] [--json]
nnshm [--dir DIR] tail INSTANCE NODE [-f] [--from oldest|latest] [--count N] [--messages A,B] [--symbols TYPE] [--json]
```

```
$ nnshm_sample ls
demo: running, process 4242, /dev/shm/nodenative.demo
  lvc last VenueStatus: sample.Status version 1, 100 cells by main, 1 set
  symbols main: main version 1, 1 of 100

$ nnshm_sample symbols demo main
0 XLON

$ nnshm_sample lvc demo last
VenueStatus XLON v1: sample.Status{up: 1}

$ nnshm_sample lvc demo last --symbol XLON --json
{"message":"VenueStatus","symbol":"XLON","version":1,"value":{"up":1}}

$ nnshm_sample tail demo events
#0 VenueStatus XLON: sample.Status{up: 1}
```

`tail` prints the messages still in the ring, `--from oldest` (the default), or only the new ones, `--from latest`.
For a ConflatedDisruptor node, it prints the latest message of each name and symbol (`--from oldest`), without the
`#` sequence, then with `-f` the ones that change; its symbols are named from the symbol type of the node.
With `-f` it then follows the ring until `--count` messages are printed or the engine stops. `#0` is the sequence
of the message in the ring. When the publishers lap the tool, it prints `(N messages lost: the publishers overwrote
them)`, or `{"lost":N}` with `--json`. `--messages` prints only some names, and the tool only needs to know their
types. Symbols are named from the table `main`, or `--symbols TYPE`.

Symbols are shown by name: a `MainSymbol`, or a type derived from it. A symbol type with other fields is shown as JSON,
and one without `NN_FIELDS` as `#ID`. A message without `NN_FIELDS` shows its size. The tool returns 0, 1 after an
error, or 2 for a wrong command line. For an instance whose process ended, it prints a warning on stderr and then the
last state.

## In code

```cpp
Engine engine;
engine.setInstance("demo");
engine.shareMemory();                   // before the symbol tables; or "shm: true" in the config
engine.addSymbolTable("main", 10000);   // in the segment symbols.main
```

`SharedMemory` (the folder and its lock), `ShmSegment` (a header and its payload), and `listSharedMemory()` /
`findSharedMemory()` are the pieces the tool uses. `util::MappedFile` maps a file. `util::LastValueCache::start(memory)`
and `attach(memory)` put the cells in memory you give, or read cells that another process publishes.
`util::Disruptor::start(memory)` and `util::DisruptorReader` do the same for a ring.

## Status

Done: symbol tables, LVC, Disruptor and ConflatedDisruptor nodes in shared memory, the ShmSubscriber node, LVC nodes
that read another instance (`from`), and the `ls`, `symbols`, `lvc` and `tail` commands. Next:
- A mode, chosen in the config, where publishers wait for readers in other processes and evict a reader that stops
  responding.

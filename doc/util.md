# Utilities

Building blocks for code that runs on several threads, in `include/native/util/` and `src/util/`, namespace
`native::util`: spin locks, pinning threads to cores, lock-free channels between threads, and latency measures.

| Header | What |
|---|---|
| `Cpu.hpp` | `CacheLineSize`, `cpuRelax()`, `SpinWait` (backoff of waiting loops) |
| `SpinMutex.hpp` | `SpinMutex`, `SpinMutexRW` |
| `ThreadAffinity.hpp` | `pinThread()`, `cpuCount()`, `currentCpu()`, `setThreadName()` |
| `NanoTime.hpp` | `NanoTimestamp`, `NanoDuration`, `parseDuration()`, `formatDuration()` |
| `CpuTicks.hpp` | `cpuTicks()`: the counter of the CPU (rdtsc), the fastest clock for short durations |
| `LatencyReporter.hpp` | latencies counted in a histogram by one thread, their percentiles read by another |
| `SpscRing.hpp` | one thread to one thread, frames of any size |
| `Disruptor.hpp` | many threads to many threads, every subscriber sees every frame; `DisruptorReader` in other processes |
| `LastValueCache.hpp` | the latest value of each cell, readers never wait |
| `LvcCycleCache.hpp` | the cells of a `LastValueCache` as one thread sees them in one cycle of its loop |
| `LvcLocal.hpp` | the latest value of each cell for one thread, fed by that thread (from a `Disruptor`, a socket) |
| `MappedFile.hpp` | a file mapped in memory, shared by the processes that map it |

## Spin locks

```cpp
#include <native/util/SpinMutex.hpp>

native::util::SpinMutex lock;          // one byte
{
  std::lock_guard guard(lock);
  // short critical section
}

native::util::SpinMutexRW table;       // one writer or many readers, eight bytes
{
  std::shared_lock reader(table);      // lock_shared() / unlock_shared()
}
{
  std::unique_lock writer(table);      // lock() / unlock()
}
```

A spin lock waits by looping instead of sleeping in the kernel. Taking a free lock is one atomic instruction, and a
waiting thread continues the moment the lock is released, without a wakeup from the kernel. That suits threads that
each run on their own core, as the threads of the engine do, around critical sections of a few hundred nanoseconds at
most.

Spin locks waste the CPU while they wait, and a holder that the kernel deschedules makes every waiter spin. So:

- Keep critical sections short. Inside one, don't do I/O, don't wait for anything, and don't call code you don't
  know.
- Have no more busy threads than cores. After 16 rounds of backoff, a waiter yields its CPU (`std::this_thread::yield`)
  so that a descheduled holder can finish, but it never sleeps.
- Nothing is recursive: a thread that takes a lock it already holds waits forever.

### SpinMutex

`SpinMutex` meets the standard `Lockable` requirements (`lock`, `try_lock`, `unlock`), so it works with
`std::lock_guard`, `std::unique_lock` and `std::scoped_lock`. `isLocked()` is for checks and tests: its answer can be
stale by the time it returns.

The lock is not fair: the thread that just released it often takes it again before a waiter, because the cache line is
still in its core. A waiter reads the lock in a loop, so the cache line stays shared among the waiters until the holder
releases it, and only then tries to take it. Between reads it waits 1, 2, 4 ... 64 pause instructions (`pause` on x86,
`yield` on arm64). The class `SpinWait` implements this backoff; use it for your own waiting loops.

### SpinMutexRW

`SpinMutexRW` is a readers-writer lock built on a `SpinMutex`. It meets `SharedLockable` (`lock_shared`,
`try_lock_shared`, `unlock_shared`), so it works with `std::shared_lock`.

- A reader increments a counter, checks that no writer holds the lock, and leaves by decrementing the counter.
  Readers don't wait for each other.
- A writer takes the `SpinMutex`, which stops new readers, then waits until the readers that are in have left.
- Writers go first: while a writer holds the lock or waits for it, new readers wait. A steady stream of writers
  can starve the readers, never the other way around. For the same reason, a reader that takes the shared lock a
  second time while a writer waits deadlocks.

Every reader writes the same counter, so its cache line moves between the cores of the readers. On one core,
`lock_shared` + `unlock_shared` take about 12 ns, compared with 36 ns for `std::shared_mutex`. With four readers that
take it all the time, each pair takes about 60 ns. For data that many cores read millions of times per second, use
a structure where readers don't write: a copy per thread, or a sequence lock.

Measured on a 16-core Intel Mac, with clang `-O2`, in nanoseconds per lock + unlock:

| Threads | `std::mutex` | `SpinMutex` | `std::shared_mutex` shared | `SpinMutexRW` shared | `std::shared_mutex` exclusive | `SpinMutexRW` exclusive |
|---|---|---|---|---|---|---|
| 1 | 17 | 7 | 36 | 12 | 39 | 5 |
| 4 | 47 | 9 | 110 | 62 | 325 | 7 |

Under contention, the spin locks look faster partly because they are unfair: one thread takes the lock many times in a
row while its cache line stays in that core. A single waiter can wait much longer than these averages.

## Cache lines

`CacheLineSize` is 64, or 128 on Apple's arm64 chips. Two threads that write different variables in the same cache
line slow each other down (false sharing). Give a lock, or a counter that several threads write, a cache line of its
own:

```cpp
struct Book {
  alignas(native::util::CacheLineSize) native::util::SpinMutex lock;
  // the data the lock protects can share its line
};
```

## Pinning threads

```cpp
#include <native/util/ThreadAffinity.hpp>

std::thread worker([] {
  native::util::setThreadName("book");
  if (auto error = native::util::pinThread(3)) {
    // std::errc::not_supported on macOS, std::errc::invalid_argument for a CPU that doesn't exist
  }
  ...
});
```

A thread pinned to a core keeps its caches, and the scheduler doesn't move it: one source of latency spikes less.
Pin the busy threads to cores that nothing else uses (`isolcpus`, or a cgroup cpuset on Linux). `pinThread()` also
takes a set of CPUs, or another `std::thread`. `threadAffinity()` lists the CPUs the calling thread may run on,
`currentCpu()` says which one runs it now.

Linux and Windows can pin; Windows the CPUs of its first processor group only, 0 to 63 (`std::errc::not_supported` for
the others). macOS has no API for it (`THREAD_AFFINITY_POLICY` is a hint that Apple Silicon ignores): there
`pinThread()` returns `std::errc::not_supported`, and the thread runs unpinned.

## Time

```cpp
#include <native/util/NanoTime.hpp>

native::util::NanoTimestamp now = native::util::nanoNow();    // std::chrono::sys_time<std::chrono::nanoseconds>
native::util::NanoDuration d = native::util::parseDuration("1.5s");   // std::chrono::nanoseconds
std::string text = native::util::formatDuration(d);                    // "1.5s"
std::string iso = native::util::formatTimestamp(now);                  // "2025-12-20T10:00:00.5Z"
native::util::NanoTimestamp t = native::util::parseTimestamp(iso);
```

`NanoTimestamp` is a time of the system clock (UTC since 1970, without leap seconds) and `NanoDuration` a duration,
both in nanoseconds. They are `std::chrono` types, so they convert, compare and print (`std::format("{}", t)`) like
any other, and both are a signed 64-bit count: 8 bytes like an `int64_t` (checked at compile time), about ±292 years
around 1970. Use them in records: they are plain data.

`parseDuration()` reads a number, with a fraction or not, and a unit:

| Unit | | Unit | |
|---|---|---|---|
| `ns` | nanosecond | `m` | minute |
| `us`, `µs` | microsecond | `h` | hour |
| `ms` | millisecond | `d` | day |
| `s` | second | `w` | week |
| `M` | month: 30.436875 days | `Y` | year: 365.2425 days |

A month and a year are the averages of the Gregorian calendar, as `std::chrono::months` and `years`. `-` makes a
duration negative, `0` needs no unit. A duration finer than a nanosecond (`1.0000000001s`) or outside the range is an
error. `formatDuration()` writes the largest unit that shows the duration exactly with at most 9 decimals (`90s` is
`1.5m`, `61s` stays `61s`), and `parseDuration()` reads it back to the same duration.

`formatTimestamp()` writes ISO 8601 in UTC with the decimals the time needs, none to 9: `2025-12-20T10:00:00Z`,
`2025-12-20T10:00:00.123456789Z`. `parseTimestamp()` reads it back, and also a date alone (`2025-12-20`), minutes
without seconds, a space instead of the `T` and no `Z`. A date that doesn't exist or a time outside the range of
`NanoTimestamp` (years 1678 to 2261) is an error.

## Channels between threads

`SpscRing`, `Disruptor` and `LastValueCache` move data between threads without locks or system calls. They share
the same life cycle:

1. Create the channel with a name, then add its publishers and subscribers by name. Each `add` returns a handle.
2. `start()` allocates the memory and chooses the algorithm from the number of publishers and subscribers. It
   throws `std::logic_error` without a publisher (and, for the rings, without a subscriber). After `start()`, nothing
   can be added.
3. Each thread uses its handles. A handle is used by one thread at a time.

The channel keeps the names: `publishers()`, `subscribers()` and `describe()` ("disruptor book: publishers feed;
subscribers strategy, risk") show who uses it, and errors name it: "SPSC ring book: has publisher feed already, replay
is one too many".

A subscriber handle of a ring is move only. Its destructor, or `reset()`, removes the subscriber: before `start()` it
then doesn't count, after `start()` the publishers stop waiting for it. Keep the handle that `addSubscriber()`
returns (it is `[[nodiscard]]`), and destroy it before the channel.

The rings carry frames: a type chosen by the application (below `ReservedFrameTypes`) and bytes, aligned to 8.

```cpp
native::util::Disruptor ring("book", 1024, 256);   // 1024 slots of at most 256 bytes
auto feed = ring.addPublisher("feed");
auto strategy = ring.addSubscriber("strategy");
auto risk = ring.addSubscriber("risk");
ring.start();

// thread of feed: write in place, or copy a value
if (void *frame = feed.tryClaim(QuoteType, sizeof(Quote))) {
  new (frame) Quote{...};
  feed.commit();
}
feed.publish(QuoteType, quote);                     // spins while the ring is full
void *frame = feed.claim(QuoteType, sizeof(Quote)); // spins while the ring is full, then write it and commit()

// thread of strategy
strategy.poll([](const native::util::Frame &frame) {
  if (frame.type == QuoteType) {
    onQuote(frame.as<Quote>());
  }
});
```

`tryClaim()` and `tryPublish()` return `nullptr` and `false` while the ring is full; `claim()` and `publish()` spin
until there is room (`SpinWait`). `poll(handler, batch)` calls the handler for a batch of up to `batch` frames and
returns their number; `poll(handler)` (a batch of 0) takes all the pending frames, at most one ring of them. A frame is valid until the
handler returns. If the handler throws, the frames handled until then and the frame that threw are consumed, and the
exception goes to the caller of `poll()`.

### SpscRing

One publisher, one subscriber, frames of any size up to `maxFrameSize()` (half the capacity minus 8 bytes). The
capacity in bytes is rounded up to a power of 2 (at least 64), for a mask instead of a division. A frame
takes its size rounded up to 8, plus an 8-byte header; at the end of the ring, a padding frame skips to the start.

The publisher keeps the last position of the subscriber that it read, and the subscriber the last position of the
publisher: each reads the other's cache line only when the ring looks full or empty. No CAS, one store with release
semantics per commit and one per `poll()`. Once the subscriber is removed, the publisher drops its frames.

### Disruptor

A ring of fixed-size slots for any number of publishers and subscribers, after the
[LMAX Disruptor](https://lmax-exchange.github.io/disruptor/). The number of slots is rounded up to a power of 2 (at
least 2), so a mask finds the slot of a sequence, not a division: `Disruptor ring("book", 1000, 256)` has 1024 slots
(`slots()`). Every subscriber receives every frame in the order of
the ring, at its own pace; publishers wait for the slowest subscriber when the ring is full.

`start()` chooses the algorithm:

| Publishers | Subscribers | Algorithm |
|---|---|---|
| 1 | any | the publisher takes the next slot with a plain add |
| several | any | publishers take slots with a CAS on a shared counter; slots are a cache line apart |

A publisher writes the slot, then publishes it by storing its sequence number in the slot's header. A subscriber
reads slots until it finds one that is not published yet, then stores how far it got, once per `poll()`. Publishers
read the positions of the subscribers only when their last minimum says the ring is full. A publisher never waits for
another publisher: each publishes its own slot, whatever the slots claimed before it; only subscribers stop at a slot
claimed and not published yet. `usesCas()` tells what `start()` chose, and `slowestSubscriber()` the subscriber that a
full ring waits for.

The sequence of a slot sits in the slot's first cache line, with the start of the frame: a subscriber that reads it gets
the frame in the same miss. An `SpscRing` keeps its head and tail apart from the data, so its reader takes two lines per
frame, and the slots are faster for one publisher and one subscriber too: 112-140 ns against 155-247 ns at p50 from a
publish to a busy reader ([benchmarks](benchmarks.md#between-threads)). Built with `-DNNATIVE_DISRUPTOR_SPSC=ON`,
`start()` uses an `SpscRing` of the same size for one publisher and one subscriber, to measure the difference;
`usesSpsc()` then tells it did.

Frames of several publishers are in the order they took their slots. Each subscriber sees the frames of one publisher
in the order that publisher published them.

`start(memory)` puts the ring in memory you give, `memoryBytes()` bytes aligned to a cache line: a `MappedFile` that
other processes map. There a `DisruptorReader` reads it without writing, so the publishers never wait for it. It copies
each frame, then checks against how far the publishers claimed that they didn't take the slot again meanwhile. When
they lap it, it skips to half a ring behind them and counts the frames it lost. A shared ring needs no subscriber and
is never an `SpscRing`. Its publishers store how far they claimed, with a fence on arm64 (none on x86). A ring started
with `start()` runs none of that.

### LastValueCache

```cpp
native::util::LastValueCache prices("prices", symbolCount, sizeof(Price), 2);   // 2 copies per cell
auto feed = prices.addPublisher("feed");
auto strategy = prices.addSubscriber("strategy");
prices.start();

feed.publish(symbol, price);                                  // thread of feed
Price last;
if (strategy.read(symbol, last).version != seen) { ... }      // thread of strategy
```

The latest value of each of a fixed number of cells, for example one per symbol. A reader gets the latest value and
misses the ones that were replaced before: use it for prices, states and settings, not for events. `read()` returns the
version of the value (0 if the cell was never published) and its size; `version()` alone says whether a cell changed.

Each cell has 1 to 4 copies of its value (`copies`, 2 by default), and a state with the version and, in 2 bits, the
copy with the latest value. A publisher writes the next copy, then switches the state to it, so the readers of the
latest copy are undisturbed. Each copy has a sequence, twice the version of its value, odd while the copy is written. A
reader retries when the sequence is not the one of the state it read, before or after the copy: the copy is being
written, or was rewritten since. That happens only when more than `copies - 1` publishes happen during one read: any
publish with 1 copy, a fourth one with 4 copies. So `read()` returns the version of the state it started from, and the
versions a reader sees never go back. Readers never write shared memory, so they don't slow each other or the
publisher.

The value is copied in words of 8 bytes with atomic loads and stores: plain instructions on x86, `ldar`/`stlr` on
arm64, and ThreadSanitizer checks them. With one publisher, publishing takes no lock; with several, the publishers of
a cell take its `SpinMutex`. Cells are a cache line apart.

A read is short so that publishes rarely come around to its copy. A cell that nobody writes reads in 4-5 ns (32 bytes)
to 11-12 ns (256 bytes). While a publisher writes the same cell all the time, a read of 32 bytes takes 33-46 ns with 2
copies, but 64 bytes take 2 tries (117-130 ns) and 256 bytes 3 (267-282 ns); with 4 copies, every size reads in one
try, and with 1 copy reads of 64 bytes and more take microseconds
([benchmarks](benchmarks.md#last-value-cache)).

A read waits for the cache lines that the publisher keeps taking, so a publisher that writes every few tens of
nanoseconds comes back to a copy of 2 before the read ends. Give such a cell 4 copies.

Against a plain seqlock (one copy, no state), the state and the choice of a copy cost 0.5-0.9 ns per read at
`-O3 -flto` (at `-O2` the layout of the code moves a read by about 1 ns either way) and 2-7 ns per publish. The
seqlock starves under a busy writer like 1 copy does: the copies are what keeps a read short
([benchmarks](benchmarks.md#last-value-cache)). A publisher that keeps its own copy of the states, instead of
loading the cell's, gained nothing measurable.

The cells can be in memory you give, for example a `MappedFile` that other processes map: `start(memory)` with
`memoryBytes()` bytes, aligned to a cache line. Another process reads them with a cache of the same cells, value size
and copies, `attach(memory)` instead of `start()`, and `tryRead()`, which gives up after a number of tries in case the
publisher died in the middle of a write. The engine uses it for its LVC nodes in [shared memory](engine/shm.md).

### LvcCycleCache

```cpp
native::util::LvcCycleCache quotes(prices.addSubscriber("strategy"));   // before prices.start()

while (running) {                                    // the busy loop of one thread
  auto cycle = quotes.begin();                       // the cycle ends with this guard
  const Price &eur = cycle.get<Price>(eurusd);       // reads the cache
  ...
  const Price &again = cycle.get<Price>(eurusd);     // the same value, from this thread's memory
  if (cycle.changed(gbpusd)) { ... }                 // newer than in the last cycle that read it
}
```

A calculation that runs in cycles, a round of a busy loop for example, may read a cell in several places. Through an
`LvcCycleCache`, the first read of a cell in a cycle reads the `LastValueCache`, and the next ones return the same
value from the thread's own memory: the calculation sees one value per cell, and pays for one read. That first read
copies the value only if its version changed since the cycle cache last read the cell (`readChanged()` of the
subscriber): a cell that didn't change costs a load of its state.

Reads exist only in a cycle: `begin()` returns the guard, and its destructor ends the cycle, also when the calculation
returns early or throws. A second `begin()` while a cycle is open throws `std::logic_error`. The cells are read when
first asked for, at different moments, so two cells may come from different moments: values that must agree belong
in one cell. A reference returned stays valid after its cycle, but the next cycle may change the value: don't keep it.
One thread uses the cycle cache; it holds a copy of every cell, `cells * (32 + valueSize rounded up to 8)` bytes.

With 16 cells and no writer, a cycle that reads each cell once costs what direct reads cost for 32 bytes, and less
for larger values, whose copy it skips (256 bytes: 71 against 193 ns at `-O2`); each further read of a cell costs
1-2 ns instead of 4-12 ns. With a writer that changes the cells all the time, reading each cell twice in a cycle is
1.1-1.8x faster than direct reads, 8 times 3.5-5.8x; but reading each once is 1.1-1.8x slower. A cycle that reads
each cell once, of cells that change all the time, reads them directly
([benchmarks](benchmarks.md#cycle-cache)). In the engine, `engine::LvcCycleCache` does the same for the subscriber of
an LVC node ([threads](engine/threads.md#cycle-cache)).

To keep less than the whole value, `LvcCycleTransform` keeps what a function makes of it: a quote's mid price instead
of the quote with its timestamps and status.

```cpp
auto mids = native::util::lvcCycleTransform<Quote>(prices.addSubscriber("strategy"),
                                                    [](const Quote &q) { return (q.bid + q.ask) / 2; });
auto cycle = mids.begin();
double mid = cycle.get(eurusd);
```

The function runs on the thread of the cycles, once per new value of a cell, at its first read in a cycle; an
unchanged cell keeps its result, without a read of its value or a call. It takes `(const In &)` or
`(uint32_t cell, const In &)`, and is a template parameter, so it is inlined. A cell never published reads `Out{}`
with version 0. If the function throws, the exception leaves `get()`, the cell keeps its last result, and the next
`get()` calls it again. A cell takes `24 + sizeof(Out)` bytes instead of `32 + valueSize`: with many cells, they stay
in the caches closer to the core.

With 4096 cells of quotes, read 4 times each in a cycle for their mid price, a cycle through the transform takes
24-26 µs idle (47-88 µs keeping the quotes, 117-268 µs reading the cache directly), and 48-132 µs with a busy writer
(99-231 and 229-628 µs). With a busy writer it loses in some cases, mostly when each cell is read once
([benchmarks](benchmarks.md#cycle-cache)).

### LvcLocal

```cpp
native::util::LvcLocal<double> mids(symbols);        // one thread's table: no atomics

while (running) {
  ring.poll([&](const native::util::Frame &f) {      // the quotes that arrived since the last cycle
    mids.set(f.type, midOf(f.data));                 // the symbol in the type of the frame
  });
  double mid = mids.get(eurusd);                     // local memory only
}
```

The latest value of each cell, kept by the thread that reads it: `set()` replaces a value and increments the cell's
version, `get()` and `version()` read them (version 0: never set). It knows nothing of where the values come from:
the thread feeds it, for example from a `Disruptor` it drains at the start of each cycle. Its memory is aligned to
cache lines, so no other data shares them; T is trivially copyable.

It is the push side of a choice. An `LvcCycleCache` pulls: each cycle reads the cells it is asked for, a load of each
cell's state even when it didn't change, and the publisher never waits. An `LvcLocal` fed by a ring is pushed to: each
cycle handles the values that arrived, every one of them, then reads local memory; a ring that fills makes its
publisher wait, or lose values with `tryPublish()`.

With 4096 cells of which few change, a cycle that reads each cell once takes about 1 µs pushed against 17 µs
pulled; with 16 cells, 10-13 against 47-68 ns. With a writer that publishes all the time, push still wins with 4096
cells (the reader handles a ring of quotes per cycle, 9.5-12 against 46-58 µs, and the writer waits for it), and loses
with 16 cells, where a cycle handles 77-147 quotes for 16 cells ([benchmarks](benchmarks.md#push-or-pull)).

## Latency

```cpp
#include <native/util/LatencyReporter.hpp>
using namespace std::chrono_literals;

// 4096 buckets of 32ns from 0 (the default): up to 131us, longer is an upper outlier
native::util::LatencyReporter latency({.startOffset = 0ns, .bucketSize = 32ns, .bucketCount = 4096});

const uint64_t start = native::util::cpuTicks();       // the thread that records
send(...);
latency.recordSince(start);                             // or record(ticks), recordNanos(ns)

// Another thread, every interval: the stats once the recording thread handed over its histogram
if (std::optional<native::util::LatencyStats> stats = latency.collect()) {
  stats->count; stats->lowerOutliers; stats->upperOutliers;
  stats->min; stats->p50(); stats->p999(); stats->max; stats->mean;   // NanoDuration
  std::string line = stats->format();  // "1000 measures, min 120ns, p1 130ns, ..., p99.9 2.1us, max 15us, mean 180ns"
}
```

`cpuTicks()` reads the counter of the CPU: `rdtsc` on x86-64, `cntvct_el0` on arm64, `steady_clock` elsewhere. It is
the fastest clock for short durations, and not ordered with the instructions around it, which matters only for a few
nanoseconds. `cpuTicksPerSecond()` gives its rate: from the system on macOS (`machdep.tsc.frequency`) and arm64
(`cntfrq_el0`), measured once against `steady_clock` for 10 ms on Linux x86-64 (2.3977 GHz for 2.4 in Docker), so
call it at the start. `ticksToDuration()` converts. The counter has a fixed rate on every core when the CPU has an
invariant TSC (x86-64 since 2008; `cpuTicksInvariant()`), so two reads on two threads make a duration. Apple Silicon
counts at 24 MHz: 42 ns per tick.

A `LatencyReporter` counts the latencies of one thread in a linear histogram, in nanoseconds: `bucketCount` buckets
(1 to 2^24) of `bucketSize` (a power of 2 nanoseconds, so the bucket is a shift) from `startOffset`. A latency below
`startOffset` is a lower outlier, one from `startOffset + bucketSize * bucketCount` on an upper outlier: both are
counted. `record(ticks)` makes nanoseconds of ticks with a multiply and a shift.

`collect()`, on one other thread, gives the latencies since the previous `collect()`: count, outliers, exact min, max
and mean, and the percentiles 1, 5, 10, 25, 50, 75, 90, 95, 99 and 99.9. A percentile is the latency of its rank,
`ceil(p * count)`: the middle of its bucket (or of the outliers' range, between the bounds and min or max), within
`bucketSize / 2`, and exactly min and max for the first and last ranks.

The two threads never write the same memory, and the recording thread has no atomic read-modify-write and no fence.
It writes plain counters in its own histogram; its only atomic is a relaxed load (a plain `mov`) of the collector's
request, a line it only reads. `collect()` asks; at its next `record()`, the recording thread switches to a second
histogram, which the collector cleared, and hands over the full one with a release store. `collect()` returns
`nullopt` until then, and the stats at a later call: a latency counts in one interval, never lost, never skipped.
A thread that records rarely calls `service()` now and then (the engine runs it on a timer of the node's thread), so
that it answers without recording. A reporter allocates its two histograms at the start, 16 bytes per bucket.

`cpuTicks()` reads the clock in 6 ns, `steady_clock::now()` in 35-37 ns; `record()` takes 3.6-3.9 ns, and
`recordSince(cpuTicks())`, two reads of the clock and a record, 12 ns
([benchmarks](benchmarks.md#clock-and-latency-histograms)).

`record()` costs a nanosecond more than `recordNanos()`: the multiply that makes nanoseconds of the ticks. The benchmark
also measures the other design, `LockedReporter`: one histogram that `record()` writes under a `SpinMutex`, taken with
`try_lock()`, and skipped while the collector holds it. The atomic exchange of `try_lock()` costs 4-5 ns on each
record, and the latencies recorded while `collect()` holds the lock (to copy and clear the histogram) are lost: 2% of
them here, so about 20 µs per collect. A min or max that changes is stored, not each time: a store each time chains every record to
the previous one.

The engine's nodes measure their stages with it and a LatencyMonitor node collects them: see
[engine latency](engine/latency.md).

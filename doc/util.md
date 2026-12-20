# Utilities

Small building blocks for code that runs on several threads. They are header-only, in `include/native/util/`,
namespace `native::util`.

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

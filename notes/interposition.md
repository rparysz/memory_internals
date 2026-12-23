# Interposition — LD_PRELOAD & std::pmr — Notes

Two ways to put the Phase A allocator *behind a standard interface* — one at the
C ABI level (the `malloc` symbols), one at the C++ level (`std::pmr`). Both are
scoped demos built to learn the mechanism, not hardened drop-ins.

## Part 1 — the LD_PRELOAD malloc shim

`preload/preload_mem.c`, built as `libpreload_mem.so`. When preloaded
(`LD_PRELOAD=./libpreload_mem.so prog`) it **interposes** libc's
`malloc`/`free`/`calloc`/`realloc` with the tcache, per process, for the whole
program. Small requests (≤ 512 B) go to the tcache. Larger ones — and libc's own
internal buffers — fall back to a direct `mmap`. A 16-byte `{size, source}` header
sits just below each returned pointer so `free()` knows how to release it (tcache
vs `munmap`) and the pointer stays 16-aligned.

### Proven to run (not just "didn't crash")

`LD_DEBUG=libs,bindings` showed `/bin/echo` binding `malloc`, `free`, `calloc`,
`realloc` to `libpreload_mem.so` — *and* libc's own internal calls binding to us
too — plus the **lazy binds resolving after "transferring control"** (`mem_create`,
`mem_alloc`, `pthread_mutex_lock`, `mmap`). That last part is the proof the code
path actually *executed*. This is the GOT/PLT machinery made visible: the loader
writes our address into the GOT slots, and the PLT stubs route the first call
through the resolver. (Deeper study filed under the linking backlog item.)

### The four bugs, each a lesson

Interposing an allocator means it becomes libc's dependency — it gets called from
inside the very facilities it depends on. Four distinct failures, in order:

1. **Exit-ordering.** Stats printed from a `__attribute__((destructor))` (a
   function the runtime calls as the library unloads) using the raw `write(2)`
   syscall vanished when the program was `echo`. Cause: `echo` and the other GNU
   coreutils (the basic commands — `echo`, `cat`, `ls`, …) register a cleanup
   handler with `atexit(close_stdout)`, which at exit flushes and closes stdout
   **and stderr**. `atexit` handlers run last-registered-first (LIFO). The dynamic
   linker registers its own exit handler, `_dl_fini` — the one that runs every
   shared library's destructors, ours included — very early as the process starts,
   while `echo` registers `close_stdout` later. So `close_stdout` runs *first* and
   closes fd 2 before our destructor ever runs, and our `write()` then hits an
   already-closed stderr → the stats are lost. **Fix:** in a load-time constructor
   (a function run as the library loads, before any exit handler), call
   `dup(STDERR_FILENO)` to grab a second descriptor pointing at the same terminal.
   `echo`'s close then only closes the original fd 2 — our duplicate stays open, so
   the destructor's `write()` still lands.

2. **Partial interposition is a correctness bug, not a gap.** With only
   `malloc`/`free` interposed, `calloc`/`realloc` still went to glibc — so a glibc
   pointer freed through *our* `free()` read a bogus header → `munmap(garbage)`.
   Interposing all four is mandatory.

3. ★ **Reentrancy — the big one.** Interposing `calloc` made the program hang. Our
   tcache's first per-thread alloc calls `pthread_setspecific`/`key_create`, and
   glibc's TSD setup `calloc`s internally → *our* `calloc` → *our* `malloc` →
   re-enters the tcache while it holds its mutex / is mid-`pthread_once` →
   deadlock. **Fix:** a `__thread int g_in_alloc` reentrancy guard — a nested
   allocation bypasses the tcache and goes straight to `mmap` (no lock, no
   `pthread_once`), and comes out tagged `SRC_MMAP` so `free()` handles it
   uniformly. This is a legitimate standard technique (sanitizers do the same),
   not a hack.

4. ★ **`-fno-builtin` is required.** After the reentrancy fix it *still* hung —
   this time *spinning*, not blocked. Cause: at `-O2` the compiler recognized the
   `malloc()` + `memset(…,0,…)` idiom inside our `calloc` and rewrote it back into a
   call to `calloc()` → infinite self-recursion. **Fix:** compile the shim with
   `-fno-builtin`, which tells the compiler not to assume/rewrite the standard
   allocation functions when *you* are the one implementing them. (This is what
   glibc / jemalloc / tcmalloc do.)

### How real allocators avoid the guard

The reentrancy guard is the right fix *here* because we keep pthread-key TSD on
purpose (its destructor is our flush-on-exit reclamation). Production allocators
mostly sidestep the whole problem by putting the thread cache in **native
`__thread` TLS** (allocated in the static TLS block at thread creation — no
`malloc`), plus a static bootstrap path for the earliest allocations. A
TLS-native tcache would need `__cxa_thread_atexit_impl` to keep the thread-exit
drain — filed as a deferred mini-project.

> **Hardening note (a wrong guess, kept honest):** I first blamed the hang on
> thread-local storage — the first access to a per-thread variable in a shared
> library can call `malloc` to set itself up, which for an allocator would recurse.
> The backtrace disproved it (the `malloc` loop had already run, so TLS was fine) —
> the real cause was #4. Real allocators sidestep the risk anyway by building their
> TLS so access never calls `malloc` (`-ftls-model=initial-exec`).

### Smaller observations

- **`free ≪ malloc` is normal.** Most allocations live until process exit and are
  never individually freed (the kernel reclaims the whole address space at once).
  `echo` ended `malloc=31, free=2`. Long-running servers would track closely.
- **Overflow guards both ways:** `malloc` checks `n + HDR` (addition), `calloc`
  checks `nmemb * size` (multiply, via `__builtin_mul_overflow`) — the reason
  `calloc` takes the count and size *separately* is to reject the overflow before
  allocating.

### The debugging method (the transferable skill)

Diagnosed the hang with `gdb -p <pid> -batch -ex bt` on the live hung process:

1. **State R (running) vs S (sleeping) first** — R means *spinning*, not blocked. A
   deadlock would be S plus a `futex`/`pthread_mutex_lock` frame.
2. **Innermost frame + stack depth** — `calloc@plt` at the top of a 2-frame,
   non-growing stack = **tail self-recursion** (shallow but spinning).
3. **"Does the source explain it?"** — the source had no loop or self-call, so the
   loop was compiler-introduced → pattern-match to the `malloc`+`memset`→`calloc`
   transform → `-fno-builtin`.

## Part 2 — the std::pmr adapter

`include/mem/pmr_tcache.hpp` — `meminternals::TcacheResource`, a
`std::pmr::memory_resource` backed by the tcache. Small, ≤ 16-byte-aligned
requests go to the tcache. Everything else to an upstream resource (default
`new_delete_resource`).

The clean part, versus the C shim: **`pmr` passes the size *and* alignment back to
`do_deallocate`.** So the same predicate (`bytes ≤ 512 && align ≤ 16`) that decides
"ours vs upstream" at allocation decides it again at deallocation — **no per-block
header or tag needed**, unlike the C `free(void*)` which gets only the pointer.
`do_is_equal` returns `this == &other`: the resource is stateful (owns one tcache),
so its memory is freeable only by it.

`bench/pmr_demo.cpp` drives a `std::pmr::list<int>` (node-based — each node is a
small allocation) through it:

```text
pmr::list size=1000 live_allocations in tcache=1000
after clear: live_allocations=0
```

1000 list nodes served by the tcache through the standard interface, all returned
on `clear()`. **Limitation:** the adapter inherits the tcache's fixed ~1 MiB
arena, so a huge number of small objects would throw `bad_alloc` — fine for a
demo, and exactly the kind of thing a growable-arena design (the deeper C++
memory study) would address.

## References

- **Source**: `preload/preload_mem.c`, `include/mem/pmr_tcache.hpp`,
  `bench/pmr_demo.cpp`
- **Related**: Drepper, *How To Write Shared Libraries* (GOT/PLT, symbol
  interposition, TLS models). CS:APP ch. 7 (linking).

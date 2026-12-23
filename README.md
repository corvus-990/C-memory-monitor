# C-memory-monitor

A lightweight memory leak detector for Linux, written in C. It is loaded into a program with `LD_PRELOAD`, traces every `malloc`, `calloc`, `realloc` and `free` call as it happens, and reports the blocks that were never freed when the program exits. 

Reporting each block is optional and can be enabled by setting the environment variable `MM_LOG` to `1`, `0` just keeps it disabled or just don't declare it at all.

The target program does not need to be recompiled or relinked because this is a dynamic library.

## Features

- Live trace of every allocation and deallocation, with address and size
- Leak report at exit, listing each unfreed block and the total bytes leaked
- Report is still printed when the program exits through `_exit()`, `_Exit()` or a raw `exit` / `exit_group` syscall
- Optional logging mode that logs every single allocation and deallocations with address and size at runtime
- No external dependencies, Bundles Google's single header (BSD-3-Clause) in [third_party/lss](third_party/lss) for raw syscalls.

## Requirements

- Linux with glibc
- GCC or Clang
**Tested on glibc 2.31 and 2.43**

## Build

```sh
make
```

## Usage

Preload the library when starting the program you want to check:

```sh
LD_PRELOAD=./mm.so ./your_program
```

All output is written to a file named after the target program's name followed by its process id (`<name>_<pid>.log`), so it can be kept apart from the program's own output:

```sh
MM_LOG=1 LD_PRELOAD=./mm.so ./your_program 
```

**MM_LOG is an environment variable that is optionally declared, MM_LOG=1 will print all logs to the log file `<name>_<pid>.log` and MM_LOG=0 or no declaration will by default not print the logs but will still print found leaks.**

**If creation of the log file fails the program will print an error message to stderr and will report logs (if enabled) to stderr.**

## Example

[`examples/leaky.c`](examples/leaky.c) makes a few allocations and deliberately leaks one 20-byte block.

```sh
gcc -o leaky examples/leaky.c
MM_LOG=1 LD_PRELOAD=./mm.so ./leaky
```

```text
[MALLOC ]       0x5633b2ae02a0  16 Bytes
[MALLOC ]       0x5633b2ae02c0  8 Bytes
[MALLOC ]       0x5633b2ae02e0  32 Bytes
[FREE   ]       0x5633b2ae02a0
[REALLOC]       0x5633b2ae02c0 -> 0x5633b2ae0310        (64 Bytes)
[FREE   ]       0x5633b2ae02e0
[MALLOC ]       0x5633b2ae0360  64 Bytes
[FREE   ]       0x5633b2ae0310
[FREE   ]       0x5633b2ae0360
[CALLOC ]       0x5633b2ae03b0  20 Bytes


-------MEMORY LEAKS-------
[LEAK   ]               0x5633b2ae03b0  (20 Bytes)
Total leaked bytes: 20B
```
### Reading the trace

| Line | Meaning |
| --- | --- |
| `[MALLOC ] addr size` | `malloc(size)` returned `addr` |
| `[CALLOC ] addr size` | `calloc(n, m)` returned `addr`; the size shown is `n * m` |
| `[REALLOC] old -> new (size)` | the block at `old` was resized to `size` bytes and now lives at `new` |
| `[FREE   ] addr` | `free(addr)` was called |
| `[LEAK   ] addr (size)` | the block was still allocated when the program exited |

`realloc(NULL, n)` is logged as `MALLOC` and `realloc(p, 0)` as `FREE`, because that is how those calls behave. `free(NULL)` is logged with the address `(nil)`.

## How it works

- **Interposition.** Because the library is preloaded, the dynamic linker resolves the program's calls to `malloc`, `calloc`, `realloc` and `free` to the versions defined here. Each wrapper looks up the real function with `dlsym(RTLD_NEXT, ...)`, calls it, and records the result.
- **Bootstrap.** In older glibc versions like **glibc 2.31** `dlsym` may allocate memory while it is looking up the real functions. During that window, requests are served from a small static bump allocator so the wrappers do not recurse into themselves. (Tested on glibc 2.31 and 2.43, see the devlog for details [`DEVLOG.md`](/DEVLOG.md))
- **Tracking.** Every live block is stored in a fixed-size, open-addressing hash table keyed by its address. The table is a static array in the BSS segment, so the monitor never allocates heap memory of its own.
- **Reporting.** A library destructor walks the table when the program exits; anything still in it is a leak. `_exit()`, `_Exit()` and `syscall()` are wrapped as well, so the report is not skipped when a program bypasses the normal exit path.
- **Logging.** Messages are formatted into fixed buffers and written straight to a log file with `write()`.

## Configuration

`HASH_SIZE` in [src/memory_monitor.c](src/memory_monitor.c) sets the capacity of the tracking table. The default is 51,200 entries, which takes about 2.0 MB.

The table does not grow, so `HASH_SIZE` must be larger than the highest number of blocks the program has allocated at the same time. Increase it and rebuild before monitoring allocation-heavy programs. If the targeted program allocates a bigger number of blocks than the hash table's capacity, the monitor will simply print an error message to the log file and will only track the allocations tracked in the table. The target program will not be aborted and will continue its run as expected.

## Limitations

- **Programs that close stderr at exit.** **This limitation happens only if the log file was failed to be created or opened.** GNU coreutils such as `ls` and `cat` close stdout and stderr before library destructors run. Their allocations are traced, but the final leak report is lost.
- **Abnormal termination.** No report is printed if the program is killed by a signal or calls `abort()`.
- **Allocator coverage.** Only `malloc`, `calloc`, `realloc` and `free` are intercepted. Memory obtained through `aligned_alloc`, `posix_memalign` or `mmap` is not tracked.
- **Dynamic linking.** Statically linked binaries never run the dynamic loader, and the loader ignores `LD_PRELOAD` for setuid/setgid for security reasons.
- **Real leaks vs still reachable memory.** The monitor does not differentiate between still reachable memory and real memory leaks, every non freed heap allocation is marked as a memory leak. **(Will work on fixing that)**
- **Exiting main thread with raw syscall(SYS_exit,0):** If the main thread exits with a **raw** syscall SYS_exit and the rest of other threads or the actual last thread does not exit with the syscall the report will not be printed. It is a rare case but still a limitation. Generally speaking if someone kills the main thread it is done with `pthread_exit`, which does not cause any issue and prints the report successfully. 

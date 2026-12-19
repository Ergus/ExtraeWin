Readme
=======

[![Build Status](https://github.com/Ergus/ExtraeWin/actions/workflows/cmake.yml/badge.svg?branch=master)](https://github.com/Ergus/ExtraeWin/actions/workflows/cmake.yml)
[![Coverage Status](https://coveralls.io/repos/github/Ergus/ExtraeWin/badge.svg?branch=master)](https://coveralls.io/github/Ergus/ExtraeWin?branch=master)
[![License: GPL v3](https://img.shields.io/badge/License-GPLv3-blue.svg)](https://www.gnu.org/licenses/gpl-3.0)

This is a very simple multi-platform Instrument based profiler
intended to work in multi-threaded systems (not intended for
distributed memory systems). For more advanced use cases consider
using [Extrae](https://tools.bsc.es/extrae) instead of this.

The main goal is to make it portable into MSWindows and GNU/Linux
systems with a very minimal implementation and support for
multi-threading. Basically because that's what I need ATM.

Everything in a single header to include without requiring extra
shared/dynamic libraries.

Unlike sampler profiler this is an instrumentation profiler intended
to work minimizing the overhead and execution perturbation, and
providing more accurate numbers for system call counters.

Supported platforms
-------------------

A C++17 compiler is required.

| Platform | Toolchain | `INSTRUMENT_PERF` |
|---|---|---|
| GNU/Linux (x86-64 and ARM64, glibc and musl) | GCC, Clang | Yes |
| Windows (x86-64 and ARM64) | MSVC | No |
| Windows with MSYS2 UCRT64 | GCC (MinGW-w64) | No |
| Windows with Cygwin or MSYS2 MSYS | GCC | No |

Each of them has a job in the CI workflow. Where `INSTRUMENT_PERF` is not
available it expands to nothing.

On any other platform the header stops with a compile error when the profiler
is enabled. With `PROFILER_ENABLED` 0 or not defined it compiles everywhere.

Limitations
-----------

- As this is intended to be multi-platform it is not possible to use
function interception in a portable way.

- Due to the nature of the implementation sometimes the trace files
  may become too big; causing some issues with the resulting sizes.

- It is intended to work only with C++ because it relies on RAII and
  static thread local storage constructors and destructors.

The basic steps are:
--------------------

1. Instrument the code like in the `tests/tests_profiler.cpp` example code.

	The example code includes all the different alternatives to instrument the code.

	It is very important to define the `PROFILER_ENABLED` macro **BEFORE** including the
	`Profiler.hpp` header.

		- PROFILER_ENABLED = 0 (or not defined) don't trace anything
		- PROFILER_ENABLED > 0 Emit user defined events (function instrumentation and thread init/stop)

2. Execute your program. This will create a directory called `TRACEDIR_<timestamp>_<pid>` in the current execution path.

   The directory contains the traces (in binary format) and some text files with
   information for the paraver viewer (`Trace.pcf` and `Trace.row`).

3. Process the traces with the parser executable.

	```
	./Parser.x TRACEDIR_<timestamp>_<pid>
	```

	This will create a [Paraver](https://tools.bsc.es/paraver) trace file:

	```
	TRACEDIR_<timestamp>_<pid>/Trace.prv
	```

You can open that file with wxparaver.


Instrumentation macros
----------------------

All macros expand to nothing when `PROFILER_ENABLED` is 0 or not defined.
Nothing else of the profiler is defined then, except `profiler::mutex`, an
alias of `std::mutex`: code that names anything else, such as a `catch` of
`profiler::profilerError`, must be inside `#if PROFILER_ENABLED`.

Names passed to the macros are read once per call site and must be constant.
Values are read on every call.

### `INSTRUMENT_FUNCTION([name])`

Place at the top of a function body. Emits a begin event on entry and an end
event when the enclosing scope exits (RAII). If `name` is omitted the compiler
provided function signature is used (`__PRETTY_FUNCTION__` on GCC/Clang,
`__FUNCSIG__` on MSVC).

Use it once per function, at its top. Its variables have fixed names, so a
second use in a nested block or in a lambda hides the first one, which
`-Wshadow` and MSVC's `/W4` report. Use `INSTRUMENT_SCOPE` there instead.

In a lambda, pass a `name`. Without one, two lambdas with the same parameters
in one function get the same signature on GCC and Clang, so they share one
event, and the second one throws a `profilerError` at its first call.

```cpp
void myFunction() {
    INSTRUMENT_FUNCTION();          // uses compiler signature
    ...
}

void otherFunction() {
    INSTRUMENT_FUNCTION("myFunc");  // custom name
    auto read = [](int column) {
        INSTRUMENT_SCOPE(read_column, 1 + column);  // not INSTRUMENT_FUNCTION
        ...
    };
    ...
}
```

### `INSTRUMENT_FUNCTION_UPDATE(value[, name])`

Emits a new value on the event opened by `INSTRUMENT_FUNCTION` in the same
scope. Use it to annotate phases within a function. `value` must be != 0 and
!= 1. The optional `name` string labels the first value emitted in the PCF
file; if omitted `__FILE__:__LINE__` is used.

```cpp
void myFunction() {
    INSTRUMENT_FUNCTION();
    INSTRUMENT_FUNCTION_UPDATE(2, "init");
    ...
    INSTRUMENT_FUNCTION_UPDATE(3, "work");
    ...
}
```

### `INSTRUMENT_SCOPE(TAG, value)`

Instruments an arbitrary scope identified by `TAG` (a plain C++ identifier).
`TAG` is used as both the event name and the token that connects
`INSTRUMENT_SCOPE_UPDATE` calls to this scope. `value` must be != 0.

```cpp
for (size_t i = 0; i < n; ++i) {
    INSTRUMENT_SCOPE(iteration, 1 + i);
    ...
}
```

### `INSTRUMENT_SCOPE_UPDATE(TAG, value[, name])`

Emits a new value on the event opened by `INSTRUMENT_SCOPE(TAG, ...)` in the
same or a nested scope. Must appear after the matching `INSTRUMENT_SCOPE(TAG)`.
The optional `name` string labels the first value emitted.

```cpp
INSTRUMENT_SCOPE(work, 1);
INSTRUMENT_SCOPE_UPDATE(work, 2, "phase_a");
...
INSTRUMENT_SCOPE_UPDATE(work, 3, "phase_b");
```

### `INSTRUMENT_EVENT(name, value)`

Emits `value` on the event called `name`, once, where the macro is placed.
Nothing is emitted when the scope ends. The same `name` anywhere in the
program is the same event.

```cpp
INSTRUMENT_EVENT("queue_length", queue.size());
```

Value 0 is recorded, but Paraver treats it as "no value", the same as the end
of an event: in its usual views a 0 looks like no event at all. When zeros
matter, offset or skip them at the call site.

### `INSTRUMENT_PERF(name[, name...])` *(Linux only)*

Reads one to four Linux performance counters and emits each value as a
profiler event. A `name` is one of the counters listed below (same names as
shown by `perf list`) or `syscall:<name>`, which counts the calls to that
system call.

The counters of one call form a group: they are read together and their
events carry the same timestamp. All counters of a group must be of the same
kind (hardware, software or syscall).

Each thread opens a group the first time it uses it, starting at zero. Every
emission reports the **total** for that thread since then, so the activity
between two points is the difference between their two values.

```cpp
INSTRUMENT_PERF("cpu-cycles", "instructions");
doWork();
INSTRUMENT_PERF("cpu-cycles", "instructions");  // totals after doWork()
```

The first readings can be 0, for example `page-faults` before any fault;
Paraver shows them as "no value", as described for `INSTRUMENT_EVENT`.

Within a thread, calls with the same set of names share one group. A counter
can belong to only one group per thread: use the same combination of names
wherever a counter appears.

`syscall:<name>` counters need a readable tracefs (`/sys/kernel/tracing`,
root-only by default) and `/proc/sys/kernel/perf_event_paranoid <= 1` or
`CAP_PERFMON`.

If a name is not supported, the group is not valid, or `perf_event_open`
fails (e.g. due to system permission settings or a missing hardware PMU), a
`profilerError` exception is thrown the first time the call runs. The run stops there unless
the caller catches it; a caught failure is retried, and throws again, on
every later call.

Supported hardware counters (`PERF_TYPE_HARDWARE`):

| Name | Description |
|---|---|
| `cpu-cycles` | CPU clock cycles |
| `instructions` | Instructions retired |
| `cache-references` | Last-level cache accesses |
| `cache-misses` | Last-level cache misses |
| `branch-instructions` | Branch instructions retired |
| `branch-misses` | Mispredicted branches |
| `bus-cycles` | Bus cycles |
| `stalled-cycles-frontend` | Cycles stalled in the front-end |
| `stalled-cycles-backend` | Cycles stalled in the back-end |

Supported software counters (`PERF_TYPE_SOFTWARE`):

| Name | Description |
|---|---|
| `cpu-clock` | CPU clock (high-resolution timer) |
| `task-clock` | Clock time attributed to this thread |
| `page-faults` | Total page faults |
| `context-switches` | Context switches (kernel event, see below) |
| `cpu-migrations` | Times the thread migrated to a different CPU (kernel event, see below) |
| `minor-faults` | Minor page faults (no disk I/O) |
| `major-faults` | Major page faults (disk I/O required) |

Counters exclude kernel-mode activity, except `context-switches` and
`cpu-migrations`. The scheduler emits those two from kernel mode, so they
are opened including kernel activity and require
`/proc/sys/kernel/perf_event_paranoid <= 1` or `CAP_PERFMON`.

All counters are opened with `pid=0, cpu=-1`: the kernel attaches each event
to the calling thread and transparently saves/restores the hardware counter on
context switches and CPU migrations, so values always reflect only this
thread's activity regardless of which core it runs on.

### `profiler::mutex`

A replacement for `std::mutex` (`lock`, `unlock`, `try_lock`) that records
lock contention. The `mutex` event takes the value 1 (`Waiting`) while a
thread waits for the lock, the id of the mutex (2 and up, labelled
`mutex_<id>`) while the thread holds it, and 0 on unlock.

```cpp
profiler::mutex m;
std::lock_guard<profiler::mutex> lock(m);
```

At most 65534 mutexes can be created per run. `std::condition_variable` does
not accept it; use `std::condition_variable_any`. With the profiler disabled
it is an alias of `std::mutex`.


Event ID ranges
---------------

Event IDs are stored as `uint16_t` (range 1–65535). Value 0 always means
*end of event* and must not be used as a user value.

- **1–32767**: never assigned automatically. They are available to code that
  registers an event with an explicit id; the macros do not use them.
- **32768–65535**: assigned automatically, in increasing order:
  * 32768 — `ThreadRunning` (thread start/stop)
  * 32769 — `mutex` (instrumented mutex contention)
  * 32770 — `ProfilerFlush`: 1 (`Writing`) while a thread writes its full
    buffer to disk, 0 after. It marks the stall the profiler adds; the final
    write at exit is not marked
  * on Linux, the next 16 ids — the named performance counters
  * then one id per event name, in order of first use (functions, scopes,
    `INSTRUMENT_EVENT` names, `syscall:` counters)

The names and ids of a run are listed in its `Trace.pcf`. A run can register
32768 automatic ids; the next registration throws a `profilerError`.


Event record limits
-------------------

Each event is a 16-byte record: 48-bit timestamp, 16-bit event ID, 16-bit
core, 48-bit value.

Timestamps are clock ticks of a hardware counter with a fixed rate shared by
all CPUs, when one is usable:

- x86-64: the time-stamp counter (`rdtscp`). On Linux the kernel's clock
  source must be `tsc`; on Windows the CPU must report an invariant TSC.
- ARM64: the generic timer's virtual counter (`cntvct_el0`). On Linux the
  kernel's clock source must be `arch_sys_counter`; on Windows it is always
  used. Its rate, and so the time resolution, depends on the chip.

Otherwise, for example on Cygwin, the profiler uses
`std::chrono::steady_clock`, in nanoseconds. Each trace file's header pairs
the ticks of its last flush with nanoseconds, and `Parser.x` converts every
timestamp to nanoseconds with the rate of the file that spans the longest
time. The profiler prints the clock it used at exit.

- Timestamps saturate at 2^48 - 1 ticks: about 27 hours with a 2.9 GHz
  time-stamp counter, about 78 hours at 1 GHz or with `steady_clock`.
- Values saturate at 2^48 - 1.

The first overflow of each field prints a warning to `stderr`; later ones
are silent.

Running the tests
-----------------

Build, then run `ctest` in the build directory.

On Linux the performance counter tests open real counters. They need
`/proc/sys/kernel/perf_event_paranoid <= 1` (or `CAP_PERFMON`) and fail with
"Permission denied" otherwise. To allow it until the next reboot:

```
sudo sysctl kernel.perf_event_paranoid=1
```

Trace example
-------------

The profiler generates one binary trace file per thread. For more details
about the file format see `Parser.cpp`.

For the example provided in `tests/tests_profiler.cpp` the Paraver trace looks like:

![ParaverTrace](images/Trace.png)

Paraver is capable of performing simple data analysis such as generating
histograms.

![ParaverHistogram1](images/Histogram.png)

![ParaverHistogram2](images/Histogram2.png)

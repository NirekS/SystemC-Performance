# SystemC Process Thread Profiler

## Overview

`sc_process_thread_profiler.h` is a **zero-kernel-change, header-only** performance profiler for SystemC simulations. It derives from `sc_process_callback` (see `README_SystemC_Process_Callbacks.md`) and uses the four lifecycle hooks — `process_created`, `process_activated`, `process_halted`, `process_terminated` — to measure per-process CPU time, invocation counts, and simulated idle latency across an entire design, with no modifications to model or application code.

**File:** `tests/profilers/sc_process_profiler.h`
**Namespace:** `sc_core`
**Dependencies:** `sc_process_callback_if.h` (the Tier-1 kernel callback interface), `<systemc.h>`, POSIX `clock_gettime` (Linux/macOS), `/proc/self/task` (Linux only, for per-OS-thread breakdown).

---

## What It Measures

The profiler produces **four orthogonal time buckets** derived automatically from three OS clocks sampled at `start()` and at report time — no manual instrumentation of model or application code is required:

| Bucket | Clock Source | What It Represents |
|--------|-------------|-------------------|
| **Model CPU** | `CLOCK_THREAD_CPUTIME_ID` (per-span) | CPU time actually spent executing each SC process body, attributed individually |
| **Simulation / kernel overhead** | `CLOCK_THREAD_CPUTIME_ID` (aggregate) minus Model CPU | Scheduler, coroutine-switch, and kernel bookkeeping cost on the main SystemC thread |
| **Application / helper-thread CPU** | `CLOCK_PROCESS_CPUTIME_ID` minus `CLOCK_THREAD_CPUTIME_ID` | CPU burned by every other OS thread in the process (camera, audio, logging, network workers, etc.) — derived automatically |
| **Idle / blocking** | Wall clock minus `CLOCK_PROCESS_CPUTIME_ID` | Real time where no thread in the process consumed any CPU (sleep, blocking I/O, hardware wait) |

Additionally, per-process **simulated idle latency** is tracked: the simulated time each process spent waiting between its last `halted` and its next `activated` — i.e. how long it sat idle in simulation time before being re-triggered.

---

## Clock Strategy

### Per-Process Spans — `CLOCK_THREAD_CPUTIME_ID`

Each `process_activated` / `process_halted` pair opens and closes a span timed with `CLOCK_THREAD_CPUTIME_ID` — the CPU time of the **calling thread only** (the SystemC scheduler thread). This is immune to contamination from any other OS threads running concurrently on other cores. The delta is accumulated into `stats::total_runtime_ns` for that process.

### Aggregate Overhead Split — `CLOCK_PROCESS_CPUTIME_ID`

`print_summary()` samples `CLOCK_PROCESS_CPUTIME_ID` (all threads combined) at `start()` and at report time. The difference between the process-wide total and the main thread's own total is exactly the CPU consumed by every other OS thread — derived automatically, with no manual instrumentation.

### Important Caveat

This separation only cleanly isolates work that runs on a **genuinely different OS thread**. Logging, tracing, or file I/O called synchronously on the main SystemC thread, inside a process body, is indistinguishable from model work if it does not block. It only appears as "idle/blocking" if it blocks on a syscall. Use `print_thread_breakdown()` (Linux only) to identify which specific OS threads are consuming the helper-thread CPU.

---

## Class: `sc_process_profiler`

```cpp
namespace sc_core {

class sc_process_profiler : public sc_process_callback {
public:
    struct stats { ... };          // per-process accumulated data

    sc_process_profiler();
    ~sc_process_profiler();        // calls stop() automatically

    void start();                  // register + snapshot clocks
    void stop();                   // unregister

    // sc_process_callback overrides (called by the kernel):
    void process_created    ( sc_process_handle p ) override;
    void process_activated  ( sc_process_handle p ) override;
    void process_halted     ( sc_process_handle p ) override;
    void process_terminated ( sc_process_handle p ) override;

    // Reporting:
    const std::unordered_map<std::string, stats>& all_stats() const;
    void print_stats          ( std::ostream& os = std::cout ) const;
    void print_top            ( int top_n = 10, std::ostream& os = std::cout ) const;
    void print_summary        ( std::ostream& os = std::cout ) const;
    void print_thread_breakdown( std::ostream& os = std::cout ) const; // Linux only
};

} // namespace sc_core
```

### `struct stats` — Per-Process Data

| Field | Type | Description |
|-------|------|-------------|
| `name` | `std::string` | Process name (from `sc_process_handle::name()`) |
| `kind` | `sc_curr_proc_kind` | `SC_METHOD_PROC_`, `SC_THREAD_PROC_`, or `SC_CTHREAD_PROC_` |
| `invocation_count` | `uint64_t` | Number of completed `activated→halted` spans |
| `total_runtime_ns` | `double` | Accumulated this-thread CPU time across all spans (nanoseconds) |
| `last_runtime_ns` | `double` | CPU time of the most recent completed span (nanoseconds) |
| `total_sim_latency` | `sc_time` | Sum of simulated idle time between each `halted` and the next `activated` |
| `last_sim_latency` | `sc_time` | Simulated idle time before the most recent activation |
| `terminated` | `bool` | `true` after `process_terminated` fires |

Private scratch fields (`m_span_start_ns`, `m_went_idle_at`, `m_have_idle_mark`, `m_span_open`) are managed internally and not intended for direct access.

---

## Callback Implementation Detail

### `process_created`
```cpp
void process_created( sc_process_handle p ) override;
```
- Creates a `stats` entry keyed by `p.name()` in `m_stats`.
- Records `sc_time_stamp()` as `m_went_idle_at` — the process is "idle" from the moment it is created until its first activation.
- Sets `m_have_idle_mark = true` so the first `process_activated` can compute the creation-to-first-run latency.

### `process_activated`
```cpp
void process_activated( sc_process_handle p ) override;
```
- If `m_have_idle_mark` is set, computes `sc_time_stamp() - m_went_idle_at` and accumulates it into `total_sim_latency` / `last_sim_latency`.
- Snapshots `CLOCK_THREAD_CPUTIME_ID` into `m_span_start_ns`.
- Sets `m_span_open = true`.

### `process_halted`
```cpp
void process_halted( sc_process_handle p ) override;
```
- Calls `close_span()`: computes `CLOCK_THREAD_CPUTIME_ID - m_span_start_ns`, increments `invocation_count`, updates `last_runtime_ns` and `total_runtime_ns`, clears `m_span_open`.
- Records `sc_time_stamp()` as `m_went_idle_at` for the next latency measurement.

### `process_terminated`
```cpp
void process_terminated( sc_process_handle p ) override;
```
- Calls `close_span()` to capture any final CPU time if the process was active when terminated (e.g. a thread killed mid-execution).
- Sets `stats::terminated = true`.

### `close_span()` — Internal Helper
```cpp
void close_span( sc_process_handle p );
```
Guards against double-close with `m_span_open`. Clamps negative deltas (clock quirks) to zero. This is the only place `invocation_count` is incremented — ensuring it counts **completed** spans only.

---

## Reporting Methods

### `print_stats(os)` — Full Per-Process Table

Prints all tracked processes with columns:

```
Process Name                          Invoc.    CPU Tot(us)  CPU Last(us)  SimLat Tot      SimLat Last     State
------------------------------------------------------------------------------------------------------------
top.cpu_model                           1024        245.123        0.241   100 ns          100 ns          ACTIVE
top.bus_arbiter                          512         18.004        0.035   200 ns          200 ns          ACTIVE
top.uart_rx                               64          2.100        0.033   1 us            1 us            TERMINATED
```

- **CPU Tot/Last** — this-thread CPU time in microseconds.
- **SimLat Tot/Last** — total / most-recent simulated idle time before reactivation.
- **State** — `ACTIVE` or `TERMINATED`.

### `print_top(top_n, os)` — Top N by CPU Time

Sorts all processes by `total_runtime_ns` descending and prints the top `top_n` (default 10), adding an **CPU Avg(ns)** column (average CPU time per invocation):

```
=== Top 10 Processes by CPU Time ===

Process Name                          Invoc.    CPU Tot(us)  CPU Avg(ns)  SimLat Tot
------------------------------------------------------------------------------------------
top.cpu_model                           1024        245.123       239.4   100 ns
top.dma_engine                           256         98.450       384.6   50 ns
```

### `print_summary(os)` — Four-Way Wall-Clock Breakdown

```
=== Simulation Totals (all 47 tracked processes) ===

  Total invocations (all processes):        18432

  Real wall-clock time since start():        3.2 s

  Main Thread (SystemC scheduler):
    Model CPU (sum of all processes):        1.8 s   (72.0% of main thread)
    Simulation/kernel overhead:              0.7 s   (28.0% of main thread)
    Main thread CPU total:                   2.5 s   (78.1% of wall time)

  Application/Helper Threads:
    Helper-thread CPU (all other threads):   0.4 s   (12.5% of wall time)

  Process-Wide Totals:
    Process-wide CPU (all threads combined): 2.9 s   (90.6% of wall time)
    Average CPU utilization:                 0.91 cores
    Idle / blocking (no CPU anywhere):       0.3 s   (9.4% of wall time)
```

When `process_cpu_ns > wall_ns` (multi-core utilization > 1.0), the idle line is suppressed and a note is printed explaining that multiple cores ran concurrently — this is not a measurement error.

### `print_thread_breakdown(os)` — Per-OS-Thread CPU (Linux only)

Snapshots `/proc/self/task` at `start()` and at report time, diffs the per-TID CPU times, and prints a table sorted by CPU consumed:

```
=== Per-OS-Thread CPU Time (from /proc/self/task) ===

TID       Name (comm)         CPU(s)        Note
--------------------------------------------------------
12345     sc_main             2.501
12346     camera_capture      0.312
12347     audio_worker        0.088         created during run
```

- Threads alive at both `start()` and report time are diffed cleanly.
- Threads created after `start()` are shown with their full accumulated CPU time, flagged as `created during run`.
- Threads destroyed before the report call do not appear (no endpoint to diff against).
- Thread names only appear if the thread called `pthread_setname_np()` / `prctl(PR_SET_NAME)`; otherwise the process name is shown for all unnamed threads.

On non-Linux platforms, this method prints a single "not available" line.

---

## Usage

### Minimal Example

```cpp
#include "sc_process_thread_profiler.h"

int sc_main( int argc, char* argv[] )
{
    sc_core::sc_process_profiler profiler;
    profiler.start();                        // register + snapshot clocks

    Top top("top");                          // instantiate design
    sc_core::sc_start( 1, sc_core::SC_MS ); // run simulation

    profiler.print_summary();               // four-way wall-clock breakdown
    profiler.print_top( 10 );              // top 10 processes by CPU time
    profiler.print_stats();                // full per-process table

    // profiler.stop() called automatically by destructor
    return 0;
}
```

### With Per-OS-Thread Breakdown (Linux)

```cpp
profiler.start();
// ... run simulation ...
profiler.print_summary();
profiler.print_thread_breakdown();   // shows camera/audio/worker thread CPU
```

### Accessing Raw Data Programmatically

```cpp
profiler.stop();
for ( auto& kv : profiler.all_stats() )
{
    const sc_core::sc_process_profiler::stats& s = kv.second;
    if ( s.total_runtime_ns > 1e6 )   // processes consuming > 1 ms CPU
    {
        std::cout << s.name
                  << "  invocations=" << s.invocation_count
                  << "  cpu_us=" << s.total_runtime_ns / 1000.0
                  << "  sim_latency=" << s.total_sim_latency
                  << "\n";
    }
}
```

---

## Platform Support

| Feature | Linux | macOS | Windows / other |
|---------|-------|-------|-----------------|
| Per-process span timing (`CLOCK_THREAD_CPUTIME_ID`) | ✓ | ✓ | Falls back to `std::chrono::steady_clock` |
| Process-wide CPU (`CLOCK_PROCESS_CPUTIME_ID`) | ✓ | ✓ | Falls back to `std::chrono::steady_clock` |
| Wall-clock time (`std::chrono::steady_clock`) | ✓ | ✓ | ✓ |
| Per-OS-thread breakdown (`/proc/self/task`) | ✓ | ✗ | ✗ |

On platforms without `clock_gettime`, all three clocks fall back to `std::chrono::steady_clock`. The four-way breakdown degrades gracefully: Model CPU and kernel overhead are still computed correctly; the helper-thread split becomes zero (wall ≈ process CPU ≈ thread CPU since all three use the same clock).

---

## Design Decisions

### No Kernel Changes Required

All data is stored in `sc_process_profiler::m_stats` — an `unordered_map<string, stats>` owned by the profiler object itself. Nothing is added to `sc_process_b`, `sc_simcontext`, or any other kernel class. The profiler is a pure user-space consumer of the Tier-1 callback API.

### `CLOCK_THREAD_CPUTIME_ID` for Per-Span Attribution

Using the calling-thread clock (rather than wall clock or process clock) means that if a camera capture thread or audio worker thread is burning CPU on another core while a SystemC process is executing, that other-thread CPU does not contaminate the SystemC process's attributed time. Each process's `total_runtime_ns` reflects only the CPU it actually consumed on the scheduler thread.

### Simulated Latency Tracking

`m_went_idle_at` is set at both `process_created` and `process_halted`. This means `total_sim_latency` accumulates the simulated time from creation-to-first-run, plus every subsequent wait-to-resume interval. This answers: "how much simulated time did this process spend waiting, in total?"

### `invocation_count` Counts Completed Spans

`invocation_count` is incremented only inside `close_span()`, which is called from `process_halted` and `process_terminated`. A process that is currently active (span open) does not yet have its current execution counted. This ensures `total_runtime_ns / invocation_count` is always a valid average.

### `m_span_open` Guard

`close_span()` checks `m_span_open` before doing anything. This prevents double-counting if `process_terminated` fires on a process that already had its span closed by `process_halted` (e.g. a thread that called `wait()` and was then killed while suspended — `halted` fires at the `wait()`, `terminated` fires at the kill; the second `close_span()` is a no-op).

---

## Limitations

- **Single-threaded SystemC only.** The profiler assumes the SystemC scheduler runs on one OS thread. If `sc_process_callback` hooks are fired from multiple OS threads simultaneously, `m_stats` access is not mutex-protected and data races will occur.
- **Process name as key.** Stats are keyed by `p.name()`. If two processes share the same hierarchical name (which SystemC prevents in practice), their stats would be merged.
- **`print_thread_breakdown()` misses short-lived threads.** Threads created and destroyed entirely between `start()` and the report call do not appear. Use `perf record --per-thread` for those.
- **Synchronous overhead on the main thread is not separable.** Logging, tracing, or file I/O called synchronously inside a process body on the main SystemC thread appears as that process's CPU time (if non-blocking) or as idle/blocking time (if it blocks on a syscall). Only work genuinely offloaded to another OS thread is cleanly separated.
- **`process_halted` is not fired on kill/exception paths for SC_METHOD.** A method process that is killed mid-simulation will have its final span closed by `process_terminated` via `close_span()`, not by `process_halted`. This is correct behaviour — `close_span()` is called from both.

---

## Relationship to the Callback Interface

```
┌─────────────────────────────────────────────────────────┐
│  sc_process_profiler  (this file)                       │
│  derives from sc_process_callback                       │
│  registered via sc_add_process_callback_all()           │
│                                                         │
│  process_created()    → init stats entry, mark idle     │
│  process_activated()  → compute sim latency, start span │
│  process_halted()     → close span, mark idle           │
│  process_terminated() → close span, mark terminated     │
└──────────────────────────┬──────────────────────────────┘
                           │ inherits from
┌──────────────────────────▼──────────────────────────────┐
│  sc_process_callback  (sc_process_callback_if.h)        │
│  registered in sc_process_callback_registry             │
│  owned by sc_simcontext                                 │
└──────────────────────────┬──────────────────────────────┘
                           │ fired by kernel injection points
┌──────────────────────────▼──────────────────────────────┐
│  SystemC Kernel                                         │
│  sc_process_b ctor      → created()                     │
│  run_process()          → activated() / halted()        │
│  suspend_me()           → halted() / activated()        │
│  sc_thread_cor_fn()     → activated() / terminated()    │
│  kill_process()         → terminated()                  │
└─────────────────────────────────────────────────────────┘
```

For full details on the kernel callback injection points, see `README_SystemC_Process_Callbacks.md`.

# Custom SystemC-3.0.1 Performance

Adds process-level performance profiling to the SystemC 3.0.1 kernel: a
callback interface that fires on process lifecycle events
(created/activated/halted/terminated), plus a family of header-only
profiler utilities built on top of it. This exists because generic
sampling profilers cannot attribute CPU time to
individual SystemC processes — every process in a simulation shares one
OS thread, so a tool like `perf` sees only "the simulation," not which
process was logically running. These profilers hook the kernel directly
and know the answer.

## Directory layout

```
.
├── Makefile
├── README.md
├── Systemc_kernel_NOTES.md
├── README_profiler.md
├── NOTES.md
├── install.csh                    # Download Systemc3.0.1 and apply  kernel changes automatically
├── setup_systemc_performance.sh
├── systemc_performance_home.zip     # packaged library (see setup script)
├── systemc_performance_files.zip  # Only modified files
└── tests/
    ├── profilers/                   # the profiling utilities themselves
    │   ├── sc_core_utilization.h
    │   ├── sc_process_profiler.h
    │   ├── sc_process_profiler_delta_cycle_analysis.h
    │   ├── sc_process_profiler_delta_cycle_max_process.h
    │   └── sc_process_profiler_delta_cycle_process_tracker.h
    ├── sample_test_max_delta_at_time.cpp
    ├── sample_test_multithread_cpu.cpp
    ├── sample_test_process_delta_advance.cpp
    └── test_wait_exclusion.cpp
```

## Setup from Zip File

```bash
./setup_systemc_performance.sh
```
## Install SystemC and apply changes

```bash
./install.sh
```

## Building and running a test

```bash
make TEST=tests/test_wait_exclusion.cpp
make run
```

See "Make options" below for the full target list.

## The profilers (`tests/profilers/`)

Five header-only files, each `#include`-able independently depending on
which capability you need:

- **`sc_process_profiler.h`** — the core: per-process CPU time (invocation
  count, total/last, this-thread-scoped via `CLOCK_THREAD_CPUTIME_ID`),
  simulated-latency and wall-clock-latency between activations, the
  four-bucket wall-time summary (`print_summary()`), and per-OS-thread
  breakdown (`print_thread_breakdown()`). Start here for general-purpose
  profiling of a design.
- **`sc_core_utilization.h`** — core/thread utilization reporting, built
  on the same `CLOCK_PROCESS_CPUTIME_ID` vs. `CLOCK_THREAD_CPUTIME_ID`
  diff mechanism as the core file's `print_summary()`; use when the
  primary question is "how many CPU cores' worth of work is actually
  running concurrently" (background threads, camera/audio pipelines, a
  library's own internal thread pool).

## WIP ##
- **`sc_process_profiler_delta_cycle_analysis.h`** — per-process NewT vs.
  ReEval CPU/invocation split, and per-simulated-time delta cycle counts.
  Use when a process's cost doesn't line up with how much simulated time
  it represents (see `NOTES.md`'s ReEval explanation).
- **`sc_process_profiler_delta_cycle_max_process.h`** — finds the true
  maximum delta-cycle count observed anywhere in the run and every
  simulated time tied at it (the maximum is frequently NOT unique — one
  real run showed 270+ tied instances, consistent with a periodic
  per-frame pattern), plus per-storm process breakdown via a capped,
  optionally time-windowed global activation log.
- **`sc_process_profiler_delta_cycle_process_tracker.h`** — detailed
  per-invocation tracking for one named process at a time: full timeline
  (sim time, wall gap before it, CPU cost, NewT/ReEval), plus a
  "Prior-Delta Candidate(s)" correlation column showing which process(es)
  ran immediately before each activation.



## Make options

```bash
make [TEST=path/to/file.cpp]   # compile the given test (default: tests/test_wait_exclusion.cpp)
make run                        # run the compiled test.exe
make perf                       # profile test.exe with `perf record`
make perf-report                # open perf's interactive TUI report
make perf-report-stdio          # print perf's report to stdout (pipeable, greppable)
make perf-per-thread            # perf report sorted by pid/comm/symbol -- per-OS-thread view
```

`TEST` selects which sample/test file to build — override it per
invocation rather than editing the Makefile:
```bash
make TEST=tests/sample_test_process_delta_advance.cpp
make run
```

The `perf*` targets are for cross-checking the custom profilers against a
generic sampling profiler (see `NOTES.md`) — useful for confirming a
finding two independent ways, as was done repeatedly during development
(e.g. cross-validating `main_state`'s dominant cost via both tools before
trusting it).

## Kernel changes

See `NOTES.md` for what each modified/new file actually does. Summary
list (from `systemc_modified` vs. stock SystemC 3.0.1):

**Modified:**
- `src/CMakeLists.txt` — adds the new `sc_process_callback_registry.cpp`
  to the library's source list
- `src/sysc/kernel/sc_method_process.cpp` / `.h`
- `src/sysc/kernel/sc_process.cpp` / `.h`
- `src/sysc/kernel/sc_simcontext.cpp` / `.h`
- `src/sysc/kernel/sc_thread_process.cpp` / `.h`
- `src/systemc` (the umbrella header — no file extension)

**New:**
- `src/sysc/kernel/sc_process_callback_if.h`
- `src/sysc/kernel/sc_process_callback_registry.h`
- `src/sysc/kernel/sc_process_callback_registry.cpp`

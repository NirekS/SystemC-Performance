# SystemC Process Instrumentation Callback Interface

## Overview

This document describes the **Tier-1 process instrumentation callback interface** added to the SystemC 2.3 kernel. It provides zero-overhead process lifecycle observability — allowing tools, profilers, and monitors to observe when processes are created, activated, halted, and terminated.

**Based on:** Bhattacharya, Katuri, Motel, *"A Complete SystemC Process Instrumentation Interface and Its Application to Simulation Performance Analysis"*, DVCon 2016 (Cadence Design Systems).

**Tier-1 scope:** Design-wide (global) registration only. Four lifecycle events: `process_created`, `process_activated`, `process_halted`, `process_terminated`. Per-handle and per-module granularities, plus `process_control_construct_invoked()` and `reset_signal_changed()`, are deferred to later tiers.

---

## Files Summary

| File | Type | Purpose |
|------|------|---------|
| `sysc/sc_process_callback_if.h` | **New** | Defines `sc_process_callback` base class and global registration API |
| `sysc/sc_process_callback_registry.h` | **New** | Internal kernel registry: stores and dispatches callbacks |
| `sysc/sc_process_callback_registry.cpp` | **New** | Implements `sc_add_process_callback_all` / `sc_remove_process_callback_all` |
| `sysc/sc_simcontext.h` | Modified | Added `m_process_cb_registry` member and `get_process_cb_registry()` accessor |
| `sysc/sc_simcontext.cpp` | Modified | `init()` allocates registry; `clean()` deletes it |
| `sysc/sc_process.cpp` | Modified | `sc_process_b` constructor fires `created()` callback |
| `sysc/sc_method_process.h` | Modified | `run_process()` fires `activated()` / `halted()` around `semantics()` |
| `sysc/sc_method_process.cpp` | Modified | `kill_process()` fires `terminated()` callback |
| `sysc/sc_thread_process.h` | Modified | `suspend_me()` fires `halted()` before yield, `activated()` after resume |
| `sysc/sc_thread_process.cpp` | Modified | `sc_thread_cor_fn()` fires `activated()` at start, `terminated()` at end |

---

## New Files

### `sc_process_callback_if.h` — User-Facing Interface

Defines the abstract base class users derive from, plus the global registration API.

```cpp
class SC_API sc_process_callback {
public:
    // Called when a method or thread is created (static or via sc_spawn()).
    virtual void process_created    ( sc_process_handle process ) {}

    // Called before invoking a method, or before resuming/first-starting a thread.
    virtual void process_activated  ( sc_process_handle process ) {}

    // Called after a method completes, or after a thread suspends (wait()).
    virtual void process_halted     ( sc_process_handle process ) {}

    // Called after a thread returns or is killed, or after a method is killed.
    virtual void process_terminated ( sc_process_handle process ) {}

    virtual ~sc_process_callback() {}
protected:
    sc_process_callback() {}
private:
    sc_process_callback( const sc_process_callback& );             // disabled
    sc_process_callback& operator=( const sc_process_callback& );  // disabled
};

// Global (design-wide) registration API
SC_API bool sc_add_process_callback_all   ( sc_process_callback* callback );
SC_API bool sc_remove_process_callback_all( sc_process_callback* callback );
```

**Design notes:**
- All virtual methods have **empty default implementations** — override only the events you need.
- **Protected constructor** prevents direct instantiation; must be subclassed.
- **Copy/assign disabled** to prevent accidental object slicing.
- `sc_process_handle` is passed **by value** — provides safe, reference-counted access without exposing raw kernel pointers.

---

### `sc_process_callback_registry.h` — Internal Kernel Registry

Owned by `sc_simcontext`. Stores the list of registered callbacks and dispatches lifecycle events.

```cpp
class sc_process_callback_registry {
public:
    bool register_callback  ( sc_process_callback* cb );
    bool unregister_callback( sc_process_callback* cb );

    inline bool empty() const;

    inline void created    ( sc_process_handle p ) const;
    inline void activated  ( sc_process_handle p ) const;
    inline void halted     ( sc_process_handle p ) const;
    inline void terminated ( sc_process_handle p ) const;

private:
    typedef std::vector<sc_process_callback*> storage_type;
    storage_type m_cb_vec;
};
```

**Key design decisions:**

| Concern | Solution |
|---------|----------|
| Zero overhead when unused | Every dispatch method begins with `if (SC_LIKELY_(m_cb_vec.empty())) return;` — a single correctly-predicted branch when no callbacks are registered |
| Exception safety | `do_dispatch()` wraps each callback in try/catch; `sc_report` exceptions are re-thrown; all others are converted to `SC_REPORT_ERROR` and swallowed — user bugs cannot corrupt the scheduler |
| Duplicate registration | `register_callback()` does a linear scan; issues `SC_REPORT_WARNING` and returns `false` on duplicate |
| Missing unregistration | `unregister_callback()` issues `SC_REPORT_ERROR` and returns `false` if not found |

---

### `sc_process_callback_registry.cpp` — Global API Implementation

```cpp
bool sc_add_process_callback_all( sc_process_callback* callback ) {
    if (!callback) return false;
    sc_simcontext* simc = sc_get_curr_simcontext();
    if (!simc) return false;
    sc_process_callback_registry* registry = simc->get_process_cb_registry();
    if (!registry) return false;
    return registry->register_callback(callback);
}

bool sc_remove_process_callback_all( sc_process_callback* callback ) {
    // symmetric null checks, then registry->unregister_callback(callback)
}
```

**Three-level null guard** defends against calls before the simulation context is initialized. Routes through `sc_get_curr_simcontext()` — the existing global simulation context singleton.

---

## Modified Files

### `sc_simcontext.h` / `sc_simcontext.cpp`

**Header additions:**
- Forward declaration: `class sc_process_callback_registry;`
- `friend class sc_process_callback_registry;`
- Private member: `sc_process_callback_registry* m_process_cb_registry;`
- Public inline accessor: `sc_process_callback_registry* get_process_cb_registry() { return m_process_cb_registry; }`

**Constructor / `init()` / `clean()`:**
```cpp
// init():
m_process_cb_registry = new sc_process_callback_registry;

// clean():
delete m_process_cb_registry;

// constructor initializer list:
m_process_cb_registry(0)
```

---

### `sc_process.cpp` — Process Creation (`created`)

At the **end of the `sc_process_b` base constructor**, after all members are initialized:

```cpp
sc_process_b::sc_process_b( ... ) {
    // ... all member initialization ...
    m_timeout_event_p = new sc_event( sc_event::kernel_event, "free_event" );
    sc_process_handle process_h( this );
    simcontext()->get_process_cb_registry()->created(process_h);  // ← NEW
}
```

Fires for **all process types** (method, thread, cthread) since all inherit from `sc_process_b`. Covers both static elaboration-time processes and dynamic `sc_spawn()` processes.

---

### `sc_method_process.h` — Method Activation and Halt (`activated`, `halted`)

Inside the `run_process()` inline method, wrapping the `semantics()` call:

```cpp
inline bool sc_method_process::run_process() {
    bool restart = false;
    do {
        try {
            simcontext()->get_process_cb_registry()->activated(sc_process_handle(this)); // ← NEW
            semantics();
            simcontext()->get_process_cb_registry()->halted(sc_process_handle(this));    // ← NEW
            restart = false;
        }
        catch( sc_unwind_exception& ex ) {
            ex.clear();
            restart = ex.is_reset();   // halted NOT called — process is resetting/dying
        }
        catch( ... ) {
            // error path — halted NOT called
            return false;
        }
    } while( restart );
    return true;
}
```

- `activated` fires **before every method invocation** (including after a self-reset loop).
- `halted` fires **only on normal return** — not on exception or kill paths.

---

### `sc_method_process.cpp` — Method Termination (`terminated`)

Inside `kill_process()`, after the process is disconnected from all events:

```cpp
void sc_method_process::kill_process(...) {
    // ... descendant propagation, zombie/unwinding checks ...
    if ( next_runnable() != 0 )
        simcontext()->remove_runnable_method( this );
    disconnect_process();
    simcontext()->get_process_cb_registry()->terminated(sc_process_handle(this)); // ← NEW
    m_throw_status = THROW_KILL;
    if ( sc_get_current_process_b() == this )
        throw sc_unwind_exception( this, false );
}
```

Fires **after** `disconnect_process()` (process is already a zombie) but **before** the kill exception is thrown. The `sc_process_handle` is still valid at this point.

---

### `sc_thread_process.h` — Thread Suspend/Resume (`halted`, `activated`)

Inside `suspend_me()`, bracketing the coroutine yield:

```cpp
inline void sc_thread_process::suspend_me() {
    sc_simcontext* simc_p = simcontext();
    sc_cor*         cor_p = simc_p->next_cor();

    if( m_cor_p != cor_p ) {   // only if actually switching coroutines
        simc_p->get_process_cb_registry()->halted(sc_process_handle(this));    // ← NEW
        simc_p->cor_pkg()->yield( cor_p );
        simc_p->get_process_cb_registry()->activated(sc_process_handle(this)); // ← NEW
    }
    // ... throw/reset handling ...
}
```

- `halted` fires **immediately before** the coroutine yield (thread gives up the CPU).
- `activated` fires **immediately after** the coroutine yield returns (thread regains the CPU).
- The `m_cor_p != cor_p` guard prevents spurious callbacks on self-yield (suicide case).
- Covers **all** `wait()` variants since they all call `suspend_me()`.

---

### `sc_thread_process.cpp` — Thread First Start and Termination (`activated`, `terminated`)

Inside `sc_thread_cor_fn()`, the coroutine entry function:

```cpp
void sc_thread_cor_fn( void* arg ) {
    sc_simcontext*   simc_p   = sc_get_curr_simcontext();
    sc_thread_handle thread_h = reinterpret_cast<sc_thread_handle>( arg );

    simc_p->get_process_cb_registry()->activated(sc_process_handle(thread_h)); // ← NEW (first start)

    while( true ) {
        try { thread_h->semantics(); }
        catch( sc_user  ) { continue; }
        catch( sc_halt  ) { ... }
        catch( const sc_unwind_exception& ex ) { ex.clear(); if(ex.is_reset()) continue; }
        catch( ... ) { ... set error ... }
        break;
    }

    thread_h->disconnect_process();
    // ...
    simc_p->get_process_cb_registry()->terminated(sc_process_handle(thread_h)); // ← NEW
    if ( active_p == (sc_process_b*)thread_h ) {
        simc_p->cor_pkg()->abort( simc_p->next_cor() );
    }
}
```

- `activated` fires **once at coroutine entry** — the thread's very first execution (subsequent activations come from `suspend_me()`).
- `terminated` fires **after `disconnect_process()`** but **before `abort()`** — covers all thread exit paths: normal return, `sc_halt`, kill, and unhandled exceptions.

---

## Process Lifecycle Diagram

```
  sc_spawn() / SC_METHOD / SC_THREAD declaration
                    |
                    v
           [process_created]          ← sc_process_b constructor (all types)
                    |
       ┌────────────┴────────────┐
       │                         │
  SC_METHOD                 SC_THREAD
       │                         │
       v                         v
 [process_activated]      [process_activated]   ← first execution
       │                         │
  semantics()              semantics() runs...
       │                         │
       v                         v
 [process_halted]         wait() → suspend_me()
       │                         │
  (re-triggered)          [process_halted]       ← before yield()
       │                         │
 [process_activated]       yield() ...
       │                         │
      ...                 [process_activated]    ← after yield() returns
                                 │
                                ...
       │                         │
  kill_process()          function returns / kill
       │                         │
       v                         v
 [process_terminated]    [process_terminated]   ← after disconnect_process()
```

### Event Semantics Reference

| Event | When Fired | Process Types | Notes |
|-------|-----------|---------------|-------|
| `process_created` | End of `sc_process_b` constructor | Method, Thread, CThread | Before process is runnable; covers static and `sc_spawn()` |
| `process_activated` | Before `semantics()` (method); at coroutine entry (thread first run); after `yield()` returns (thread resume) | Method, Thread | Marks "process is now consuming CPU" |
| `process_halted` | After `semantics()` normal return (method); before `yield()` (thread) | Method, Thread | Marks "process voluntarily gave up CPU"; NOT fired on kill/exception paths |
| `process_terminated` | After `disconnect_process()` in `kill_process()` (method); after `disconnect_process()` in `sc_thread_cor_fn()` (thread) | Method, Thread | Final event; process handle still valid but process is a zombie |

---

## Architecture

The implementation follows a clean **Observer pattern** with three layers:

```
┌──────────────────────────────────────────────────────────────┐
│  USER LAYER                                                  │
│  class MyProfiler : public sc_process_callback { ... }      │
│  sc_add_process_callback_all( &myProfiler );                 │
└──────────────────────────┬───────────────────────────────────┘
                           │  sc_add/remove_process_callback_all()
┌──────────────────────────▼───────────────────────────────────┐
│  GLOBAL API LAYER  (sc_process_callback_registry.cpp)        │
│  Routes through sc_get_curr_simcontext()                     │
│        ->get_process_cb_registry()                           │
└──────────────────────────┬───────────────────────────────────┘
                           │  register/unregister_callback()
┌──────────────────────────▼───────────────────────────────────┐
│  REGISTRY LAYER  (sc_process_callback_registry)              │
│  Owned by sc_simcontext (m_process_cb_registry)              │
│  std::vector<sc_process_callback*> m_cb_vec                  │
│  SC_LIKELY_(empty()) fast-path on every dispatch             │
│  Exception-safe do_dispatch() wraps all user callbacks       │
└──────────────────────────┬───────────────────────────────────┘
                           │  called from kernel injection points
┌──────────────────────────▼───────────────────────────────────┐
│  KERNEL INJECTION LAYER                                      │
│  sc_process_b ctor      → created()                          │
│  run_process()          → activated() / halted()   [method]  │
│  suspend_me()           → halted() / activated()   [thread]  │
│  sc_thread_cor_fn()     → activated() / terminated()[thread] │
│  kill_process()         → terminated()             [both]    │
└──────────────────────────────────────────────────────────────┘
```

---

## Usage Example

```cpp
#include "sysc/kernel/sc_process_callback_if.h"
#include <iostream>
#include <map>
#include <string>

// Example: simple execution-time profiler
class ProcessProfiler : public sc_core::sc_process_callback {
public:
    void process_created( sc_core::sc_process_handle p ) override {
        std::cout << "[CREATED]     " << p.name() << std::endl;
    }

    void process_activated( sc_core::sc_process_handle p ) override {
        m_start[p.name()] = sc_core::sc_time_stamp();
    }

    void process_halted( sc_core::sc_process_handle p ) override {
        auto elapsed = sc_core::sc_time_stamp() - m_start[p.name()];
        m_total[p.name()] += elapsed;
    }

    void process_terminated( sc_core::sc_process_handle p ) override {
        std::cout << "[TERMINATED]  " << p.name()
                  << "  total active time = " << m_total[p.name()]
                  << std::endl;
    }

private:
    std::map<std::string, sc_core::sc_time> m_start;
    std::map<std::string, sc_core::sc_time> m_total;
};

int sc_main( int, char** ) {
    ProcessProfiler profiler;
    sc_core::sc_add_process_callback_all( &profiler );

    // ... instantiate design, bind ports ...

    sc_core::sc_start( 100, sc_core::SC_NS );

    sc_core::sc_remove_process_callback_all( &profiler );
    return 0;
}
```

---

## Design Decisions and Limitations

### Performance
- **Zero overhead when unused:** The `SC_LIKELY_(m_cb_vec.empty())` fast-path means no measurable overhead when no callbacks are registered — satisfying the paper's "no degradation in the common case" requirement.
- **Inline dispatch:** All four dispatch methods are `inline` in the header, enabling the compiler to inline the empty-check directly at each call site.
- **No locking in dispatch:** The SystemC kernel is single-threaded by design; no mutex is needed on the hot path.

### Exception Safety
- User callback exceptions are **caught and re-reported** in `do_dispatch()`, never propagated through kernel scheduler frames.
- `sc_report` exceptions are re-thrown to preserve SystemC error semantics.
- All other exceptions are converted to `SC_REPORT_ERROR` and swallowed.

### Thread Safety
- **Registration is not thread-safe.** `sc_add_process_callback_all()` must be called from the simulation thread, before `sc_start()`, or with external synchronization.
- **No re-entrancy protection:** Calling `sc_add_process_callback_all()` or `sc_remove_process_callback_all()` from within a callback during dispatch would cause iterator invalidation. Do not modify the callback list from within a callback.

### Known Limitations (Tier-1)
- Only **design-wide (global)** registration is supported. Per-process-handle and per-module granularities are not yet implemented.
- `process_control_construct_invoked()` (for `suspend()`, `disable()`, `kill()`, etc.) is not implemented.
- `reset_signal_changed()` is not implemented.
- `halted` is **not** fired on kill or exception paths for methods — only on normal `semantics()` return.
- CThread processes inherit the thread injection points but are not separately distinguished.

---

## Injection Point Quick Reference

| Kernel Location | File | Callback | Condition |
|----------------|------|----------|-----------|
| `sc_process_b::sc_process_b()` | `sc_process.cpp` | `created()` | End of base constructor |
| `sc_method_process::run_process()` | `sc_method_process.h` | `activated()` | Before `semantics()` |
| `sc_method_process::run_process()` | `sc_method_process.h` | `halted()` | After `semantics()` normal return |
| `sc_method_process::kill_process()` | `sc_method_process.cpp` | `terminated()` | After `disconnect_process()` |
| `sc_thread_process::suspend_me()` | `sc_thread_process.h` | `halted()` | Before `cor_pkg()->yield()` |
| `sc_thread_process::suspend_me()` | `sc_thread_process.h` | `activated()` | After `cor_pkg()->yield()` returns |
| `sc_thread_cor_fn()` | `sc_thread_process.cpp` | `activated()` | Coroutine entry (first start) |
| `sc_thread_cor_fn()` | `sc_thread_process.cpp` | `terminated()` | After `disconnect_process()` |

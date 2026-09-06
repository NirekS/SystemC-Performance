/*****************************************************************************

  sc_process_profiler.h -- Process performance profiling, built entirely on
  the sc_process_callback interface (see sc_process_callback_if.h /
  sc_process_callback_registry.h, wired into the kernel earlier in this
  session and verified against a real simulation run).

  This file needs NO further kernel source changes: sc_process_callback,
  sc_process_handle, sc_add_process_callback_all()/sc_remove_process_callback_all()
  are all public API. Drop this header into your own project and #include it.

  Design notes:
    - Per-process spans are timed with CLOCK_THREAD_CPUTIME_ID -- CPU time
      of the calling (SystemC scheduler) thread only. This is what gets
      correctly attributed per-process; it's immune to contamination from
      any other OS threads the application may have running concurrently
      (camera/audio/codec/logging worker threads, etc.).
    - Separately, print_summary() also samples CLOCK_PROCESS_CPUTIME_ID
      (all threads in the process, combined) at start() and at report time.
      The DIFFERENCE between the process-wide total and the main thread's
      own total is exactly the CPU time consumed by every OTHER thread in
      the process -- i.e. "application/helper-thread overhead" -- derived
      automatically from the two clocks, with no manual instrumentation of
      model or application code required.
    - Stats are keyed by process name in an unordered_map owned by the
      profiler object itself, not stored as fields on sc_process_b, so
      nothing in the kernel needs modification.
    - process_activated()/process_halted()/process_terminated() are the
      hooks validated earlier: for SC_METHOD one activated/halted pair per
      dispatch; for SC_THREAD one activated/halted pair per wait()-to-resume
      span, plus a final activated (entry or restart) / terminated pair.

  Caveat on the automatic split (read before trusting the numbers):
    This can only separate overhead that runs on a genuinely different OS
    thread. Logging/tracing/file I/O called *synchronously* on the main
    SystemC thread, inside a process's own body, is indistinguishable from
    "model work" (it'll show up as that process's CPU time) if it doesn't
    block, or as generic idle/blocking time (see print_summary()) if it
    does block on a syscall -- CLOCK_PROCESS_CPUTIME_ID vs
    CLOCK_THREAD_CPUTIME_ID can't tell those apart from model work if
    they're on the same thread. It only cleanly isolates work that's
    genuinely offloaded to another thread.

 *****************************************************************************/

#ifndef SC_PROCESS_PROFILER_H_INCLUDED_
#define SC_PROCESS_PROFILER_H_INCLUDED_

#include <systemc.h>
#include <unordered_map>
#include <map>
#include <vector>
#include <algorithm>
#include <iostream>
#include <iomanip>
#include <string>
#include <cstdint>
#include <chrono>
#include <deque>

#if defined(__unix__) || defined(__APPLE__)
  #include <time.h>
  #define SC_PROFILER_HAVE_CLOCK_GETTIME 1
#endif

#if defined(__linux__)
  #include <dirent.h>
  #include <unistd.h>
  #include <fstream>
  #include <sstream>
  #include <map>
  #define SC_PROFILER_HAVE_PROC_TASK 1
#endif

namespace sc_core {

// ----------------------------------------------------------------------------
//  Clock helpers
// ----------------------------------------------------------------------------
inline double sc_profiler_clock_ns( clockid_t clk )
{
#if defined(SC_PROFILER_HAVE_CLOCK_GETTIME)
    struct timespec ts;
    clock_gettime( clk, &ts );
    return static_cast<double>(ts.tv_sec) * 1e9 + static_cast<double>(ts.tv_nsec);
#else
    (void)clk;
    using namespace std::chrono;
    return static_cast<double>(
        duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count() );
#endif
}

// Per-process span timing: this thread only, immune to other-thread
// contamination.
inline double sc_profiler_thread_cpu_ns()
{
#if defined(SC_PROFILER_HAVE_CLOCK_GETTIME)
    return sc_profiler_clock_ns( CLOCK_THREAD_CPUTIME_ID );
#else
    return sc_profiler_clock_ns( 0 );
#endif
}

// Whole-process CPU time: every thread combined. Used only in aggregate
// (start vs. report snapshot), never per-process, since it can't be
// attributed to a single SC process.
inline double sc_profiler_process_cpu_ns()
{
#if defined(SC_PROFILER_HAVE_CLOCK_GETTIME)
    return sc_profiler_clock_ns( CLOCK_PROCESS_CPUTIME_ID );
#else
    return sc_profiler_clock_ns( 0 );
#endif
}

inline double sc_profiler_wall_time_ns()
{
    using namespace std::chrono;
    return static_cast<double>(
        duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count() );
}

#if defined(SC_PROFILER_HAVE_PROC_TASK)
// Per-OS-thread CPU time (utime+stime, in seconds), read from /proc/self/task.
// Requires no threads to be named -- if a thread never called
// pthread_setname_np()/prctl(PR_SET_NAME), its "comm" will just show the
// process name, same as every other unnamed thread; you'll still see it
// as a distinct row (by TID) with its own CPU time, just without a
// descriptive name attached.
struct sc_profiler_thread_snapshot
{
    std::string comm;
    double      cpu_seconds = 0.0;
};

inline std::map<int, sc_profiler_thread_snapshot> sc_profiler_snapshot_threads()
{
    std::map<int, sc_profiler_thread_snapshot> result;
    static const long clk_tck = sysconf(_SC_CLK_TCK);

    DIR* dir = opendir( "/proc/self/task" );
    if ( !dir ) return result;

    struct dirent* entry;
    while ( (entry = readdir(dir)) != nullptr )
    {
        if ( entry->d_name[0] == '.' ) continue;
        int tid = atoi( entry->d_name );
        if ( tid <= 0 ) continue;

        sc_profiler_thread_snapshot snap;

        // Thread name
        {
            std::ifstream comm_f( "/proc/self/task/" + std::string(entry->d_name) + "/comm" );
            if ( comm_f ) std::getline( comm_f, snap.comm );
        }

        // utime (field 14) + stime (field 15) from /proc/self/task/<tid>/stat.
        // Field 2 (comm) may itself contain spaces/parens, so skip past the
        // closing ')' before counting fields positionally.
        {
            std::ifstream stat_f( "/proc/self/task/" + std::string(entry->d_name) + "/stat" );
            if ( stat_f )
            {
                std::string line;
                std::getline( stat_f, line );
                std::size_t close_paren = line.find_last_of( ')' );
                if ( close_paren != std::string::npos )
                {
                    std::istringstream iss( line.substr( close_paren + 2 ) );
                    std::string field;
                    long utime = 0, stime = 0;
                    // fields after 'comm)': state(3) ppid(4) ... utime is
                    // field 14 overall -> field (14-3)=11th here (0-indexed 10)
                    for ( int i = 3; i <= 15 && (iss >> field); i++ )
                    {
                        if ( i == 14 ) utime = std::atol( field.c_str() );
                        if ( i == 15 ) stime = std::atol( field.c_str() );
                    }
                    snap.cpu_seconds = clk_tck > 0
                        ? static_cast<double>(utime + stime) / static_cast<double>(clk_tck)
                        : 0.0;
                }
            }
        }

        result[tid] = snap;
    }
    closedir( dir );
    return result;
}
#endif // SC_PROFILER_HAVE_PROC_TASK

// ----------------------------------------------------------------------------
//  CLASS : sc_process_profiler
//
//  Registers itself as a design-wide sc_process_callback and accumulates
//  per-process invocation counts / wall-clock CPU runtime.
// ----------------------------------------------------------------------------
class sc_process_profiler : public sc_process_callback
{
public:
    struct stats
    {
        std::string     name;
        sc_curr_proc_kind kind          = SC_NO_PROC_;
        std::uint64_t   invocation_count = 0;
        double          total_runtime_ns = 0.0;   // this-thread CPU time, summed
        double          last_runtime_ns  = 0.0;
        // Split of total_runtime_ns by what triggered the activation:
        double          cpu_new_time_ns       = 0.0; // activated at a genuinely new simulated time (delta 0)
        double          cpu_delta_reeval_ns   = 0.0; // activated via re-evaluation at the SAME simulated time (delta > 0)
        std::uint64_t   invocations_new_time     = 0;
        std::uint64_t   invocations_delta_reeval = 0;
        sc_time         total_sim_latency = SC_ZERO_TIME; // sim time spent idle before each reactivation, summed
        sc_time         last_sim_latency  = SC_ZERO_TIME;
        double          total_wall_latency_ns = 0.0; // REAL time spent idle before each reactivation, summed
        double          last_wall_latency_ns  = 0.0;
        bool            terminated       = false;

    private:
        friend class sc_process_profiler;
        double          m_span_start_ns   = 0.0;         // scratch: this-thread CPU time at span start
        bool            m_span_is_reeval  = false;        // scratch: was this span's activation a delta re-eval?
        sc_time         m_went_idle_at    = SC_ZERO_TIME; // scratch: sim time this process last went idle (or was created)
        double          m_went_idle_at_wall_ns = 0.0;      // scratch: REAL time this process last went idle (or was created)
        bool            m_have_idle_mark  = false;        // false only before the very first created()/halted()
        bool            m_span_open       = false;        // true iff activated() fired without a matching halted()/terminated() yet
        bool            m_is_tracked      = false;        // true iff this is the process currently under detailed per-invocation tracking
        sc_dt::uint64   m_span_delta_count = 0;            // scratch: raw delta count at this span's activation (for the global log)
    };

    sc_process_profiler()  {}
    ~sc_process_profiler() { stop(); }

    // Begin/end collecting. Safe to call start() once at sc_main() entry.
    void start()
    {
        if ( !m_registered )
        {
            sc_add_process_callback_all( this );
            m_registered = true;

            m_wall_start_ns         = sc_profiler_wall_time_ns();
            m_thread_cpu_start_ns   = sc_profiler_thread_cpu_ns();
            m_process_cpu_start_ns  = sc_profiler_process_cpu_ns();
#if defined(SC_PROFILER_HAVE_PROC_TASK)
            m_thread_baseline       = sc_profiler_snapshot_threads();
#endif
        }
    }
    void stop()
    {
        if ( m_registered )
        {
            sc_remove_process_callback_all( this );
            m_registered = false;
        }
    }

    // -------- sc_process_callback overrides --------

    void process_created( sc_process_handle p ) override
    {
        stats& s = m_stats[ p.get_process_object() ];
        s.name = p.name();   // one-time string construction, fine: fires once per process ever
        s.kind = p.proc_kind();
        s.m_went_idle_at        = sc_time_stamp();
        s.m_went_idle_at_wall_ns = sc_profiler_wall_time_ns();
        s.m_have_idle_mark      = true;

        if ( !m_tracked_name.empty() && s.name == m_tracked_name )
            s.m_is_tracked = true;
    }

    void process_activated( sc_process_handle p ) override
    {
        stats& s = m_stats[ p.get_process_object() ];   // single lookup, pointer-keyed

        if ( s.m_have_idle_mark )
        {
            sc_time latency = sc_time_stamp() - s.m_went_idle_at;
            s.last_sim_latency   = latency;
            s.total_sim_latency += latency;

            double wall_latency = sc_profiler_wall_time_ns() - s.m_went_idle_at_wall_ns;
            if ( wall_latency < 0.0 ) wall_latency = 0.0;
            s.last_wall_latency_ns   = wall_latency;
            s.total_wall_latency_ns += wall_latency;
        }

        sc_dt::uint64 delta_here = sc_delta_count_at_current_time();
        s.m_span_is_reeval   = ( delta_here > 0 );
        s.m_span_delta_count = delta_here;
        if ( delta_here > m_max_delta_at_single_time )
            m_max_delta_at_single_time = delta_here;

        // Per-simulated-time delta cycle count: cheap on the hot path --
        // only touches the map when simulated time actually transitions
        // to something new, not on every single activation. While still
        // at the same sim time, we just track the running max delta count
        // seen so far in two scalars; the map only gets written once per
        // DISTINCT simulated time in the whole run, not once per
        // invocation (which would be a real per-call map-lookup cost
        // across millions of activations).
        {
            sc_time now_t = sc_time_stamp();
            if ( m_have_pending_time && now_t != m_pending_time )
            {
                // time just moved on -- commit the PREVIOUS time's final count
                m_delta_cycles_per_time[m_pending_time] = m_pending_max_delta + 1;
                m_have_pending_time = false;
            }
            m_pending_max_delta = m_have_pending_time
                ? std::max( m_pending_max_delta, delta_here ) : delta_here;
            m_pending_time      = now_t;
            m_have_pending_time = true;
        }

        s.m_span_start_ns = sc_profiler_thread_cpu_ns();
        s.m_span_open     = true;
    }

    void process_halted( sc_process_handle p ) override
    {
        stats& s = close_span( p );   // single lookup, reused below (was two lookups)
        s.m_went_idle_at        = sc_time_stamp();
        s.m_went_idle_at_wall_ns = sc_profiler_wall_time_ns();
        s.m_have_idle_mark      = true;
    }

    void process_terminated( sc_process_handle p ) override
    {
        stats& s = close_span( p );   // single lookup, reused below (was two lookups)
        s.terminated = true;
    }

    // -------- reporting --------

    // NOTE: keyed by process pointer identity now, not by name (see the
    // performance note on close_span()/m_stats below) -- use kv.second.name
    // for the process name, not kv.first, if iterating this directly.
    const std::unordered_map<const sc_object*, stats>& all_stats() const { return m_stats; }

    // Shortens a process name to fit `width` display columns, for table
    // output. Truncates from the MIDDLE, not one end -- many real designs
    // have deeply hierarchical names that share a long common suffix
    // (e.g. many distinct processes all ending in
    // ".activate_ini_release_gp_thread"), so cutting off the tail makes
    // otherwise-distinct rows look identical; cutting the middle keeps
    // both the module-hierarchy prefix and the distinguishing leaf name
    // visible.
    static std::string fit_name( const std::string& name, std::size_t width )
    {
        if ( name.size() <= width ) return name;
        if ( width <= 5 ) return name.substr( 0, width ); // too narrow to be clever
        std::size_t keep      = width - 2; // reserve room for the ".." marker
        std::size_t head_len  = keep / 2;
        std::size_t tail_len  = keep - head_len;
        return name.substr( 0, head_len ) + ".." + name.substr( name.size() - tail_len );
    }

    // ------------------------------------------------------------------
    //  Detailed per-invocation tracking for ONE targeted process
    //
    //  Aggregate stats (total/avg/last) can't distinguish "one huge
    //  outlier gap plus many small steady-state gaps" from "gaps that
    //  genuinely shrink/grow over time" -- both produce the same
    //  Tot/Avg/Last numbers. track_process() records every single
    //  invocation of one named process (sim time, wall-clock gap before
    //  it, CPU cost, and whether it was a delta re-eval), so you can see
    //  the actual shape of its behavior instead of three summary numbers.
    //
    //  Only ONE process can be tracked in detail at a time, and only by
    //  exact name match -- this is deliberately narrow (a drill-down
    //  tool for a process you already suspect, from print_wall_latency()/
    //  print_top(), not a "trace everything" facility; tracking every
    //  invocation of every process would be prohibitively expensive on a
    //  design with millions of invocations, per print_summary() runs
    //  seen on real designs this session).
    //
    //  Only invocations AFTER track_process() is called are recorded --
    //  there's no retroactive data for invocations that already happened.
    // ------------------------------------------------------------------
    struct track_entry
    {
        std::uint64_t invocation_index;  // matches this process's own invocation_count at this point
        sc_time       sim_time;          // sc_time_stamp() at this activation
        sc_dt::uint64 delta_count;       // sc_delta_count_at_current_time() at this activation -- cross-references print_global_log_at_time()'s Delta# column
        double        wall_gap_ns;       // real wall-clock time since this process's PREVIOUS activation ended
        double        cpu_ns;            // this invocation's own CPU cost
        bool          is_delta_reeval;   // true if this activation was a same-simtime delta re-eval, not new time (equivalent to delta_count > 0)
    };

    // Begin detailed tracking of the named process. Only future
    // invocations are recorded. If the process doesn't exist yet, it'll
    // start being tracked automatically once created() fires for it (name
    // match is checked there). Calling this again with a different name
    // switches tracking to the new target and discards prior entries.
    void track_process( const std::string& name )
    {
        m_tracked_name = name;
        m_tracked_entries.clear();
        // clear the flag on whichever process was previously tracked (if any)
        for ( auto& kv : m_stats ) kv.second.m_is_tracked = false;
        // if the target already exists, resolve and flag it immediately
        for ( auto& kv : m_stats )
        {
            if ( kv.second.name == name ) { kv.second.m_is_tracked = true; break; }
        }
    }

    // Convenience: start tracking whichever process CURRENTLY has the
    // highest total wall-clock latency (per print_wall_latency()), based
    // on data accumulated so far. Best called after some simulation has
    // already run (e.g. after an initial sc_start()), not immediately
    // after start() with no data yet. Returns the name it chose to track,
    // or an empty string if there's no data yet to choose from.
    std::string track_top_wall_clock_process()
    {
        const stats* top = nullptr;
        for ( auto& kv : m_stats )
        {
            if ( !top || kv.second.total_wall_latency_ns > top->total_wall_latency_ns )
                top = &kv.second;
        }
        if ( !top ) return std::string();
        track_process( top->name );
        return top->name;
    }

    void untrack_process()
    {
        for ( auto& kv : m_stats ) kv.second.m_is_tracked = false;
        m_tracked_name.clear();
        m_tracked_entries.clear();
    }

    // ------------------------------------------------------------------
    //  Capped global delta-cycle log
    //
    //  Unlike track_process() (one process's own timeline), this records
    //  EVERY process's every invocation, design-wide -- so you can answer
    //  "what else ran during this delta cycle" for any simulated instant
    //  you're investigating (e.g. an outlier row from
    //  print_tracked_process()). Capped to a fixed size via a ring
    //  buffer (oldest entries evicted first) so it stays cheap even
    //  across millions of invocations -- see set_global_log_capacity().
    //  Always recording (no separate "start" call needed) once capacity
    //  is nonzero, which it is by default.
    // ------------------------------------------------------------------
    struct global_log_entry
    {
        std::uint64_t global_seq;      // monotonically increasing across ALL processes, records call order
        sc_time       sim_time;
        sc_dt::uint64 delta_count;     // sc_delta_count_at_current_time() at this activation
        const std::string* name_ptr;   // points into the owning stats' name -- valid for the profiler's lifetime (m_stats entries are never erased)
        bool          is_reeval;
        double        cpu_ns;
    };

    // Default capacity is 50,000 entries (~2-3 MB) -- large enough to
    // cover a meaningful investigation window, small enough to be safe
    // by default on a design with millions of total invocations. Call
    // before start() to change it up front, or any time to change it
    // going forward (a shrink takes effect gradually as old entries are
    // evicted, not immediately).
    void set_global_log_capacity( std::size_t cap ) { m_global_log_cap = cap; }
    std::size_t global_log_capacity() const { return m_global_log_cap; }
    std::size_t global_log_size() const { return m_global_log.size(); }

    // Restrict logging to one or more specific simulated-time windows
    // [from, to] (inclusive each). Once ANY window is set, entries
    // outside ALL windows are never recorded -- so if you already know
    // roughly when the moments you care about are (e.g. several outlier
    // rows from print_top_delta_storms()), this avoids the ring-buffer-
    // eviction problem entirely, even when those moments are scattered
    // across a long run and don't fit in one contiguous range: no matter
    // how long the simulation runs afterward, entries inside any of your
    // windows are never evicted to make room for later, unrelated
    // activity outside all of them. The capacity cap
    // (set_global_log_capacity) still applies as a safety net across all
    // windows combined, in case far more happens than expected.
    // Call this BEFORE the windows occur -- like the rest of this log,
    // there's no retroactive capture for time that's already passed.
    //
    // add_global_log_time_window() accumulates (call it once per moment
    // of interest); set_global_log_time_window() is a convenience that
    // clears any existing windows first, for the common single-window case.
    void add_global_log_time_window( const sc_time& from, const sc_time& to )
    {
        m_log_windows.emplace_back( from, to );
    }
    void set_global_log_time_window( const sc_time& from, const sc_time& to )
    {
        m_log_windows.clear();
        add_global_log_time_window( from, to );
    }
    void clear_global_log_time_window() { m_log_windows.clear(); }
    std::size_t global_log_window_count() const { return m_log_windows.size(); }

    // Raw dump, most recent activity. Same first-half/last-half capping
    // as print_tracked_process() for large logs.
    void print_global_log( std::size_t max_rows = 100, std::ostream& os = std::cout ) const
    {
        os << "\n=== Global Delta-Cycle Log (" << m_global_log.size()
           << " of capacity " << m_global_log_cap << ") ===\n\n";

        if ( m_global_log.empty() )
        {
            os << "  (empty -- nothing recorded yet)\n\n";
            return;
        }

        static const std::size_t SEQ_W = 10, NAME_W = 42, TIME_W = 16, DELTA_W = 8, CPU_W = 13, TAG_W = 8;
        os << std::setw(SEQ_W)  << std::right << "Seq#"        << "  "
           << std::setw(NAME_W) << std::left  << "Process Name" << "  "
           << std::setw(TIME_W) << "Sim Time"                   << "  "
           << std::setw(DELTA_W)<< std::right << "Delta#"       << "  "
           << std::setw(CPU_W)  << "CPU(us)"                    << "  "
           << std::setw(TAG_W)  << "Kind"
           << "\n";
        os << std::string(SEQ_W + NAME_W + TIME_W + DELTA_W + CPU_W + TAG_W + 12, '-') << "\n";

        auto print_row = [&]( const global_log_entry& e )
        {
            os << std::setw(SEQ_W)  << std::right << e.global_seq                    << "  "
               << std::setw(NAME_W) << std::left  << fit_name(*e.name_ptr, NAME_W)    << "  "
               << std::setw(TIME_W) << e.sim_time.to_string()                          << "  "
               << std::setw(DELTA_W)<< std::right << e.delta_count                    << "  "
               << std::setw(CPU_W)  << std::fixed << std::setprecision(3)
                                     << e.cpu_ns / 1000.0                              << "  "
               << std::setw(TAG_W)  << ( e.is_reeval ? "reeval" : "newT" )
               << "\n";
        };

        if ( m_global_log.size() <= max_rows )
        {
            for ( auto& e : m_global_log ) print_row(e);
        }
        else
        {
            std::size_t half = max_rows / 2;
            for ( std::size_t i = 0; i < half; i++ ) print_row( m_global_log[i] );
            os << "  ... (" << (m_global_log.size() - max_rows) << " rows omitted) ...\n";
            for ( std::size_t i = m_global_log.size() - (max_rows - half);
                  i < m_global_log.size(); i++ ) print_row( m_global_log[i] );
        }
        os << "\n";
    }

    // The actually useful query: show every recorded activation at EXACTLY
    // simulated time `t` -- i.e. the whole delta-cycle group for that
    // instant, across all processes, in the order they actually ran.
    // Pass a sim_time read off an interesting row from
    // print_tracked_process() (or anywhere else) to see what else was
    // running alongside it.
    void print_global_log_at_time( const sc_time& t, std::ostream& os = std::cout ) const
    {
        std::vector<const global_log_entry*> hits;
        for ( auto& e : m_global_log )
            if ( e.sim_time == t ) hits.push_back( &e );

        os << "\n=== Global Delta-Cycle Log at sim time " << t.to_string()
           << " (" << hits.size() << " activations found) ===\n\n";

        if ( hits.empty() )
        {
            os << "  (nothing recorded at this exact time -- it may have aged out of the\n"
               << "   capped log, or no activation happened at exactly this instant)\n\n";
            return;
        }

        static const std::size_t SEQ_W = 10, NAME_W = 42, DELTA_W = 8, CPU_W = 13, TAG_W = 8;
        os << std::setw(SEQ_W)  << std::right << "Seq#"    << "  "
           << std::setw(NAME_W) << std::left  << "Process Name" << "  "
           << std::setw(DELTA_W)<< std::right << "Delta#"  << "  "
           << std::setw(CPU_W)  << "CPU(us)"                << "  "
           << std::setw(TAG_W)  << "Kind"
           << "\n";
        os << std::string(SEQ_W + NAME_W + DELTA_W + CPU_W + TAG_W + 10, '-') << "\n";

        for ( auto* e : hits )
        {
            os << std::setw(SEQ_W)  << std::right << e->global_seq                    << "  "
               << std::setw(NAME_W) << std::left  << fit_name(*e->name_ptr, NAME_W)    << "  "
               << std::setw(DELTA_W)<< std::right << e->delta_count                    << "  "
               << std::setw(CPU_W)  << std::fixed << std::setprecision(3)
                                     << e->cpu_ns / 1000.0                              << "  "
               << std::setw(TAG_W)  << ( e->is_reeval ? "reeval" : "newT" )
               << "\n";
        }
        os << "\n"
           << "  Order above is call order (Seq#), not necessarily Delta# order --\n"
           << "  multiple processes can share the same delta count if they were both\n"
           << "  dispatched within the same evaluate phase.\n\n";
    }

    // Groups the global log by (Sim Time, Delta#) and shows which
    // process(es) actually ran in each group -- i.e. "what ran in this
    // delta cycle" for every delta cycle covered by the log, not just one
    // you already picked a time for (see print_global_log_at_time() for
    // that narrower, single-instant query).
    //
    // Depends entirely on the global log actually covering the region you
    // care about -- same capacity/window caveats as everything else built
    // on it (set_global_log_capacity()/set_global_log_time_window()). If
    // the log is empty or doesn't cover your window of interest, this
    // will just show nothing for it.
    //
    // max_rows counts DISTINCT (Sim Time, Delta#) groups, not raw log
    // entries -- a group with 5 processes in it still counts as one row
    // toward the limit.
    void print_processes_per_delta_cycle( std::size_t max_rows = 100, std::ostream& os = std::cout ) const
    {
        os << "\n=== Processes Per Delta Cycle ===\n";
        if ( m_global_log.empty() )
        {
            os << "  (global log is empty -- nothing to show; see set_global_log_capacity()/\n"
               << "   set_global_log_time_window())\n\n";
            return;
        }

        static const std::size_t TIME_W = 16, DELTA_W = 8, COUNT_W = 7, NAMES_W = 60;
        os << std::setw(TIME_W)  << std::left  << "Sim Time"    << "  "
           << std::setw(DELTA_W) << std::right << "Delta#"      << "  "
           << std::setw(COUNT_W) << "Count"                      << "  "
           << std::setw(NAMES_W) << std::left  << "Processes (call order)"
           << "\n";
        os << std::string(TIME_W + DELTA_W + COUNT_W + NAMES_W + 8, '-') << "\n";

        // The log is naturally in call order, and everything dispatched
        // within one evaluate phase (i.e. sharing a (sim_time, delta))
        // is contiguous in that order -- so a single linear pass with a
        // "did the key change" check is enough to group it correctly,
        // no sorting or hashing needed.
        sc_time       cur_time  = m_global_log.front().sim_time;
        sc_dt::uint64 cur_delta = m_global_log.front().delta_count;
        std::vector<const std::string*> cur_names;
        std::size_t rows_shown = 0;
        bool truncated = false;

        auto flush_group = [&]()
        {
            if ( cur_names.empty() ) return;
            if ( rows_shown >= max_rows ) { truncated = true; return; }
            rows_shown++;

            std::string joined;
            std::size_t show_n = std::min<std::size_t>( cur_names.size(), 4 );
            for ( std::size_t i = 0; i < show_n; i++ )
            {
                if ( i ) joined += ", ";
                joined += *cur_names[i];
            }
            if ( cur_names.size() > show_n )
                joined += " +" + std::to_string( cur_names.size() - show_n ) + " more";

            // Simple end-truncation here, not fit_name()'s middle-ellipsis --
            // this is a comma-separated LIST, not one hierarchical name, so
            // there's no meaningful prefix/suffix structure to preserve;
            // cutting the end (even mid-name) reads better than cutting
            // into the middle of an arbitrary list entry.
            std::string display = joined;
            if ( display.size() > NAMES_W )
                display = display.substr( 0, NAMES_W > 3 ? NAMES_W - 3 : NAMES_W ) + "...";

            os << std::setw(TIME_W)  << std::left  << cur_time.to_string()      << "  "
               << std::setw(DELTA_W) << std::right << cur_delta                  << "  "
               << std::setw(COUNT_W) << cur_names.size()                         << "  "
               << std::setw(NAMES_W) << std::left  << display
               << "\n";
        };

        for ( auto& e : m_global_log )
        {
            if ( e.sim_time != cur_time || e.delta_count != cur_delta )
            {
                flush_group();
                cur_time  = e.sim_time;
                cur_delta = e.delta_count;
                cur_names.clear();
            }
            cur_names.push_back( e.name_ptr );
        }
        flush_group();   // last group never hits the "key changed" branch

        if ( truncated )
            os << "  ... (more delta-cycle groups beyond max_rows not shown) ...\n";
        os << "\n";
    }

    // Ranks the top N simulated-time instants by delta-cycle count (the
    // worst "storms" -- where simulated time froze while the kernel kept
    // re-evaluating the design), then shows the full per-delta process
    // breakdown for each one: exactly which processes ran, in which
    // delta cycle, while simulated time was NOT advancing. This is
    // print_delta_cycles_per_time(sort_by_count=true) and
    // print_processes_per_delta_cycle() combined and focused on just the
    // worst offenders, rather than the whole run.
    //
    // Same global-log coverage caveat as everything built on it: a storm
    // instant can be correctly IDENTIFIED (that tracking is cheap and
    // always-on, see print_delta_cycles_per_time()) while its process
    // breakdown shows "(not in global log)" if that particular moment
    // isn't covered by the log's capacity/window. If you already know
    // roughly when your worst storms are (e.g. from a first pass with
    // this function), the reliable way to get full detail on all of them
    // is set_global_log_time_window() covering each one specifically, or
    // a capacity large enough to span the whole run.
    // Returns the sim times of the current top-N delta-cycle storms
    // (same ranking as print_top_delta_storms()), so they can be fed
    // directly into add_global_log_time_window() calls for a SECOND run
    // aimed at capturing full process-breakdown detail for all of them --
    // without manually retyping timestamps from a first run's printed
    // output. Typical two-pass workflow:
    //   pass 1: run once with default settings, call this after, note
    //            the times (or just keep the profiler object and use them
    //            directly, if doing this within the same process)
    //   pass 2: fresh profiler, call add_global_log_time_window() for
    //            each returned time (with small padding) BEFORE running,
    //            then print_top_delta_storms() again for full detail
    std::vector<sc_time> top_delta_storm_times( std::size_t top_n = 10 ) const
    {
        std::map<sc_time, sc_dt::uint64> full = m_delta_cycles_per_time;
        if ( m_have_pending_time )
            full[ m_pending_time ] = m_pending_max_delta + 1;

        std::vector<std::pair<sc_time, sc_dt::uint64>> rows( full.begin(), full.end() );
        std::sort( rows.begin(), rows.end(),
            []( auto& a, auto& b ) { return a.second > b.second; } );

        std::vector<sc_time> result;
        for ( std::size_t i = 0; i < rows.size() && i < top_n; i++ )
            result.push_back( rows[i].first );
        return result;
    }

    void print_top_delta_storms( std::size_t top_n = 10, std::ostream& os = std::cout ) const
    {
        std::map<sc_time, sc_dt::uint64> full = m_delta_cycles_per_time;
        if ( m_have_pending_time )
            full[ m_pending_time ] = m_pending_max_delta + 1;

        std::vector<std::pair<sc_time, sc_dt::uint64>> rows( full.begin(), full.end() );
        std::sort( rows.begin(), rows.end(),
            []( auto& a, auto& b ) { return a.second > b.second; } );

        os << "\n=== Top " << top_n
           << " Delta-Cycle Storms (processes running while sim time was frozen) ===\n\n";
        if ( rows.empty() )
        {
            os << "  (no delta-cycle data recorded)\n\n";
            return;
        }

        std::size_t shown = 0;
        for ( auto& r : rows )
        {
            if ( shown++ >= top_n ) break;
            os << "Storm #" << shown << ":  Sim Time = " << r.first.to_string()
               << ",  Total Delta Cycles = " << r.second << "\n";
            print_delta_breakdown_for_time( r.first, os );
            os << "\n";
        }
    }

    // Finds the TRUE global-maximum delta-cycle count (the same figure
    // print_delta_cycle_analysis() reports as "Max delta cycles observed
    // at a single simulated time"), then shows EVERY simulated time that
    // achieved it -- not a fixed top-N. This matters because that maximum
    // is often NOT unique: the same worst-case settling pattern can recur
    // identically many times across a run (e.g. once per frame), and a
    // fixed top_n could silently truncate some of the tied instances.
    // Same global-log coverage caveat as print_top_delta_storms().
    void print_max_delta_storms( std::ostream& os = std::cout ) const
    {
        std::map<sc_time, sc_dt::uint64> full = m_delta_cycles_per_time;
        if ( m_have_pending_time )
            full[ m_pending_time ] = m_pending_max_delta + 1;

        os << "\n=== Simulated Time(s) at Maximum Delta-Cycle Count ===\n\n";
        if ( full.empty() )
        {
            os << "  (no delta-cycle data recorded)\n\n";
            return;
        }

        sc_dt::uint64 max_count = 0;
        for ( auto& kv : full ) if ( kv.second > max_count ) max_count = kv.second;

        std::vector<sc_time> max_times;
        for ( auto& kv : full ) if ( kv.second == max_count ) max_times.push_back( kv.first );

        os << "  Maximum delta-cycle count observed: " << max_count
           << "  (tied at " << max_times.size() << " different simulated time"
           << ( max_times.size() == 1 ? "" : "s" ) << ")\n\n";

        std::size_t shown = 0;
        for ( auto& t : max_times )
        {
            shown++;
            os << "Instance #" << shown << ":  Sim Time = " << t.to_string()
               << ",  Total Delta Cycles = " << max_count << "\n";
            print_delta_breakdown_for_time( t, os );
            os << "\n";
        }
    }

    void print_stats( std::ostream& os = std::cout ) const
    {
        static const std::size_t NAME_W = 42;
        os << "\n=== SystemC Process Statistics (CPU time vs. simulated latency) ===\n";
        os << "Total processes: " << m_stats.size() << "\n\n";
        os << std::setw(NAME_W) << std::left  << "Process Name"          << "  "
           << std::setw(8)  << std::right << "Invoc."                    << "  "
           << std::setw(13) << "CPU Tot(us)"                             << "  "
           << std::setw(13) << "CPU Last(us)"                            << "  "
           << std::setw(14) << "SimLat Tot"                              << "  "
           << std::setw(14) << "SimLat Last"                             << "  "
           << "State\n";
        os << std::string(NAME_W + 8 + 13 + 13 + 14 + 14 + 10 + 12, '-') << "\n";

        for ( auto& kv : m_stats )
        {
            const stats& s = kv.second;
            os << std::setw(NAME_W) << std::left  << fit_name(s.name, NAME_W) << "  "
               << std::setw(8)  << std::right << s.invocation_count            << "  "
               << std::setw(13) << std::fixed << std::setprecision(3)
                                 << s.total_runtime_ns / 1000.0                << "  "
               << std::setw(13) << std::fixed << std::setprecision(3)
                                 << s.last_runtime_ns / 1000.0                 << "  "
               << std::setw(14) << s.total_sim_latency.to_string()            << "  "
               << std::setw(14) << s.last_sim_latency.to_string()             << "  "
               << ( s.terminated ? "TERMINATED" : "ACTIVE" )
               << "\n";
        }
        os << "\n"
           << "  CPU Tot/Last  = this-thread CPU time actually spent executing (SystemC main thread)\n"
           << "  SimLat Tot/Last = simulated time this process sat idle before being\n"
           << "                    reactivated (event wait / time wait), summed / most recent\n"
           << "  (process names longer than " << NAME_W << " chars are shown abbreviated, "
           << "e.g. 'foo..bar' -- use all_stats() for full names)\n\n";
    }

    void print_top( int top_n = 10, std::ostream& os = std::cout ) const
    {
        static const std::size_t NAME_W = 42;
        std::vector<const stats*> sorted;
        sorted.reserve( m_stats.size() );
        for ( auto& kv : m_stats ) sorted.push_back( &kv.second );

        std::sort( sorted.begin(), sorted.end(),
            []( const stats* a, const stats* b ) {
                return a->total_runtime_ns > b->total_runtime_ns;
            } );

        os << "\n=== Top " << top_n << " Processes by CPU Time ===\n\n";
        os << std::setw(NAME_W) << std::left  << "Process Name"  << "  "
           << std::setw(8)  << std::right << "Invoc."             << "  "
           << std::setw(13) << "CPU Tot(us)"                      << "  "
           << std::setw(11) << "CPU Avg(ns)"                      << "  "
           << std::setw(14) << "SimLat Tot"
           << "\n";
        os << std::string(NAME_W + 8 + 13 + 11 + 14 + 8, '-') << "\n";

        int count = 0;
        for ( const stats* s : sorted )
        {
            if ( count++ >= top_n ) break;
            double avg_ns = s->invocation_count
                ? s->total_runtime_ns / static_cast<double>(s->invocation_count)
                : 0.0;
            os << std::setw(NAME_W) << std::left  << fit_name(s->name, NAME_W) << "  "
               << std::setw(8)  << std::right << s->invocation_count            << "  "
               << std::setw(13) << std::fixed << std::setprecision(3)
                                 << s->total_runtime_ns / 1000.0                << "  "
               << std::setw(11) << std::fixed << std::setprecision(1)
                                 << avg_ns                                      << "  "
               << std::setw(14) << s->total_sim_latency.to_string()
               << "\n";
        }
        os << "\n";
    }

    // Four-way breakdown of wall-clock time, derived entirely from three
    // clocks (wall / thread-CPU / process-CPU) sampled at start() and at
    // report time -- no manual instrumentation of model or application
    // code required:
    //
    //   Model CPU            = sum of all processes' attributed CPU time
    //                           (this-thread, from process_activated/halted)
    //   Simulation/kernel    = this-thread CPU time NOT attributed to any
    //                           process span -- scheduler + coroutine-switch
    //                           cost on the main SystemC thread
    //   Application/helper   = process-wide CPU time minus this-thread CPU
    //   threads (auto)         time -- i.e. CPU actually burned by any OTHER
    //                           OS threads (camera/audio/logging/network
    //                           worker threads), derived automatically
    //   Idle / blocking      = wall-clock time minus process-wide CPU time --
    //                           genuine real-time blocking where NO thread
    //                           in the process was consuming any CPU at all
    //                           (sleep(), blocking I/O, waiting on hardware)
    //
    // See the file-header caveat: this only cleanly separates overhead that
    // runs on a different OS thread than the main SystemC thread.
    void print_summary( std::ostream& os = std::cout ) const
    {
        double sum_cpu_ns = 0.0;
        std::uint64_t sum_invocations = 0;
        for ( auto& kv : m_stats )
        {
            sum_cpu_ns       += kv.second.total_runtime_ns;
            sum_invocations  += kv.second.invocation_count;
        }

        double wall_ns        = sc_profiler_wall_time_ns()    - m_wall_start_ns;
        double thread_cpu_ns  = sc_profiler_thread_cpu_ns()   - m_thread_cpu_start_ns;
        double process_cpu_ns = sc_profiler_process_cpu_ns()  - m_process_cpu_start_ns;

        double kernel_ns = thread_cpu_ns - sum_cpu_ns;               // this-thread, unattributed
        if ( kernel_ns < 0.0 ) kernel_ns = 0.0;

        double other_thread_ns = process_cpu_ns - thread_cpu_ns;     // other OS threads' CPU
        if ( other_thread_ns < 0.0 ) other_thread_ns = 0.0;

        double idle_ns = wall_ns - process_cpu_ns;                   // nobody running any CPU
        if ( idle_ns < 0.0 ) idle_ns = 0.0;

        auto pct = [&]( double part ) {
            return wall_ns > 0.0 ? ( part / wall_ns * 100.0 ) : 0.0;
        };

        os << "\n=== Simulation Totals (all " << m_stats.size() << " tracked processes) ===\n\n";
        os << std::fixed << std::setprecision(4);
        os << "  Total invocations (all processes):        " << sum_invocations << "\n";
        os << "  Real wall-clock time since start():        " << wall_ns          / 1e9 << " s   (100.0%)\n";
        os << "  Model CPU (sum of all processes):          " << sum_cpu_ns       / 1e9 << " s   (" << std::setprecision(1) << pct(sum_cpu_ns)       << "%)\n" << std::setprecision(4);
        os << "  Simulation/kernel overhead (main thread):  " << kernel_ns        / 1e9 << " s   (" << std::setprecision(1) << pct(kernel_ns)        << "%)\n" << std::setprecision(4);
        os << "  Application/helper-thread CPU (auto):      " << other_thread_ns  / 1e9 << " s   (" << std::setprecision(1) << pct(other_thread_ns)  << "%)\n" << std::setprecision(4);
        os << "  Idle / blocking (no CPU anywhere):         " << idle_ns          / 1e9 << " s   (" << std::setprecision(1) << pct(idle_ns)          << "%)\n\n" << std::setprecision(4);
        os << "  [main-thread CPU total = Model CPU + Simulation/kernel overhead = "
           << thread_cpu_ns / 1e9 << " s]\n";
        os << "  [process-wide CPU total = main-thread CPU + Application/helper-thread CPU = "
           << process_cpu_ns / 1e9 << " s]\n";

        if ( other_thread_ns > wall_ns * 0.05 )
        {
            double avg_cores = wall_ns > 0.0 ? process_cpu_ns / wall_ns : 0.0;
            os << "\n  NOTE: Application/helper-thread CPU can legitimately exceed the wall-clock\n"
               << "  duration (and its own percentage can exceed 100%) -- CLOCK_PROCESS_CPUTIME_ID\n"
               << "  sums CPU time across every thread, and threads on different cores run truly\n"
               << "  concurrently, not sequentially. This run's process-wide CPU total divided by\n"
               << "  wall-clock time is ~" << avg_cores << "x, meaning on average about "
               << avg_cores << " CPU cores' worth\n"
               << "  of work ran simultaneously (main thread + other threads combined). This is\n"
               << "  not a measurement error -- it indicates real, genuinely parallel background\n"
               << "  thread activity (camera/audio capture, decoders, or a library's own internal\n"
               << "  thread pool, e.g. OpenCV's cv::parallel_for_ backend) worth identifying with\n"
               << "  `top -H -p <pid>` while running.\n\n";
        }
    }

    // Per-OS-thread CPU breakdown, from /proc/self/task snapshot-diffed
    // between start() and now. This is what actually answers "which
    // thread(s) are consuming the Application/helper-thread CPU shown in
    // print_summary()" -- rather than just knowing that other threads
    // exist, this shows each one individually, by TID, sorted by CPU used.
    // Linux only. Threads that were created AND destroyed entirely between
    // start() and this call won't appear (no baseline/endpoint to diff) --
    // only threads alive at both snapshot points are captured. For a
    // long-lived background thread (camera/audio capture, a persistent
    // worker pool, etc.) this is exactly what you want; for very
    // short-lived, frequently-recreated threads, use `perf record
    // --per-thread` instead, which captures the whole run continuously.
    void print_thread_breakdown( std::ostream& os = std::cout ) const
    {
#if defined(SC_PROFILER_HAVE_PROC_TASK)
        auto now = sc_profiler_snapshot_threads();

        struct row { int tid; std::string comm; double delta_s; bool is_new; };
        std::vector<row> rows;

        for ( auto& kv : now )
        {
            int tid = kv.first;
            auto base_it = m_thread_baseline.find( tid );
            if ( base_it != m_thread_baseline.end() )
            {
                double delta = kv.second.cpu_seconds - base_it->second.cpu_seconds;
                if ( delta < 0.0 ) delta = 0.0;
                rows.push_back( { tid, kv.second.comm, delta, false } );
            }
            else
            {
                // thread didn't exist at start() -- created during the run;
                // its full accumulated CPU time (can't diff against a
                // baseline that doesn't exist) is still shown, flagged.
                rows.push_back( { tid, kv.second.comm, kv.second.cpu_seconds, true } );
            }
        }

        std::sort( rows.begin(), rows.end(),
            []( const row& a, const row& b ) { return a.delta_s > b.delta_s; } );

        os << "\n=== Per-OS-Thread CPU Time (from /proc/self/task) ===\n\n";
        os << std::setw(10) << std::left << "TID"      << "  "
           << std::setw(20) << "Name (comm)"            << "  "
           << std::setw(10) << "CPU(s)"                 << "  "
           << "Note\n";
        os << std::string(10 + 20 + 10 + 10 + 6, '-') << "\n";
        for ( auto& r : rows )
        {
            os << std::setw(10) << std::left << r.tid                                       << "  "
               << std::setw(20) << r.comm                                                    << "  "
               << std::setw(10) << std::fixed << std::setprecision(3) << r.delta_s            << "  "
               << ( r.is_new ? "created during run" : "" )
               << "\n";
        }
        os << "\n"
           << "  'Name (comm)' is only descriptive if the thread called\n"
           << "  pthread_setname_np()/prctl(PR_SET_NAME) -- otherwise every\n"
           << "  thread shows the process name and you'll need `gdb -p <pid>`\n"
           << "  + `thread apply all bt` (or perf --per-thread) to identify\n"
           << "  an unnamed TID by its call stack instead.\n\n";
#else
        os << "\n[print_thread_breakdown() is only implemented for Linux "
              "(/proc/self/task) -- not available on this platform]\n\n";
#endif
    }

    // Splits each process's CPU time by what triggered the activation:
    //   - "new sim time": the process was activated at a genuinely new
    //     simulated time (sc_delta_count_at_current_time() == 0 at
    //     activation) -- real, time-driven work.
    //   - "delta re-eval": the process was activated via re-evaluation at
    //     the SAME simulated time, in a later delta cycle (e.g. a
    //     zero-time notify()/next_trigger() chain, combinational
    //     settling, signal ping-pong) -- simulated time never moved.
    // A process with a lot of CPU time in the second bucket, or a large
    // max-delta-per-timestep figure below, is a candidate for a "delta
    // cycle storm" -- real wall-clock cost that never shows up as
    // simulated-time progress, and which SimLat (see print_stats()) is
    // structurally blind to, since SimLat only measures gaps *between*
    // activations, not repeated same-instant re-activation.
    void print_delta_cycle_analysis( int top_n = 15, std::ostream& os = std::cout ) const
    {
        os << "\n=== Delta-Cycle CPU Analysis ===\n\n";
        os << "  Max delta cycles observed at a single simulated time: "
           << m_max_delta_at_single_time << "\n";
        os << "  (a large number here means the kernel re-evaluated the\n"
           << "   design many times without simulated time advancing at all\n"
           << "   at some point in the run -- worth checking which processes\n"
           << "   dominate the 'Delta re-eval CPU' column below)\n\n";

        std::vector<const stats*> sorted;
        sorted.reserve( m_stats.size() );
        for ( auto& kv : m_stats ) sorted.push_back( &kv.second );
        std::sort( sorted.begin(), sorted.end(),
            []( const stats* a, const stats* b ) {
                return a->cpu_delta_reeval_ns > b->cpu_delta_reeval_ns;
            } );

        static const std::size_t NAME_W = 42;
        os << std::setw(NAME_W) << std::left  << "Process Name" << "  "
           << std::setw(10) << std::right << "NewT Inv"          << "  "
           << std::setw(10) << "ReEval Inv"                      << "  "
           << std::setw(13) << "NewT CPU(us)"                    << "  "
           << std::setw(15) << "ReEval CPU(us)"
           << "\n";
        os << std::string(NAME_W + 10 + 10 + 13 + 15 + 8, '-') << "\n";

        int count = 0;
        for ( const stats* s : sorted )
        {
            if ( count++ >= top_n ) break;
            if ( s->cpu_delta_reeval_ns <= 0.0 && s->invocations_delta_reeval == 0 ) continue;
            os << std::setw(NAME_W) << std::left  << fit_name(s->name, NAME_W) << "  "
               << std::setw(10) << std::right << s->invocations_new_time        << "  "
               << std::setw(10) << s->invocations_delta_reeval                  << "  "
               << std::setw(13) << std::fixed << std::setprecision(3)
                                 << s->cpu_new_time_ns / 1000.0                  << "  "
               << std::setw(15) << std::fixed << std::setprecision(3)
                                 << s->cpu_delta_reeval_ns / 1000.0
               << "\n";
        }
        os << "\n";
    }

    // For every DISTINCT simulated time that occurred in the run, how many
    // delta cycles were executed there -- i.e. the actual breakdown behind
    // the single "Max delta cycles" figure in print_delta_cycle_analysis().
    // Sorted chronologically by default (sort_by_count=true switches to
    // highest-delta-count-first, for finding the worst storms directly
    // without scanning the whole timeline).
    // Cheap to compute: this reads state already maintained incrementally
    // on the hot path (see process_activated()) -- no rescanning of any
    // per-process data at report time.
    void print_delta_cycles_per_time( std::size_t max_rows = 100,
                                       bool sort_by_count = false,
                                       std::ostream& os = std::cout ) const
    {
        // Build the complete view: committed entries plus whatever's still
        // pending (the current/last simulated time, not yet transitioned
        // away from -- without this, the most recent time in the run would
        // be silently missing, since it only gets committed to the map
        // when time moves PAST it).
        std::map<sc_time, sc_dt::uint64> full = m_delta_cycles_per_time;
        if ( m_have_pending_time )
            full[ m_pending_time ] = m_pending_max_delta + 1;

        os << "\n=== Delta Cycles Per Simulated Time ===\n";
        os << "Distinct simulated times recorded: " << full.size() << "\n\n";

        std::vector<std::pair<sc_time, sc_dt::uint64>> rows( full.begin(), full.end() );
        if ( sort_by_count )
        {
            std::sort( rows.begin(), rows.end(),
                []( auto& a, auto& b ) { return a.second > b.second; } );
        }

        static const std::size_t TIME_W = 18, COUNT_W = 12;
        os << std::setw(TIME_W)  << std::left << "Sim Time" << "  "
           << std::setw(COUNT_W) << std::right << "Delta Cycles"
           << "\n";
        os << std::string(TIME_W + COUNT_W + 2, '-') << "\n";

        std::size_t shown = 0;
        for ( auto& r : rows )
        {
            if ( shown++ >= max_rows ) break;
            os << std::setw(TIME_W)  << std::left  << r.first.to_string() << "  "
               << std::setw(COUNT_W) << std::right << r.second
               << "\n";
        }
        if ( rows.size() > max_rows )
            os << "  ... (" << (rows.size() - max_rows) << " more rows not shown -- "
               << "pass a larger max_rows, or sort_by_count=true to see the worst offenders) ...\n";
        os << "\n";
    }

    // two latency-ish metrics:
    //   - SimLat (print_stats()) measures SIMULATED time between
    //     activations, which is ~0 for delta-cycle re-evaluations by
    //     construction (simulated time doesn't move within a delta cycle).
    //   - CPU Tot measures time spent DURING a process's own execution.
    //   - WallLat here measures REAL time elapsed BETWEEN a process's own
    //     activations -- which, for a process with many delta-reeval
    //     activations (see print_delta_cycle_analysis()), largely reflects
    //     how much real work OTHER processes did in between this
    //     process's own re-triggers within the same delta-cycle chain.
    // Sorted by total wall latency descending -- the processes at the top
    // are the ones spending the most real time waiting on other work to
    // happen in between their own activations.
    void print_wall_latency( int top_n = 15, std::ostream& os = std::cout ) const
    {
        std::vector<const stats*> sorted;
        sorted.reserve( m_stats.size() );
        for ( auto& kv : m_stats ) sorted.push_back( &kv.second );
        std::sort( sorted.begin(), sorted.end(),
            []( const stats* a, const stats* b ) {
                return a->total_wall_latency_ns > b->total_wall_latency_ns;
            } );

        static const std::size_t NAME_W = 42;
        os << "\n=== Wall-Clock Time Between Invocations (per process) ===\n\n";
        os << std::setw(NAME_W) << std::left  << "Process Name" << "  "
           << std::setw(8)  << std::right << "Invoc."            << "  "
           << std::setw(15) << "WallLat Tot(us)"                 << "  "
           << std::setw(15) << "WallLat Avg(us)"                 << "  "
           << std::setw(15) << "WallLat Last(us)"
           << "\n";
        os << std::string(NAME_W + 8 + 15 + 15 + 15 + 8, '-') << "\n";

        int count = 0;
        for ( const stats* s : sorted )
        {
            if ( count++ >= top_n ) break;
            double avg_us = s->invocation_count
                ? ( s->total_wall_latency_ns / static_cast<double>(s->invocation_count) ) / 1000.0
                : 0.0;
            os << std::setw(NAME_W) << std::left  << fit_name(s->name, NAME_W) << "  "
               << std::setw(8)  << std::right << s->invocation_count            << "  "
               << std::setw(15) << std::fixed << std::setprecision(3)
                                 << s->total_wall_latency_ns / 1000.0            << "  "
               << std::setw(15) << std::fixed << std::setprecision(3)
                                 << avg_us                                      << "  "
               << std::setw(15) << std::fixed << std::setprecision(3)
                                 << s->last_wall_latency_ns / 1000.0
               << "\n";
        }
        os << "\n";
    }

    // Dumps the full per-invocation timeline for whichever process is
    // currently under detailed tracking (see track_process()/
    // track_top_wall_clock_process()). Shows min/max/avg wall-gap first
    // (settles the "one outlier vs. shrinking trend" question directly),
    // then the raw entries -- capped at max_rows for very high-invocation
    // processes; when capped, shows the first half and last half of the
    // timeline (where a one-time startup outlier would be most visible,
    // and where steady-state behavior settles) rather than an arbitrary
    // truncation.
    // Best-effort correlation, NOT proof of causation: finds every process
    // recorded in the global log at the same sim_time, one delta cycle
    // EARLIER than the given entry. Any of them (or none of them, if the
    // real trigger was something that doesn't itself run as a process --
    // e.g. a port/export write from outside, or the returned names simply
    // happen to be unrelated activity that coincidentally shares the same
    // instant) could be the actual cause; this shows candidates, not a
    // definitive answer. Requires the global log to actually cover that
    // moment -- see set_global_log_capacity()/set_global_log_time_window().
    std::string find_prior_delta_candidates( const sc_time& t, sc_dt::uint64 delta_count,
                                              const std::string& exclude_name ) const
    {
        if ( delta_count == 0 ) return "(newT, no prior delta)";

        std::vector<const std::string*> names;
        for ( auto& e : m_global_log )
        {
            if ( e.sim_time == t && e.delta_count == delta_count - 1 && *e.name_ptr != exclude_name )
                names.push_back( e.name_ptr );
        }
        if ( names.empty() ) return "(not in log)";

        std::string result = *names[0];
        if ( names.size() > 1 )
            result += " +" + std::to_string( names.size() - 1 ) + " more";
        return result;
    }

    void print_tracked_process( std::size_t max_rows = 100, std::ostream& os = std::cout ) const
    {
        if ( m_tracked_name.empty() )
        {
            os << "\n[print_tracked_process(): no process is currently tracked -- "
                  "call track_process(name) or track_top_wall_clock_process() first]\n\n";
            return;
        }

        os << "\n=== Tracked Process: " << m_tracked_name << " ===\n";
        os << "Total invocations recorded: " << m_tracked_entries.size() << "\n\n";

        if ( m_tracked_entries.empty() )
        {
            os << "  (no invocations recorded yet -- tracking may have started "
                 "after this process's last activation, or it hasn't run yet)\n\n";
            return;
        }

        double min_gap = m_tracked_entries[0].wall_gap_ns;
        double max_gap = m_tracked_entries[0].wall_gap_ns;
        double sum_gap = 0.0;
        for ( auto& e : m_tracked_entries )
        {
            if ( e.wall_gap_ns < min_gap ) min_gap = e.wall_gap_ns;
            if ( e.wall_gap_ns > max_gap ) max_gap = e.wall_gap_ns;
            sum_gap += e.wall_gap_ns;
        }
        double avg_gap = sum_gap / static_cast<double>( m_tracked_entries.size() );

        os << "  WallLat gap across recorded invocations:  "
           << "min " << std::fixed << std::setprecision(3) << min_gap / 1000.0 << " us,  "
           << "avg " << avg_gap / 1000.0 << " us,  "
           << "max " << max_gap / 1000.0 << " us\n";
        os << "  (if max is far above avg/min, that's a small number of outlier\n"
           << "   gaps, not a general characteristic -- check WHEN they occur\n"
           << "   below via the Sim Time column)\n\n";

        static const std::size_t IDX_W = 8, TIME_W = 16, GAP_W = 15, CPU_W = 13, TAG_W = 8, CAUSE_W = 32;
        os << std::setw(IDX_W)  << std::right << "Inv#"      << "  "
           << std::setw(TIME_W) << "Sim Time"                << "  "
           << std::setw(GAP_W)  << "WallGap(us)"              << "  "
           << std::setw(CPU_W)  << "CPU(us)"                  << "  "
           << std::setw(TAG_W)  << "Kind"                     << "  "
           << std::setw(CAUSE_W)<< std::left << "Prior-Delta Candidate(s)"
           << "\n";
        os << std::string(IDX_W + TIME_W + GAP_W + CPU_W + TAG_W + CAUSE_W + 12, '-') << "\n";

        auto print_row = [&]( const track_entry& e )
        {
            std::string candidates = e.is_delta_reeval
                ? find_prior_delta_candidates( e.sim_time, e.delta_count, m_tracked_name )
                : "-";
            os << std::setw(IDX_W)  << std::right << e.invocation_index                    << "  "
               << std::setw(TIME_W) << e.sim_time.to_string()                                << "  "
               << std::setw(GAP_W)  << std::fixed << std::setprecision(3)
                                     << e.wall_gap_ns / 1000.0                                << "  "
               << std::setw(CPU_W)  << std::fixed << std::setprecision(3)
                                     << e.cpu_ns / 1000.0                                     << "  "
               << std::setw(TAG_W)  << ( e.is_delta_reeval ? "reeval" : "newT" )              << "  "
               << std::setw(CAUSE_W)<< std::left << fit_name(candidates, CAUSE_W)
               << "\n";
        };

        if ( m_tracked_entries.size() <= max_rows )
        {
            for ( auto& e : m_tracked_entries ) print_row(e);
        }
        else
        {
            std::size_t half = max_rows / 2;
            for ( std::size_t i = 0; i < half; i++ ) print_row( m_tracked_entries[i] );
            os << "  ... (" << (m_tracked_entries.size() - max_rows) << " rows omitted) ...\n";
            for ( std::size_t i = m_tracked_entries.size() - (max_rows - half);
                  i < m_tracked_entries.size(); i++ ) print_row( m_tracked_entries[i] );
        }
        os << "\n"
           << "  'Prior-Delta Candidate(s)' = process(es) recorded in the global log\n"
           << "  running at the same sim time, one delta cycle earlier -- CORRELATION,\n"
           << "  not proof of causation (the real trigger might be none of them, e.g. a\n"
           << "  port/export write from outside any process; or several are shown and\n"
           << "  only one is actually relevant). '(not in log)' means the global log\n"
           << "  didn't cover that moment -- see set_global_log_capacity()/\n"
           << "  set_global_log_time_window(). For a specific instant, cross-check with\n"
           << "  print_global_log_at_time() directly for the full picture, not just\n"
           << "  the first name shown here.\n\n";
    }

private:
    // Shared by print_top_delta_storms(): prints the per-delta-cycle
    // process breakdown for one specific sim_time, scanning the global
    // log. Indented under whichever "Storm #N:" header the caller wrote.
    void print_delta_breakdown_for_time( const sc_time& t, std::ostream& os ) const
    {
        std::vector<const global_log_entry*> hits;
        for ( auto& e : m_global_log )
            if ( e.sim_time == t ) hits.push_back( &e );

        if ( hits.empty() )
        {
            os << "    (not in global log -- see set_global_log_capacity()/"
                  "set_global_log_time_window())\n";
            return;
        }

        static const std::size_t DELTA_W = 8, COUNT_W = 7, NAMES_W = 55;
        os << "    " << std::setw(DELTA_W) << std::right << "Delta#" << "  "
                      << std::setw(COUNT_W) << "Count"                << "  "
                      << std::setw(NAMES_W) << std::left << "Processes"
           << "\n";
        os << "    " << std::string( DELTA_W + COUNT_W + NAMES_W + 4, '-' ) << "\n";

        sc_dt::uint64 cur_delta = hits[0]->delta_count;
        std::vector<const std::string*> names;

        auto flush = [&]()
        {
            if ( names.empty() ) return;
            std::string joined;
            std::size_t show_n = std::min<std::size_t>( names.size(), 4 );
            for ( std::size_t i = 0; i < show_n; i++ )
            {
                if ( i ) joined += ", ";
                joined += *names[i];
            }
            if ( names.size() > show_n )
                joined += " +" + std::to_string( names.size() - show_n ) + " more";
            std::string display = joined;
            if ( display.size() > NAMES_W )
                display = display.substr( 0, NAMES_W > 3 ? NAMES_W - 3 : NAMES_W ) + "...";

            os << "    " << std::setw(DELTA_W) << std::right << cur_delta << "  "
                          << std::setw(COUNT_W) << names.size()            << "  "
                          << std::setw(NAMES_W) << std::left << display
               << "\n";
        };

        for ( auto* e : hits )
        {
            if ( e->delta_count != cur_delta ) { flush(); cur_delta = e->delta_count; names.clear(); }
            names.push_back( e->name_ptr );
        }
        flush();
    }

    stats& close_span( sc_process_handle p )
    {
        stats& s = m_stats[ p.get_process_object() ];   // single lookup, pointer-keyed
        if ( s.m_span_open )   // else: already asleep/idle -- nothing to close
        {
            double now_ns = sc_profiler_thread_cpu_ns();
            double delta  = now_ns - s.m_span_start_ns;
            if ( delta < 0.0 ) delta = 0.0; // guard against clock quirks
            s.invocation_count++;
            s.last_runtime_ns  = delta;
            s.total_runtime_ns += delta;
            if ( s.m_span_is_reeval )
            {
                s.cpu_delta_reeval_ns += delta;
                s.invocations_delta_reeval++;
            }
            else
            {
                s.cpu_new_time_ns += delta;
                s.invocations_new_time++;
            }

            if ( s.m_is_tracked )
            {
                track_entry e;
                e.invocation_index = s.invocation_count;
                e.sim_time          = sc_time_stamp();          // unchanged since activation, no wait() crossed a span
                e.delta_count       = s.m_span_delta_count;      // raw delta count at this activation
                e.wall_gap_ns       = s.last_wall_latency_ns;    // gap before THIS activation, set at process_activated()
                e.cpu_ns            = delta;                    // this invocation's own CPU cost, just computed above
                e.is_delta_reeval   = s.m_span_is_reeval;
                m_tracked_entries.push_back( e );
            }

            if ( m_global_log_cap > 0 )
            {
                sc_time now_sim = sc_time_stamp();
                bool in_window = m_log_windows.empty();
                if ( !in_window )
                {
                    for ( auto& w : m_log_windows )
                    {
                        if ( now_sim >= w.first && now_sim <= w.second ) { in_window = true; break; }
                    }
                }
                if ( in_window )
                {
                    global_log_entry g;
                    g.global_seq   = ++m_global_seq_counter;
                    g.sim_time     = now_sim;
                    g.delta_count  = s.m_span_delta_count;
                    g.name_ptr     = &s.name;
                    g.is_reeval    = s.m_span_is_reeval;
                    g.cpu_ns       = delta;
                    m_global_log.push_back( g );
                    if ( m_global_log.size() > m_global_log_cap ) m_global_log.pop_front();
                }
            }

            s.m_span_open       = false;
        }
        return s;
    }

private:
    std::unordered_map<const sc_object*, stats> m_stats;
    bool   m_registered = false;
    double m_wall_start_ns        = 0.0;
    double m_thread_cpu_start_ns  = 0.0;
    double m_process_cpu_start_ns = 0.0;
    sc_dt::uint64 m_max_delta_at_single_time = 0;
    std::map<sc_time, sc_dt::uint64> m_delta_cycles_per_time;
    sc_time       m_pending_time       = SC_ZERO_TIME;
    sc_dt::uint64 m_pending_max_delta  = 0;
    bool          m_have_pending_time  = false;
    std::string m_tracked_name;
    std::vector<track_entry> m_tracked_entries;
    std::deque<global_log_entry> m_global_log;
    std::size_t m_global_log_cap = 50000;
    std::uint64_t m_global_seq_counter = 0;
    std::vector<std::pair<sc_time, sc_time>> m_log_windows;
#if defined(SC_PROFILER_HAVE_PROC_TASK)
    std::map<int, sc_profiler_thread_snapshot> m_thread_baseline;
#endif

private:
    sc_process_profiler( const sc_process_profiler& ) = delete;
    sc_process_profiler& operator=( const sc_process_profiler& ) = delete;
};

} // namespace sc_core

#endif // SC_PROCESS_PROFILER_H_INCLUDED_

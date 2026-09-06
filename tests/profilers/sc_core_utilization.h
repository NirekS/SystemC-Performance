/*****************************************************************************

  sc_process_profiler.h -- Process performance profiling, built entirely on
  the sc_process_callback interface (see sc_process_callback_if.h /
  sc_process_callback_registry.h, wired into the kernel).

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
#include <vector>
#include <algorithm>
#include <iostream>
#include <iomanip>
#include <string>
#include <cstdint>
#include <chrono>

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
        sc_time         total_sim_latency = SC_ZERO_TIME; // sim time spent idle before each reactivation, summed
        sc_time         last_sim_latency  = SC_ZERO_TIME;
        bool            terminated       = false;

    private:
        friend class sc_process_profiler;
        double          m_span_start_ns   = 0.0;         // scratch: this-thread CPU time at span start
        sc_time         m_went_idle_at    = SC_ZERO_TIME; // scratch: sim time this process last went idle (or was created)
        bool            m_have_idle_mark  = false;        // false only before the very first created()/halted()
        bool            m_span_open       = false;        // true iff activated() fired without a matching halted()/terminated() yet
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
        stats& s = m_stats[ p.name() ];
        s.name = p.name();
        s.kind = p.proc_kind();
        s.m_went_idle_at   = sc_time_stamp();
        s.m_have_idle_mark = true;
    }

    void process_activated( sc_process_handle p ) override
    {
        stats& s = m_stats[ p.name() ];

        if ( s.m_have_idle_mark )
        {
            sc_time latency = sc_time_stamp() - s.m_went_idle_at;
            s.last_sim_latency   = latency;
            s.total_sim_latency += latency;
        }

        s.m_span_start_ns = sc_profiler_thread_cpu_ns();
        s.m_span_open     = true;
    }

    void process_halted( sc_process_handle p ) override
    {
        close_span( p );
        stats& s = m_stats[ p.name() ];
        s.m_went_idle_at   = sc_time_stamp();
        s.m_have_idle_mark = true;
    }

    void process_terminated( sc_process_handle p ) override
    {
        close_span( p );
        m_stats[ p.name() ].terminated = true;
    }

    // -------- reporting --------

    const std::unordered_map<std::string, stats>& all_stats() const { return m_stats; }

    void print_stats( std::ostream& os = std::cout ) const
    {
        os << "\n=== SystemC Process Statistics (CPU time vs. simulated latency) ===\n";
        os << "Total processes: " << m_stats.size() << "\n\n";
        os << std::setw(38) << std::left  << "Process Name"
           << std::setw(10) << std::right << "Invoc."
           << std::setw(14) << "CPU Tot(us)"
           << std::setw(14) << "CPU Last(us)"
           << std::setw(16) << "SimLat Tot"
           << std::setw(16) << "SimLat Last"
           << "  State\n";
        os << std::string(112, '-') << "\n";

        for ( auto& kv : m_stats )
        {
            const stats& s = kv.second;
            os << std::setw(38) << std::left  << s.name
               << std::setw(10) << std::right << s.invocation_count
               << std::setw(14) << std::fixed << std::setprecision(3)
                                 << s.total_runtime_ns / 1000.0
               << std::setw(14) << std::fixed << std::setprecision(3)
                                 << s.last_runtime_ns / 1000.0
               << std::setw(16) << s.total_sim_latency.to_string()
               << std::setw(16) << s.last_sim_latency.to_string()
               << "  " << ( s.terminated ? "TERMINATED" : "ACTIVE" )
               << "\n";
        }
        os << "\n"
           << "  CPU Tot/Last  = this-thread CPU time actually spent executing (SystemC main thread)\n"
           << "  SimLat Tot/Last = simulated time this process sat idle before being\n"
           << "                    reactivated (event wait / time wait), summed / most recent\n\n";
    }

    void print_top( int top_n = 10, std::ostream& os = std::cout ) const
    {
        std::vector<const stats*> sorted;
        sorted.reserve( m_stats.size() );
        for ( auto& kv : m_stats ) sorted.push_back( &kv.second );

        std::sort( sorted.begin(), sorted.end(),
            []( const stats* a, const stats* b ) {
                return a->total_runtime_ns > b->total_runtime_ns;
            } );

        os << "\n=== Top " << top_n << " Processes by CPU Time ===\n\n";
        os << std::setw(38) << std::left  << "Process Name"
           << std::setw(10) << std::right << "Invoc."
           << std::setw(14) << "CPU Tot(us)"
           << std::setw(12) << "CPU Avg(ns)"
           << std::setw(16) << "SimLat Tot"
           << "\n";
        os << std::string(90, '-') << "\n";

        int count = 0;
        for ( const stats* s : sorted )
        {
            if ( count++ >= top_n ) break;
            double avg_ns = s->invocation_count
                ? s->total_runtime_ns / static_cast<double>(s->invocation_count)
                : 0.0;
            os << std::setw(38) << std::left  << s->name
               << std::setw(10) << std::right << s->invocation_count
               << std::setw(14) << std::fixed << std::setprecision(3)
                                 << s->total_runtime_ns / 1000.0
               << std::setw(12) << std::fixed << std::setprecision(1)
                                 << avg_ns
               << std::setw(16) << s->total_sim_latency.to_string()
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
    for ( auto& kv : m_stats ) {
        sum_cpu_ns       += kv.second.total_runtime_ns;
        sum_invocations  += kv.second.invocation_count;
    }

    double wall_ns        = sc_profiler_wall_time_ns()    - m_wall_start_ns;
    double thread_cpu_ns  = sc_profiler_thread_cpu_ns()   - m_thread_cpu_start_ns;
    double process_cpu_ns = sc_profiler_process_cpu_ns()  - m_process_cpu_start_ns;

    double kernel_ns = thread_cpu_ns - sum_cpu_ns;
    if ( kernel_ns < 0.0 ) kernel_ns = 0.0;

    double other_thread_ns = process_cpu_ns - thread_cpu_ns;
    if ( other_thread_ns < 0.0 ) other_thread_ns = 0.0;

    // Calculate average CPU utilization
    double avg_cores = wall_ns > 0.0 ? process_cpu_ns / wall_ns : 0.0;
    
    // Calculate idle time (only valid if avg_cores < 1.0)
    double idle_ns = 0.0;
    bool has_idle = false;
    if ( avg_cores < 1.0 ) {
        idle_ns = wall_ns - process_cpu_ns;
        has_idle = true;
    }

    auto pct_wall = [&]( double part ) {
        return wall_ns > 0.0 ? ( part / wall_ns * 100.0 ) : 0.0;
    };
    
    auto pct_thread = [&]( double part ) {
        return thread_cpu_ns > 0.0 ? ( part / thread_cpu_ns * 100.0 ) : 0.0;
    };

    os << "\n=== Simulation Totals (all " << m_stats.size() << " tracked processes) ===\n\n";
    os << "  Total invocations (all processes):        " << sum_invocations << "\n\n";
    
    os << "  Real wall-clock time since start():        " 
       << std::fixed << std::setprecision(1) << wall_ns / 1e9 << " s\n\n";
    
    os << "  Main Thread (SystemC scheduler):\n";
    os << "    Model CPU (sum of all processes):        " 
       << sum_cpu_ns / 1e9 << " s   (" << pct_thread(sum_cpu_ns) << "% of main thread)\n";
    os << "    Simulation/kernel overhead:              " 
       << kernel_ns / 1e9 << " s   (" << pct_thread(kernel_ns) << "% of main thread)\n";
    os << "    Main thread CPU total:                   " 
       << thread_cpu_ns / 1e9 << " s   (" << pct_wall(thread_cpu_ns) << "% of wall time)\n\n";
    
    os << "  Application/Helper Threads:\n";
    os << "    Helper-thread CPU (all other threads):   " 
       << other_thread_ns / 1e9 << " s   (" << pct_wall(other_thread_ns) << "% of wall time)\n\n";
    
    os << "  Process-Wide Totals:\n";
    os << "    Process-wide CPU (all threads combined): " 
       << process_cpu_ns / 1e9 << " s   (" << pct_wall(process_cpu_ns) << "% of wall time)\n";
    os << "    Average CPU utilization:                 " 
       << std::fixed << std::setprecision(2) << avg_cores << " cores\n";
    
    if ( has_idle ) {
        os << "    Idle / blocking (no CPU anywhere):      " 
           << idle_ns / 1e9 << " s   (" << pct_wall(idle_ns) << "% of wall time)\n";
    } else {
        os << "    Idle / blocking:                         N/A (multi-core utilization > 100%)\n";
    }
    
    os << "\n";
    
    if ( avg_cores > 1.1 ) {
        os << "  NOTE: Process-wide CPU time (" << process_cpu_ns / 1e9 << " s) exceeds wall-clock time\n"
           << "  (" << wall_ns / 1e9 << " s) because multiple threads ran concurrently on different cores.\n"
           << "  Average utilization of ~" << avg_cores << " cores means that much CPU work ran in parallel.\n"
           << "  This is NOT a measurement errorâit indicates real, simultaneous multi-threaded activity.\n"
           << "  Use print_thread_breakdown() to see which specific threads consumed this CPU time.\n\n";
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
        os << std::setw(10) << std::left << "TID"
           << std::setw(20) << "Name (comm)"
           << std::setw(14) << "CPU(s)"
           << "Note\n";
        os << std::string(56, '-') << "\n";
        for ( auto& r : rows )
        {
            os << std::setw(10) << std::left << r.tid
               << std::setw(20) << r.comm
               << std::setw(14) << std::fixed << std::setprecision(3) << r.delta_s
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

private:
    void close_span( sc_process_handle p )
    {
        stats& s = m_stats[ p.name() ];
        if ( !s.m_span_open ) return; // already asleep/idle -- nothing to close
        double now_ns = sc_profiler_thread_cpu_ns();
        double delta  = now_ns - s.m_span_start_ns;
        if ( delta < 0.0 ) delta = 0.0; // guard against clock quirks
        s.invocation_count++;
        s.last_runtime_ns  = delta;
        s.total_runtime_ns += delta;
        s.m_span_open       = false;
    }

private:
    std::unordered_map<std::string, stats> m_stats;
    bool   m_registered = false;
    double m_wall_start_ns        = 0.0;
    double m_thread_cpu_start_ns  = 0.0;
    double m_process_cpu_start_ns = 0.0;
#if defined(SC_PROFILER_HAVE_PROC_TASK)
    std::map<int, sc_profiler_thread_snapshot> m_thread_baseline;
#endif

private:
    sc_process_profiler( const sc_process_profiler& ) = delete;
    sc_process_profiler& operator=( const sc_process_profiler& ) = delete;
};

} // namespace sc_core

#endif // SC_PROCESS_PROFILER_H_INCLUDED_

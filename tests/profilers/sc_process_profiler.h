/*****************************************************************************


  sc_process_profiler.h -- Per-process CPU profiler for SystemC simulations.

  Built entirely on sc_process_callback (sc_process_callback_if.h).
  No kernel changes required; drop this header into any project.

  Clock strategy:
    CLOCK_THREAD_CPUTIME_ID  -- per-span, main thread only; immune to
                                 other-thread contamination.
    CLOCK_PROCESS_CPUTIME_ID -- aggregate snapshot; difference vs. thread
                                 clock gives helper-thread CPU automatically.

  Caveat: only isolates overhead on a genuinely different OS thread.
  See README_sc_process_thread_profiler.md for full details.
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

// Read the given POSIX clock in nanoseconds; falls back to steady_clock.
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

// CLOCK_THREAD_CPUTIME_ID: CPU time of this thread only (per-process span timing).
inline double sc_profiler_thread_cpu_ns()
{
#if defined(SC_PROFILER_HAVE_CLOCK_GETTIME)
    return sc_profiler_clock_ns( CLOCK_THREAD_CPUTIME_ID );
#else
    return sc_profiler_clock_ns( 0 );
#endif
}

// CLOCK_PROCESS_CPUTIME_ID: all threads combined (aggregate snapshot only).
inline double sc_profiler_process_cpu_ns()
{
#if defined(SC_PROFILER_HAVE_CLOCK_GETTIME)
    return sc_profiler_clock_ns( CLOCK_PROCESS_CPUTIME_ID );
#else
    return sc_profiler_clock_ns( 0 );
#endif
}

// Monotonic wall-clock time in nanoseconds.
inline double sc_profiler_wall_time_ns()
{
    using namespace std::chrono;
    return static_cast<double>(
        duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count() );
}

#if defined(SC_PROFILER_HAVE_PROC_TASK)
// Per-OS-thread CPU snapshot read from /proc/self/task (Linux only).
// Unnamed threads show the process name as 'comm'; identified by TID.
struct sc_profiler_thread_snapshot
{
    std::string comm;
    double      cpu_seconds = 0.0;
};

// Snapshot all live OS threads; returns map keyed by TID.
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

        // Parse utime(14)+stime(15) from /proc/<tid>/stat; skip past closing ')'
        // of comm field (which may contain spaces) before counting fields.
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
//  Derives from sc_process_callback; accumulates per-process invocation
//  counts, this-thread CPU time, and simulated idle latency design-wide.
// ----------------------------------------------------------------------------
class sc_process_profiler : public sc_process_callback
{
public:
    struct stats
    {
        std::string       name;
        sc_curr_proc_kind kind             = SC_NO_PROC_;
        std::uint64_t     invocation_count = 0;            // completed activated→halted spans
        double            total_runtime_ns = 0.0;          // accumulated this-thread CPU (ns)
        double            last_runtime_ns  = 0.0;          // CPU time of most recent span (ns)
        sc_time           total_sim_latency = SC_ZERO_TIME; // total simulated idle time
        sc_time           last_sim_latency  = SC_ZERO_TIME; // simulated idle time before last activation
        bool              terminated        = false;

    private:
        friend class sc_process_profiler;
        // Scratch fields used between activated/halted pairs -- not public metrics.
        double  m_span_start_ns  = 0.0;
        sc_time m_went_idle_at   = SC_ZERO_TIME;
        bool    m_have_idle_mark = false;
        bool    m_span_open      = false;
    };

    sc_process_profiler()  {}
    ~sc_process_profiler() { stop(); }

    // Register with the kernel callback system and record start timestamps.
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
        s.m_went_idle_at   = sc_time_stamp();
        s.m_have_idle_mark = true;
    }

    void process_activated( sc_process_handle p ) override
    {
        stats& s = m_stats[ p.get_process_object() ];   // single lookup, pointer-keyed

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
        stats& s = close_span( p );   // single lookup, reused below (was two lookups)
        s.m_went_idle_at   = sc_time_stamp();
        s.m_have_idle_mark = true;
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
#if defined(SC_PROFILER_HAVE_PROC_TASK)
    std::map<int, sc_profiler_thread_snapshot> m_thread_baseline;
#endif

private:
    sc_process_profiler( const sc_process_profiler& ) = delete;
    sc_process_profiler& operator=( const sc_process_profiler& ) = delete;
};

} // namespace sc_core

#endif // SC_PROCESS_PROFILER_H_INCLUDED_


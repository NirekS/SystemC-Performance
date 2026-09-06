// sample_test_multithread_cpu.cpp
//
// Demonstrates: detecting how many CPU threads are running concurrently
// alongside the SystemC simulation, using sc_process_profiler's automatic
// clock-diff mechanism (CLOCK_PROCESS_CPUTIME_ID vs CLOCK_THREAD_CPUTIME_ID)
// -- no manual instrumentation of the background threads required.
//
// Two background threads are spawned here with plain C++ std::thread, each
// burning real CPU for a known duration, so the reported numbers can be
// checked against what the test itself controls.
//
//   TO ADAPT FOR REAL OPENCV USAGE (matching a real camera/video-processing
//   investigation): replace worker_a_fn()/worker_b_fn() with either
//     - a cv::VideoCapture read loop running on its own std::thread (a
//       camera-capture pipeline's own dedicated thread, separate from
//       OpenCV's internal parallel_for_ pool), or
//     - a call to an OpenCV function known to use cv::parallel_for_
//       internally (e.g. cvtColor, resize) -- but note: cv::setNumThreads(n)
//       controls THAT pool's size specifically, and is a different
//       mechanism from a persistent capture thread. Test both separately
//       if you need to tell them apart, exactly as was done in the real
//       investigation this sample is modeled on.
//
// Compile:
//   g++ -std=c++17 -I$SYSTEMC_HOME/include -L$SYSTEMC_HOME/lib \
//       -Wl,-rpath,$SYSTEMC_HOME/lib \
//       sample_test_multithread_cpu.cpp -lsystemc -lpthread \
//       -o sample_test_multithread_cpu
// Run:
//   ./sample_test_multithread_cpu

#include "profilers/sc_core_utilization.h"
#include <thread>
#include <atomic>
#include <chrono>

using namespace sc_core;

std::atomic<bool> g_stop{false};

// Real, sustained CPU work -- burns cycles continuously until told to stop.
static void busy_spin( std::atomic<bool>& stop_flag )
{
    while ( !stop_flag.load() )
    {
        volatile long acc = 0;
        for ( long j = 0; j < 200000; j++ ) acc += j;
    }
}

// Named worker threads, so print_thread_breakdown() can identify them by
// name instead of just a bare TID -- requires pthread_setname_np(), which
// is why this isn't just a lambda passed straight to std::thread.
static void worker_a_fn() { pthread_setname_np( pthread_self(), "worker_a" ); busy_spin( g_stop ); }
static void worker_b_fn() { pthread_setname_np( pthread_self(), "worker_b" ); busy_spin( g_stop ); }
static void worker_c_fn() { pthread_setname_np( pthread_self(), "worker_c" ); busy_spin( g_stop ); }
static void worker_d_fn() { pthread_setname_np( pthread_self(), "worker_d" ); busy_spin( g_stop ); }
static void worker_e_fn() { pthread_setname_np( pthread_self(), "worker_e" ); busy_spin( g_stop ); }
static void worker_f_fn() { pthread_setname_np( pthread_self(), "worker_f" ); busy_spin( g_stop ); }
static void worker_g_fn() { pthread_setname_np( pthread_self(), "worker_g" ); busy_spin( g_stop ); }
//static void worker_h_fn() { pthread_setname_np( pthread_self(), "worker_h" ); busy_spin( g_stop ); }

SC_MODULE(Dut)
{
    void main_loop()
    {
        for ( int i = 0; i < 5; i++ )
        {
            wait( 10, SC_NS );
            std::this_thread::sleep_for( std::chrono::milliseconds(100) );  // stretches
            volatile long acc = 0;                                          // real wall time so
            for ( long j = 0; j < 500000; j++ ) acc += j;                   // the background
        }                                                                    // workers get a
    }                                                                        // meaningful window
    SC_CTOR(Dut) { SC_THREAD(main_loop); }
};

int sc_main( int argc, char* argv[] )
{
    sc_process_profiler profiler;

    // Two real background threads, doing real CPU work, entirely outside
    // SystemC's own scheduling -- exactly the scenario print_summary()'s
    // "Application/helper-thread CPU (auto)" bucket is designed to catch.
    std::thread worker_a( worker_a_fn );
    std::thread worker_b( worker_b_fn );
    std::thread worker_c( worker_c_fn );
    std::thread worker_d( worker_d_fn );
    std::thread worker_e( worker_e_fn );
    std::thread worker_f( worker_f_fn );
    std::thread worker_g( worker_g_fn );
//    std::thread worker_h( worker_h_fn );
    

    profiler.start();   // must precede module construction
    Dut dut( "dut" );
    sc_start( 50, SC_NS );

    // Report BEFORE joining -- print_thread_breakdown() reads
    // /proc/self/task, which no longer has an entry for a thread once
    // it's been joined. print_summary()'s process-wide CPU figure is
    // cumulative and unaffected either way, but print together for a
    // consistent snapshot.
    profiler.print_summary();
    profiler.print_thread_breakdown();

    g_stop.store( true );
    worker_a.join();
    worker_b.join();
    worker_c.join();
    worker_d.join();
    worker_e.join();
    worker_f.join();
    worker_g.join();
//    worker_h.join();
 

    profiler.stop();
    return 0;
}

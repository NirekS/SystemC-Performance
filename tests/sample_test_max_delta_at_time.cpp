// sample_test_max_delta_at_time.cpp
//
// Demonstrates: finding the maximum number of delta cycles executed at a
// single simulated time, and identifying exactly which simulated instant(s)
// it happened at -- print_delta_cycles_per_time() and
// print_max_delta_storms() / max_delta_storm_times().
//
// A "delta cycle" is one evaluate/update pass of the kernel; several can
// happen at the SAME simulated instant (simulated time frozen) if a
// signal write or zero-time notify() keeps re-triggering processes before
// the kernel is done settling. This sample deliberately builds three
// storms of different, known sizes at three known simulated times, so the
// reported numbers can be checked directly against what the test controls.
//

#include "profilers/sc_process_profiler_delta_cycle_max_process.h"
using namespace sc_core;

SC_MODULE(Dut)
{
    sc_event storm_small_ev, storm_medium_ev, storm_big_ev;
    int n_small = 0, n_medium = 0, n_big = 0;

    // Re-triggers itself via notify(SC_ZERO_TIME): each notify schedules
    // another delta cycle at the SAME simulated time, not a time advance.
    void storm_small()  { n_small++;  if ( n_small  < 5  ) storm_small_ev.notify( SC_ZERO_TIME ); }
    void storm_medium() { n_medium++; if ( n_medium < 20 ) storm_medium_ev.notify( SC_ZERO_TIME ); }
    void storm_big()    { n_big++;    if ( n_big    < 50 ) storm_big_ev.notify( SC_ZERO_TIME ); }   // the max

    SC_CTOR(Dut)
    {
        SC_METHOD(storm_small);  sensitive << storm_small_ev;  dont_initialize();
        SC_METHOD(storm_medium); sensitive << storm_medium_ev; dont_initialize();
        SC_METHOD(storm_big);    sensitive << storm_big_ev;    dont_initialize();
    }
};

int sc_main( int argc, char* argv[] )
{
    sc_process_profiler profiler;
    profiler.start();   // must precede module construction

    Dut dut( "dut" );

    // Three storms at three known, well-separated simulated times.
    sc_start( 10, SC_NS );
    dut.storm_small_ev.notify( SC_ZERO_TIME );    // storm at t=10ns  -> 5 deltas
    sc_start( 10, SC_NS );
    dut.storm_medium_ev.notify( SC_ZERO_TIME );   // storm at t=20ns  -> 20 deltas
    sc_start( 10, SC_NS );
    dut.storm_big_ev.notify( SC_ZERO_TIME );      // storm at t=30ns  -> 50 deltas (expected max)
    sc_start( 1, SC_NS );

    std::cout << "\n--- Chronological view (all simulated times) ---\n";
    profiler.print_delta_cycles_per_time();

    std::cout << "\n--- Sorted by count, worst first ---\n";
    profiler.print_delta_cycles_per_time( 10, /*sort_by_count=*/true );

    std::cout << "\n--- The true maximum, and every time tied at it ---\n";
    profiler.print_max_delta_storms();   // expect exactly 1 instance, at t=30ns, count=50

    profiler.stop();
    return 0;
}

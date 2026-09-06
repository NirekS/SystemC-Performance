// sample_test_process_delta_advance.cpp
//
// Demonstrates: a process that gets activated mostly via DELTA
// RE-EVALUATION (ReEval) rather than genuinely new simulated time -- the
// pattern actually found on a real design during this project's
// development (one process showing ~1 "new time" activation out of
// thousands total, the rest all ReEval).
//
// IMPORTANT, and the reason this sample is built the way it is: ReEval is
// a GLOBAL flag, not "re-triggered relative to this process's own last
// activation." A process tagged ReEval just means SOME process, anywhere
// in the design, already caused a delta pass at that instant before this
// process's own turn came up -- it does NOT mean simulated time is frozen
// at one single point for many activations in a row. This sample builds
// that exact pattern deliberately: `target` is activated once per "round,"
// at FIVE DIFFERENT, genuinely distinct simulated times -- but every one
// of those activations is still tagged ReEval, because `target` is always
// a downstream responder (driven by `intermediate`'s signal write, one
// delta cycle after `driver` kicks things off), never the first process
// dispatched at that instant.
//
// Compile:
//   g++ -std=c++17 -I$SYSTEMC_HOME/include -L$SYSTEMC_HOME/lib \
//       -Wl,-rpath,$SYSTEMC_HOME/lib \
//       sample_test_process_delta_advance.cpp -lsystemc -lpthread \
//       -o sample_test_process_delta_advance
// Run:
//   ./sample_test_process_delta_advance

#include "profilers/sc_process_profiler_delta_cycle_process_tracker.h"

using namespace sc_core;

SC_MODULE(Dut)
{
    sc_event mid_ev;
    sc_signal<bool> sig{ "sig" };

    // Drives five rounds, at five distinct simulated times -- the "new
    // time" mover in this chain.
    void driver()
    {
        for ( int round = 0; round < 5; round++ )
        {
            wait( 20, SC_NS );
            mid_ev.notify( SC_ZERO_TIME );   // schedules `intermediate` for the NEXT delta cycle
        }
    }

    // Runs one delta cycle after `driver`, at the same (new) simulated
    // time -- itself tagged ReEval, since `driver` already ran there first.
    void intermediate()
    {
        sig.write( !sig.read() );            // schedules `target` for the delta cycle after THIS one
    }

    // The process this sample is actually about: always the LAST link in
    // the chain, always ReEval, across every one of its 5 activations --
    // even though each activation is at a genuinely different simulated
    // time.
    void target()
    {
        volatile int x = 1; (void)x;
    }

    SC_CTOR(Dut)
    {
        SC_THREAD(driver);
        SC_METHOD(intermediate); sensitive << mid_ev; dont_initialize();
        SC_METHOD(target);       sensitive << sig;    dont_initialize();
    }
};

int sc_main( int argc, char* argv[] )
{
    sc_process_profiler profiler;
    profiler.track_process( "dut.target" );   // set up tracking before construction

    profiler.start();                          // must precede module construction

    Dut dut( "dut" );
    sc_start( 110, SC_NS );
    profiler.print_stats();
    profiler.print_summary();

    std::cout << "\n--- Per-process NewT vs ReEval split ---\n";
    profiler.print_delta_cycle_analysis();
    // Expect: dut.target shows 0 NewT invocations, 5 ReEval invocations.

    std::cout << "\n--- Full per-invocation timeline for dut.target ---\n";
    profiler.print_tracked_process();
    // Expect: 5 rows, Kind=reeval every time, but 5 DIFFERENT Sim Time
    // values -- confirming ReEval activity spread across genuinely
    // distinct simulated instants, not frozen at one point.


    profiler.stop();
    return 0;
}

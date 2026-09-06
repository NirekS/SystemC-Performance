// Proves that wait() time (simulated idle time) is NOT counted as CPU time
// by sc_process_profiler -- only the process's own execution between
// waits should show up.
#include "profilers/sc_process_profiler.h"

using namespace sc_core;

SC_MODULE(Dut) {
    // Sleeps for a long *simulated* time, does trivial work between waits.
    void long_waiter() {
        for (int i = 0; i < 20; i++) {
            wait(100, SC_US);           // 100,000 ns simulated per iteration
            volatile int x = i;         // negligible real CPU work
            (void)x;
        }
    }
    // Wakes frequently (short simulated wait) but burns real CPU each time.
    void short_busy() {
        for (int i = 0; i < 20; i++) {
            wait(1, SC_NS);              // 1 ns simulated per iteration
            volatile long acc = 0;
            for (long j = 0; j < 2000000; j++) acc += j; // real work
        }
    }
    SC_CTOR(Dut) {
        SC_THREAD(long_waiter);
        SC_THREAD(short_busy);
    }
};

int sc_main(int argc, char* argv[]) {
    sc_process_profiler global_profiler;
    global_profiler.start();

    Dut dut("dut");
    sc_start(3, SC_MS);   // plenty of simulated time for both to finish
    global_profiler.print_stats();
    global_profiler.print_top(20);
    global_profiler.print_summary();
    global_profiler.print_thread_breakdown();
    global_profiler.stop();

    return 0;
}

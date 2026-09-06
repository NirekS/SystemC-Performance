SYSTEMC_HOME_PERFORMANCE ?= $(shell pwd)

# WSL - specific perf tools (REPLACE if running on Native Linux)
PERF = /usr/lib/linux-tools/6.8.0-137-generic/perf
PERF_DATA = /tmp/systemc_profile.data

#SYSTEMC_INCLUDE = $(SYSTEMC_HOME_PERFORMANCE)/systemc_modified/systemc-3.0.1_cxx20_modified/include
#SYSTEMC_LIB     = $(SYSTEMC_HOME_PERFORMANCE)/systemc_modified/systemc-3.0.1_cxx20_modified/lib64
 
SYSTEMC_INCLUDE =  $(SYSTEMC_HOME_PERFORMANCE)/systemc-301_performance/include
SYSTEMC_LIB =  $(SYSTEMC_HOME_PERFORMANCE)/systemc-301_performance/lib

CXX = g++
CXXFLAGS = -std=c++20 -I$(SYSTEMC_INCLUDE)
LDFLAGS = -L$(SYSTEMC_LIB) -Wl,-rpath,$(SYSTEMC_LIB) -Wl,--disable-new-dtags
LDLIBS = -lsystemc

TEST ?= tests/test_wait_exclusion.cpp

all:
	$(CXX) $(CXXFLAGS) $(TEST) $(LDFLAGS) $(LDLIBS) -o test.exe

run:
	./test.exe

perf:
	$(PERF) record -o $(PERF_DATA) ./test.exe

perf-report:
	$(PERF) report -i $(PERF_DATA)

perf-report-stdio:
	$(PERF) report -i $(PERF_DATA) --stdio

perf-per-thread:
	$(PERF) report -i $(PERF_DATA) --stdio --sort pid,comm,symbol

clean:
	rm -f test.exe $(PERF_DATA) perf.data perf.data.old

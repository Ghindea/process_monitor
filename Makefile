CXX      = g++
CXXFLAGS = -std=c++20 -Wall -Wextra -O2 -fPIC
LDFLAGS  = -pthread

TRACER    = pebs_tracer
BENCHMARK = benchmark

SRC_OBJS = src/globals.o \
           src/memmap.o \
           src/perf_open.o \
           src/ring_reader.o \
           src/output.o \
           src/main.o

all: $(TRACER) $(BENCHMARK)

$(TRACER): $(SRC_OBJS)
	$(CXX) $(CXXFLAGS) -o $@ $^ $(LDFLAGS)

src/%.o: src/%.cpp
	$(CXX) $(CXXFLAGS) -c -o $@ $<

$(BENCHMARK): benchmark.cpp
	$(CXX) $(CXXFLAGS) -o $@ $< $(LDFLAGS)

clean:
	rm -f $(TRACER) $(BENCHMARK) src/*.o

# Lower paranoid level (required for perf events on most systems)
paranoid:
	sudo sysctl kernel.perf_event_paranoid=1
	@echo "perf_event_paranoid set to 1. Run 'make run' now."

# Run tracer + benchmark (requires paranoid <= 2)
run: all
	sudo ./$(TRACER) -- ./$(BENCHMARK) 1

# Run with visualizer (open in separate terminal first: make vis)
run-all: all
	sudo ./$(TRACER) -- ./$(BENCHMARK) 1

vis:
	python3 visualizer.py

.PHONY: all clean paranoid run run-all vis

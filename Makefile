CXX = g++
CXXFLAGS = -std=c++20 -Wall -Wextra -O2 -fPIC
LDFLAGS = -pthread

# Targets
TRACER = pebs_tracer
BENCHMARK = benchmark

# Source files
TRACER_SRCS = pebs_tracer.cpp
TRACER_OBJS = $(TRACER_SRCS:.cpp=.o)

BENCHMARK_SRCS = benchmark.cpp
BENCHMARK_OBJS = $(BENCHMARK_SRCS:.cpp=.o)

# Default target
all: $(TRACER) $(BENCHMARK)

$(TRACER): $(TRACER_OBJS)
	$(CXX) $(CXXFLAGS) -o $@ $^ $(LDFLAGS)

$(BENCHMARK): $(BENCHMARK_OBJS)
	$(CXX) $(CXXFLAGS) -o $@ $^ $(LDFLAGS)

%.o: %.cpp
	$(CXX) $(CXXFLAGS) -c $< -o $@

clean:
	rm -f $(TRACER_OBJS) $(TRACER) $(BENCHMARK_OBJS) $(BENCHMARK)

run-tracer: $(TRACER)
	./$(TRACER) -- ./$(BENCHMARK) 1

run-benchmark: $(BENCHMARK)
	./$(BENCHMARK) 1

submission: clean all
	@echo "Creating submission archive..."
	@tar -czf pebs_tracer_submission.tar.gz \
		pebs_tracer.cpp \
		benchmark.cpp \
		visualizer.py \
		Makefile \
		README.md \
		QUICKSTART.md \
		PROJECT_SUMMARY.md \
		setup.sh \
		test.sh
	@echo "✓ Created pebs_tracer_submission.tar.gz"
	@echo "Archive contents:"
	@tar -tzf pebs_tracer_submission.tar.gz | sed 's/^/  /'

verify: all
	@echo "Verifying build artifacts..."
	@test -f pebs_tracer && echo "✓ pebs_tracer executable found" || (echo "✗ pebs_tracer not found"; exit 1)
	@test -f benchmark && echo "✓ benchmark executable found" || (echo "✗ benchmark not found"; exit 1)
	@test -f visualizer.py && echo "✓ visualizer.py found" || (echo "✗ visualizer.py not found"; exit 1)
	@echo "✓ All artifacts verified"

.PHONY: all clean run-tracer run-benchmark submission verify

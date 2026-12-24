.PHONY: all clean test benchmark

CC ?= cc
CFLAGS ?= -O3 -march=native -flto -Wall -Wextra -Wpedantic
LDLIBS ?= -pthread

all: cscan

cscan: cscan.c
	$(CC) $(CFLAGS) cscan.c $(LDLIBS) -o cscan

test: cscan
	./tests/smoke.sh

benchmark: cscan
	@if [ -z "$(ROOT)" ]; then echo "Usage: make benchmark ROOT=/path/to/tree"; exit 2; fi
	/usr/bin/time -v ./cscan -j "$(shell nproc)" -t 1MB -o /tmp/cscan-benchmark.txt "$(ROOT)" >/dev/null

clean:
	rm -f cscan /tmp/cscan-benchmark.txt

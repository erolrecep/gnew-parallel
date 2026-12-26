CC ?= clang
CFLAGS ?= -std=c2x -Wall -Wextra -Wpedantic -O3 -Iinclude
SANITIZER_FLAGS ?= -std=c2x -Wall -Wextra -Wpedantic -O1 -g -fsanitize=address,undefined -Iinclude

UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Linux)
    CFLAGS += -D_GNU_SOURCE
    SANITIZER_FLAGS += -D_GNU_SOURCE
    LDFLAGS = -lm -lpthread -ldl
else
    LDFLAGS = -lm -lpthread
endif

CORE_SRCS = src/rcre_impl.c \
            src/sys/fd.c \
            src/sys/spawn.c \
            src/sys/reactor.c \
            src/sys/slots.c \
            src/sys/dispatch.c \
            src/gpu/nvml.c \
            src/stream/template.c \
            src/stream/pipe_splitter.c \
            src/log/joblog.c \
            src/log/audit.c \
            src/cli/args.c

CORE_OBJS = $(CORE_SRCS:.c=.o)
MAIN_OBJ  = src/main.o
BIN       = bin/gnewp
HDRS      = include/gnewp.h include/rcre.h src/sys/engine_int.h tests/test_framework.h tests/runutil.h

.DEFAULT_GOAL := help
.PHONY: help prep all static sync-rcre test test-extra test-examples test-sanitizers fuzz bench clean

prep:
	@chmod +x scripts/prep.sh 2>/dev/null || true
	@bash scripts/prep.sh

all: $(BIN)

static: $(CORE_SRCS) src/main.c $(HDRS)
	@mkdir -p bin
ifeq ($(UNAME_S),Linux)
	$(CC) $(CFLAGS) -static $(CORE_SRCS) src/main.c $(LDFLAGS) -o bin/gnewp-static
	@echo "✅ Built static bin/gnewp-static"
else
	@echo "ℹ️  make static: macOS does not support statically linked libc binaries (skipping)"
endif

sync-rcre:
	@cp ../rcre/dist/rcre_core.h include/rcre.h
	@echo "✅ Synced include/rcre.h from ../rcre/dist/rcre_core.h"

$(BIN): $(CORE_OBJS) $(MAIN_OBJ)
	@mkdir -p bin
	$(CC) $(CFLAGS) $^ $(LDFLAGS) -o $@
	@echo "✅ Built $@"

%.o: %.c $(HDRS)
	$(CC) $(CFLAGS) -c $< -o $@

bin/test_gnewp: tests/test_gnewp.c tests/runutil.h tests/test_framework.h include/gnewp.h $(CORE_OBJS) $(BIN)
	@mkdir -p bin
	$(CC) $(CFLAGS) -Itests tests/test_gnewp.c $(CORE_OBJS) $(LDFLAGS) -o $@

bin/test_gnewp_extra: tests/test_gnewp_extra.c tests/runutil.h tests/test_framework.h include/gnewp.h $(CORE_OBJS) $(BIN)
	@mkdir -p bin
	$(CC) $(CFLAGS) -Itests tests/test_gnewp_extra.c $(CORE_OBJS) $(LDFLAGS) -o $@

test: $(BIN) bin/test_gnewp bin/test_gnewp_extra
	@bin/test_gnewp
	@bin/test_gnewp_extra

test-extra: $(BIN) bin/test_gnewp_extra
	@bin/test_gnewp_extra

test-examples: $(BIN)
	@echo "🔬 Running 5 Scientific Workflow Examples..."
	@for wf in examples/workflows/0*/run.sh; do \
		echo "  -> $$wf"; \
		bash "$$wf" || exit 1; \
	done
	@echo "✅ All 5 Scientific Workflows Passed!"

test-sanitizers:
	@mkdir -p bin
	@echo "🛡️ Building GNew Parallel & Test Suites with AddressSanitizer + UBSan..."
	$(CC) $(SANITIZER_FLAGS) $(CORE_SRCS) src/main.c $(LDFLAGS) -o bin/gnewp_asan
	$(CC) $(SANITIZER_FLAGS) -Itests -DGNEWP_BIN_PATH=\"bin/gnewp_asan\" tests/test_gnewp.c $(CORE_SRCS) $(LDFLAGS) -o bin/test_gnewp_asan
	@bin/test_gnewp_asan
	$(CC) $(SANITIZER_FLAGS) -Itests -DGNEWP_BIN_PATH=\"bin/gnewp_asan\" tests/test_gnewp_extra.c $(CORE_SRCS) $(LDFLAGS) -o bin/test_gnewp_extra_asan
	@bin/test_gnewp_extra_asan
	@echo "🎉 Zero Memory Leaks & Zero Undefined Behavior Detected!"

fuzz:
	@mkdir -p bin
	@echo "🔥 Running 25,000-Iteration Adversarial Template & SIMD Stream Fuzzer (ASan + UBSan)..."
	$(CC) $(SANITIZER_FLAGS) tests/fuzz_parsers.c $(CORE_SRCS) $(LDFLAGS) -o bin/fuzz_parsers_asan
	@bin/fuzz_parsers_asan
	@echo "✅ Adversarial Fuzz Gate Passed!"

bench: $(BIN)
	@bash benchmarks/bench_vs_gnu.sh

clean:
	rm -rf bin src/*.o src/sys/*.o src/gpu/*.o src/stream/*.o src/log/*.o src/cli/*.o
	@echo "🧹 Cleaned build artifacts"

help:
	@echo "=================================================================="
	@echo "  GNew Parallel (gnewp) — C23 + RCRE Task & Stream Engine         "
	@echo "=================================================================="
	@echo "  make prep             Detect OS/Arch/Bitness and prepare build environment"
	@echo "  make all              Build optimized bin/gnewp binary"
	@echo "  make static           Build static bin/gnewp-static binary (Linux)"
	@echo "  make sync-rcre        Sync amalgamated include/rcre.h from ../rcre/dist/rcre_core.h"
	@echo "  make test             Run unit & end-to-end integration tests"
	@echo "  make test-extra       Run the extended edge-case suite only"
	@echo "  make test-examples    Run all 5 scientific workflow examples"
	@echo "  make test-sanitizers  Run full suites under Clang ASan + UBSan"
	@echo "  make fuzz             Run 25k-iteration adversarial parser fuzzer"
	@echo "  make bench            Benchmark bin/gnewp vs Perl GNU Parallel"
	@echo "  make clean            Remove compiled objects and binaries"
	@echo "=================================================================="

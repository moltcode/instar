# The seed only sees the trusted, concatenated Instar compiler sources.
CC ?= cc
SDK := $(firstword $(wildcard /Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk /Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk))
SYSROOT := $(if $(SDK),-isysroot $(SDK))
LIBS := -lpthread $(if $(filter Linux,$(shell uname -s)),-lm -lutil)
WARN := -Wall -Wextra -Werror
CFLAGS ?= -O2
BENCH_PYTHON ?= python3
BENCH_RUNNER := $(if $(filter Linux,$(shell uname -s)),bin/versus-run)
BUILD = $(CC) $(SYSROOT) -std=c11 -I. $(WARN)
TOOL = $(BUILD) -DINSTAR_TOOL
SRC := $(sort $(wildcard compiler/*.ins)) stdlib/prelude.ins
DRIVER_OBJS := bin/driver.o bin/driver_native.o bin/driver_fmt.o bin/driver_pkg.o bin/driver_lsp.o bin/driver_map.o bin/driver_ui.o
VALUE_INCLUDES := $(wildcard value/*.inc stdlib/*.inc)
.DELETE_ON_ERROR:
.PHONY: all selfhost runtime test clean bench bench-gateway bench-libs versus eval-agents

all: bin/instarc value.o runtime
runtime:
	$(MAKE) -C runtime libinstarrt.a
bin:
	mkdir -p bin
bin/compiler.ins: $(SRC) Makefile | bin
	cat $(SRC) > $@
bin/seed: compiler/seed.c | bin
	$(BUILD) -O1 $< -o $@
bin/seed.c: bin/seed bin/compiler.ins
	bin/seed bin/compiler.ins > $@
bin/tool.o: value.c value.h utf8.h $(VALUE_INCLUDES) | bin
	$(TOOL) $(CFLAGS) -c value.c -o $@
bin/driver.o: compiler/driver.c compiler/driver_fmt.h compiler/diagnostic.h compiler/driver_internal.h compiler/driver_source.inc compiler/driver_fix.inc compiler/driver_apply.inc compiler/driver_query.inc compiler/driver_program.inc compiler/driver_js.inc compiler/workspace.h compiler/driver_pkg.h compiler/driver_lsp.h compiler/driver_map.h value.h Makefile | bin
	$(TOOL) $(CFLAGS) -c $< -o $@
bin/driver_map.o: compiler/driver_map.c compiler/driver_map.h compiler/driver_internal.h compiler/diagnostic.h Makefile | bin
	$(TOOL) $(CFLAGS) -c $< -o $@
bin/driver_ui.o: compiler/driver_ui.c compiler/driver_map.h compiler/driver_internal.h Makefile | bin
	$(TOOL) $(CFLAGS) -c $< -o $@
bin/driver_fmt.o: compiler/driver_fmt.c compiler/driver_fmt.h compiler/driver_internal.h Makefile | bin
	$(TOOL) $(CFLAGS) -c $< -o $@
bin/driver_pkg.o: compiler/driver_pkg.c compiler/driver_pkg.h compiler/driver_internal.h Makefile | bin
	$(TOOL) $(CFLAGS) -c $< -o $@
bin/driver_lsp.o: compiler/driver_lsp.c compiler/driver_lsp.h compiler/driver_fmt.h compiler/driver_internal.h compiler/diagnostic.h value.h Makefile | bin
	$(TOOL) $(CFLAGS) -c $< -o $@
bin/driver_native.o: compiler/driver_native.c compiler/driver_native_pkg.inc compiler/driver_pkg.h compiler/driver_internal.h Makefile | bin
	$(TOOL) $(CFLAGS) $(if $(SDK),-DINSTAR_SDK='"$(SDK)"') -c $< -o $@
bin/stage1: bin/seed.c $(DRIVER_OBJS) bin/tool.o
	$(TOOL) -O0 $^ -o $@
bin/stage2.c: bin/stage1 bin/compiler.ins
	bin/stage1 tool bin/compiler.ins > $@
bin/instarc: bin/stage2.c $(DRIVER_OBJS) bin/tool.o entry.h
	$(TOOL) $(CFLAGS) bin/stage2.c $(DRIVER_OBJS) bin/tool.o -o $@
bin/stage3.c: bin/instarc bin/compiler.ins
	bin/instarc tool bin/compiler.ins > $@
selfhost: bin/stage3.c
	cmp bin/stage2.c bin/stage3.c
	@echo "PASS self-hosted compiler reproduced its C output"
value.o: value.c value.h utf8.h runtime/rt.h $(VALUE_INCLUDES)
	$(BUILD) $(CFLAGS) -c $< -o $@
test: all selfhost $(BENCH_RUNNER)
	sh tests/fmt.sh
	./instar test tests/dense_syntax.ins
	sh tests/diagnostics_json.sh
	sh tests/semantic_cli.sh
	sh tests/lsp.sh
	sh tests/manifest.sh
	sh tests/js_target.sh
	sh tests/wave48.sh
	sh tests/wave51.sh
	sh tests/fullstack.sh
	$(MAKE) -C runtime test
	$(MAKE) bin/test-search
	./bin/test-search
	python3 tests/https_fixture.py sh tests/check.sh
	python3 -B tests/pg_mock.py ./instar test tests/pg.ins
	sh tests/native_link.sh
	sh tests/native_ffi.sh
	sh tests/desktop_ui.sh
	sh tests/gpui_core.sh
	sh tests/workspace.sh
	python3 tests/world.py
	./instar check examples/workspace_gateway
	./instar test examples/workspace_gateway
	./instar check libraries
	./instar test libraries
	python3 libraries/apps/bench_libs/scorecard.py --smoke
	python3 tests/agent_eval/run.py --reference --smoke
eval-agents: all
	python3 tests/agent_eval/run.py --reference
bin/test-search: tests/search.c value.o runtime/libinstarrt.a value.h sqlite-cc.sh | bin
	sh sqlite-cc.sh --link $(BUILD) $(CFLAGS) $< value.o runtime/libinstarrt.a $(LIBS) -o $@
bin/bench: tests/bench.c | bin
	$(BUILD) -O2 $< -o $@
bench: all bin/bench
	./bin/bench
	$(MAKE) bench-gateway
bench-gateway: all
	@samples=$$(INSTAR_BENCH_GATEWAY=1 ./instar test examples/workspace_gateway --release) || exit 1; \
	printf '%s\n' "$$samples" | grep -E '^[0-9]+$$' | sort -n | awk '\
	    NR == 500 { p50 = $$1 } NR == 950 { p95 = $$1 } NR == 990 { p99 = $$1 } \
	    END { if (NR != 1000) { print "expected 1000 timings, got", NR; exit 1 } \
	          printf "ETF projects:list (1 row) p50 %.3f ms | p95 %.3f ms | p99 %.3f ms\n", p50/1e6, p95/1e6, p99/1e6 }'
# The same programs in Instar, Python, Go and Rust. ONLY="words life" runs just those.
bin/versus-run: tests/versus/runner.c | bin
	$(BUILD) $(CFLAGS) $< -o $@
bench-libs: all $(BENCH_RUNNER)
	$(BENCH_PYTHON) libraries/apps/bench_libs/scorecard.py
versus: all $(BENCH_RUNNER)
	uv run -q --no-project --python 3.13 --with tiktoken==0.12.0 python tests/versus/versus.py $(ONLY)
clean:
	$(MAKE) -C runtime clean
	rm -f bin/test-search bin/bench bin/bench-program bin/versus-run bin/seed bin/seed.c bin/compiler.ins bin/tool.o $(DRIVER_OBJS) bin/stage1 bin/stage2.c bin/instarc bin/stage3.c
	rm -rf bin/cache-run bin/cache-test bin/cache-ws-* bin/target-* bin/zig-cache bin/zig-local bin/native

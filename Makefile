SCHEME ?= scheme
CC ?= cc
PODMAN ?= podman
CAP ?=
OBJ ?= build/obj
LIBDIRS := src::$(OBJ)/src:tests/lib::$(OBJ)/tests/lib
RUN := $(SCHEME) --libdirs $(LIBDIRS) --program
TEST_ENV ?=
TESTS := $(sort $(wildcard tests/*-test.sps))

SHARED_OBJECT := $(OBJ)/src/process/libchez-process.so
SLOW_ACCESS := $(OBJ)/tests/lib/slow-access.so
C_BENCH := $(OBJ)/bench/c-bench
CFLAGS ?= -O2
# The shared object keeps the name .so on macOS too, which dlopen takes, so
# the loader and a build line naming the file are the same on every system.
# The deployment target makes a call newer than the README's floor fail the
# build rather than the load.
ifeq ($(shell uname -s),Darwin)
SYSTEM := darwin
SHARED := -dynamiclib -mmacosx-version-min=11.0 -Werror=unguarded-availability
else
SYSTEM := linux
SHARED := -fPIC -shared
endif
SHARED_CFLAGS := -std=gnu11 $(SHARED) -fvisibility=hidden -Wall -Wextra -pthread
SANITIZE_CFLAGS := -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined \
  -fno-sanitize-recover=all
# Chez itself is not built with the sanitizers, so their runtimes are
# preloaded; Chez frees its heap only at exit, so leaks are not reported.
SANITIZE_ENV := ASAN_OPTIONS=detect_leaks=0 \
  LD_PRELOAD=$(shell $(CC) -print-file-name=libasan.so):$(shell $(CC) -print-file-name=libubsan.so)

.PHONY: build test sanitize test-alpine bench clean $(TESTS:%=run/%)

# Phony so that Chez, which tracks what each object was built against,
# decides what is stale.
build: $(SHARED_OBJECT) $(SLOW_ACCESS)
	$(CAP) $(SCHEME) -q --script build.ss $(OBJ)

$(SHARED_OBJECT): src/process/shim.c src/process/system-$(SYSTEM).c src/process/system.h
	@mkdir -p $(@D)
	$(CAP) $(CC) $(CFLAGS) $(SHARED_CFLAGS) -o $@ src/process/shim.c src/process/system-$(SYSTEM).c -ldl

$(SLOW_ACCESS): tests/fixtures/slow-access.c
	@mkdir -p $(@D)
	$(CAP) $(CC) -O2 -std=gnu11 $(SHARED) -Wall -o $@ $< -ldl

# One process per test file, so a crash or leaked global state stays inside
# its file.
test: $(TESTS:%=run/%)

$(TESTS:%=run/%): run/%: build
	@$(CAP) env SCHEME=$(SCHEME) $(TEST_ENV) $(RUN) ./$(OBJ)/$(*:.sps=.so)

# A build of its own, so that the ordinary one is never left sanitized.
sanitize:
	@$(MAKE) --no-print-directory test OBJ=build/sanitize CFLAGS="$(SANITIZE_CFLAGS)" \
	  TEST_ENV="$(SANITIZE_ENV)"

# Runs as a user, since root may signal any process, and with a shell of
# root's as the first process, which reaps what the tests leave.
test-alpine:
	$(PODMAN) build -t localhost/chez-process-alpine tests/alpine
	$(PODMAN) run --rm -v $(CURDIR):/source:ro localhost/chez-process-alpine sh -c 'cp -r /source /home/tester/work && \
	  rm -rf /home/tester/work/build && chown -R tester /home/tester/work && cd /home/tester/work && \
	  su tester -c "make build && make -k test"; exit $$?'

$(C_BENCH): bench/bench.c
	@mkdir -p $(@D)
	$(CAP) $(CC) -O2 -std=gnu11 -Wall -o $@ $<

bench: build $(C_BENCH)
	$(CAP) $(RUN) ./$(OBJ)/bench/bench.so $(C_BENCH)

clean:
	rm -rf build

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
# SYSTEM=ios on make's command line builds for iOS.
C_SOURCES = src/process/shim.c src/process/system-$(SYSTEM).c \
  $(if $(filter darwin ios,$(SYSTEM)),src/process/system-apple.c)
SHARED_CFLAGS := -std=gnu11 $(SHARED) -fvisibility=hidden -Wall -Wextra -pthread
SANITIZE_CFLAGS := -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined \
  -fno-sanitize-recover=all
# Chez itself is not built with the sanitizers, so their runtimes are
# preloaded; Chez frees its heap only at exit, so leaks are not reported.
SANITIZE_ENV := ASAN_OPTIONS=detect_leaks=0 \
  LD_PRELOAD=$(shell $(CC) -print-file-name=libasan.so):$(shell $(CC) -print-file-name=libubsan.so)

.PHONY: build test sanitize test-alpine test-ios static test-static bench clean $(TESTS:%=run/%)

# Phony so that Chez, which tracks what each object was built against,
# decides what is stale.
build: $(SHARED_OBJECT) $(SLOW_ACCESS)
	$(CAP) $(SCHEME) -q --script build.ss $(OBJ)

$(SHARED_OBJECT): $(C_SOURCES) src/process/system.h
	@mkdir -p $(@D)
	$(CAP) $(CC) $(CFLAGS) $(SHARED_CFLAGS) -o $@ $(C_SOURCES) -ldl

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

# iOS's source on this Mac, to test how a spawn is refused.
test-ios:
	@$(MAKE) --no-print-directory run/tests/unsupported-test.sps SYSTEM=ios OBJ=build/ios \
	  TEST_ENV=CHEZ_PROCESS_SPAWNS=no

# The shared object's C for a program that links it. CC, AR and CFLAGS name
# another system's compiler.
STATIC := build/static/$(SYSTEM)
STATIC_LIBRARY := $(STATIC)/libchez-process.a

static:
	@rm -rf $(STATIC) && mkdir -p $(STATIC)
	for source in $(C_SOURCES); do \
	  $(CC) $(CFLAGS) -std=gnu11 -fPIC -fvisibility=hidden -Wall -Wextra -pthread \
	    -c -o $(STATIC)/$$(basename $$source .c).o $$source || exit 1; done
	$(AR) rcs $(STATIC_LIBRARY) $(STATIC)/*.o

# A Chez with the archive inside, from the kernel that make install puts
# beside Chez's boot files. The linker drops an archive's unused members and
# hides a program's names from dlsym unless told otherwise.
SCHEME_FOLDER = $(dir $(shell command -v $(SCHEME)))
CHEZ_FOLDER = $(patsubst %/,%,$(dir $(firstword $(wildcard $(SCHEME_FOLDER)main.o $(SCHEME_FOLDER)../lib/csv*/*/main.o))))
ifeq ($(shell uname -s),Darwin)
LINK_WHOLE = -Wl,-force_load,$(1) -liconv -lncurses -lm
else
LINK_WHOLE = -rdynamic -Wl,--whole-archive $(1) -Wl,--no-whole-archive -ltinfo -lm
endif

$(STATIC)/scheme: static
	$(CC) -o $@ $(CHEZ_FOLDER)/main.o $(CHEZ_FOLDER)/libkernel.a $(CHEZ_FOLDER)/liblz4.a $(CHEZ_FOLDER)/libz.a \
	  $(call LINK_WHOLE,$(STATIC_LIBRARY))
	ln -sf $(CHEZ_FOLDER)/petite.boot $(CHEZ_FOLDER)/scheme.boot $(STATIC)

test-static: build $(STATIC)/scheme
	@$(MAKE) --no-print-directory test SCHEME='$(CURDIR)/$(STATIC)/scheme' \
	  TEST_ENV=CHEZ_PROCESS_LINKED=required

$(C_BENCH): bench/bench.c
	@mkdir -p $(@D)
	$(CAP) $(CC) -O2 -std=gnu11 -Wall -o $@ $<

bench: build $(C_BENCH)
	$(CAP) $(RUN) ./$(OBJ)/bench/bench.so $(C_BENCH)

clean:
	rm -rf build

# aligned -- two-host camera frame alignment.
#
#   make            build the library, the binaries and the tests
#   make test       run the unattended test suite
#   make test-camera  build and run the real-camera smoke test (prompts for
#                   camera access; deliberately not part of `make test`)
#   make dist     universal BB + camera_smoke + aligned-light for the second Mac
#   make clean

CC      ?= cc
AR      ?= ar
# Build output goes to the disposable tree (CLAUDE.md T2/T4).
# BUILD_TARGET_PREFIX comes from ~/.zshenv.
BUILD_TARGET_PREFIX ?= /Users/thv/Claude/Projects
BUILD   ?= $(BUILD_TARGET_PREFIX)/_buildoutput/3d-aligned
export BUILD
WARN     = -Wall -Wextra -Werror -Wshadow -Wpointer-arith -Wcast-qual \
           -Wstrict-prototypes -Wmissing-prototypes -Wno-unused-parameter
CPPFLAGS = -Iinclude -Isrc -Iplatform -Iapps -D_POSIX_C_SOURCE=200809L
OPT     ?= -O2 -g
CFLAGS  ?= -std=c99 $(OPT) $(WARN)
LDLIBS   = -lm -lpthread

UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
  # Darwin hides socketpair/getaddrinfo/F_PREALLOCATE behind this when a
  # strict -std=c99 + _POSIX_C_SOURCE combination is in force.
  CPPFLAGS += -D_DARWIN_C_SOURCE
  FRAMEWORKS = -framework Foundation -framework AVFoundation \
               -framework CoreMedia -framework CoreVideo
  HAVE_AVF = 1
endif

LIB_SRC = $(wildcard src/*.c)
LIB_OBJ = $(patsubst src/%.c,$(BUILD)/obj/%.o,$(LIB_SRC))
LIB     = $(BUILD)/libaligned.a

# The AVFoundation shim is Objective-C and is compiled into the binaries, not
# into the library -- the library stays portable C99.
ifdef HAVE_AVF
  PLAT_OBJ = $(BUILD)/obj/source_avf.o
  PLAT_DEF = -DALIGNED_HAVE_AVF=1
  AVF_SRC  = platform/source_avf.m
  # The lamp is AppKit, so it only exists on macOS.
  LIGHT_APP = $(BUILD)/aligned-light
else
  PLAT_OBJ =
  PLAT_DEF =
  AVF_SRC  =
endif

APPS = $(BUILD)/ba $(BUILD)/bb $(BUILD)/aligned-dump $(LIGHT_APP)

TEST_SRC = $(wildcard tests/test_*.c)
TESTS    = $(patsubst tests/%.c,$(BUILD)/%,$(TEST_SRC))

.PHONY: all test test-camera dist clean
all: $(LIB) $(APPS) $(TESTS)

$(BUILD)/obj:
	@mkdir -p $@

$(BUILD)/obj/%.o: src/%.c | $(BUILD)/obj
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@

$(BUILD)/obj/source_avf.o: platform/source_avf.m | $(BUILD)/obj
	$(CC) -std=c99 $(OPT) -Wall -Wextra -Wno-unused-parameter $(CPPFLAGS) \
	      -fobjc-arc -c $< -o $@

$(LIB): $(LIB_OBJ)
	$(AR) rcs $@ $^

$(BUILD)/obj/%.app.o: apps/%.c | $(BUILD)/obj
	$(CC) $(CFLAGS) $(CPPFLAGS) $(PLAT_DEF) -c $< -o $@

$(BUILD)/ba: $(BUILD)/obj/ba.app.o $(BUILD)/obj/appcommon.app.o $(PLAT_OBJ) $(LIB)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS) $(FRAMEWORKS)

$(BUILD)/bb: $(BUILD)/obj/bb.app.o $(BUILD)/obj/appcommon.app.o $(PLAT_OBJ) $(LIB)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS) $(FRAMEWORKS)

$(BUILD)/aligned-dump: $(BUILD)/obj/aligned_dump.app.o $(LIB)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/aligned-light: apps/light.m | $(BUILD)/obj
	$(CC) -std=c99 $(OPT) -Wall -Wextra -Wno-unused-parameter $(CPPFLAGS) \
	      -fobjc-arc -o $@ $< -framework Foundation -framework AppKit

$(BUILD)/test_%: tests/test_%.c $(LIB) tests/harness.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< $(LIB) $(LDLIBS)

test: all
	@fail=0; \
	for t in $(TESTS); do \
	  printf '%-28s ' "$$(basename $$t)"; \
	  if $$t > $(BUILD)/$$(basename $$t).log 2>&1; then \
	    echo "ok"; \
	  else \
	    echo "FAILED"; sed 's/^/    /' $(BUILD)/$$(basename $$t).log; fail=1; \
	  fi; \
	done; \
	printf '%-28s ' "apps_e2e.sh"; \
	if BUILD=$(BUILD) tests/apps_e2e.sh > $(BUILD)/apps_e2e.log 2>&1; then \
	  echo "ok"; \
	else \
	  echo "FAILED"; sed 's/^/    /' $(BUILD)/apps_e2e.log; fail=1; \
	fi; \
	exit $$fail

test-camera: $(BUILD)/camera_smoke
	@echo "This opens the built-in camera and will prompt for access."
	$(BUILD)/camera_smoke

$(BUILD)/camera_smoke: tests/camera_smoke.m platform/source_avf.m platform/source_avf.h $(LIB) | $(BUILD)/obj
	$(CC) -std=c99 $(OPT) -Wall $(CPPFLAGS) -fobjc-arc -o $@ \
	      $< platform/source_avf.m $(LIB) $(LDLIBS) $(FRAMEWORKS)

# --------------------------------------------------------------- dist ----
#
# Self-contained binaries to hand to the other Mac.  Built universal
# (arm64 + x86_64) in a single compiler invocation, so it does not matter
# whether the far machine is Apple Silicon or Intel -- worth the few seconds
# because the failure mode otherwise is a "bad CPU type" error on a laptop you
# have already walked across the room to.
#
# Only BB, the camera smoke test and the aligned-light lamp go here.  MA
# keeps the frames, so the follower is all the far side needs.
#
# All three get an ad-hoc signature with a stable identifier.  The signature buys
# no trust -- it is not notarised -- but a fixed identifier gives macOS's
# privacy database something durable to hang a camera grant on, instead of a
# name that changes with the path it happens to be sitting at.

DIST      = $(BUILD)/dist
UNIVERSAL = -arch arm64 -arch x86_64
# No -g here: debug info would leave .dSYM bundles sitting next to the
# binaries, and the whole point of this directory is that everything in it is
# something you hand to the other machine.
DIST_OPT  = -O2

.PHONY: dist
dist: $(DIST)/bb $(DIST)/camera_smoke $(DIST)/aligned-light
	@echo
	@echo "AirDrop these to the other Mac:"
	@ls -1 $(DIST)/bb $(DIST)/camera_smoke $(DIST)/aligned-light
	@echo
	@lipo -archs $(DIST)/bb | sed 's/^/  bb archs: /'

$(DIST):
	@mkdir -p $@

$(DIST)/bb: apps/bb.c apps/appcommon.c $(LIB_SRC) | $(DIST)
	$(CC) -std=c99 $(DIST_OPT) $(CPPFLAGS) $(PLAT_DEF) $(UNIVERSAL) -fobjc-arc -o $@ \
	      $^ $(AVF_SRC) $(LDLIBS) $(FRAMEWORKS)
	@codesign --force --sign - --identifier org.aligned.bb $@

$(DIST)/aligned-light: apps/light.m | $(DIST)
	$(CC) -std=c99 $(DIST_OPT) $(CPPFLAGS) $(UNIVERSAL) -fobjc-arc -o $@ \
	      $< -framework Foundation -framework AppKit
	@codesign --force --sign - --identifier org.aligned.light $@

$(DIST)/camera_smoke: tests/camera_smoke.m $(LIB_SRC) | $(DIST)
	$(CC) -std=c99 $(DIST_OPT) $(CPPFLAGS) $(UNIVERSAL) -fobjc-arc -o $@ \
	      $^ $(AVF_SRC) $(LDLIBS) $(FRAMEWORKS)
	@codesign --force --sign - --identifier org.aligned.camera_smoke $@

clean:
	rm -rf $(BUILD)

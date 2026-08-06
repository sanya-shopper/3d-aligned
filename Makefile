# aligned -- two-host camera frame alignment.
#
#   make            build the library, the binaries and the tests
#   make test       run the unattended test suite
#   make test-camera  build and run the real-camera smoke test (prompts for
#                   camera access; deliberately not part of `make test`)
#   make clean

CC      ?= cc
AR      ?= ar
BUILD   ?= build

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
else
  PLAT_OBJ =
  PLAT_DEF =
endif

APPS = $(BUILD)/ba $(BUILD)/bb $(BUILD)/aligned-dump

TEST_SRC = $(wildcard tests/test_*.c)
TESTS    = $(patsubst tests/%.c,$(BUILD)/%,$(TEST_SRC))

.PHONY: all test test-camera clean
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

clean:
	rm -rf $(BUILD)

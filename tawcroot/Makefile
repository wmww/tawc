# tawcroot build, for the host (gcc + sanitizers, runs the test suite) or an
# Android ABI (NDK clang; tawcroot/build.sh stages the APK binary).
#
#   make [ABI=host|x86_64|aarch64] [all|tawcroot|tawcroot-testhost|tests|fixtures|clean]
#
# Outputs in build/tawcroot-$(ABI)/:
#   tawcroot           production binary (libtawcroot.so on Android)
#   tawcroot-testhost  prod sources + tests/testhost/src, -DTAWCROOT_TESTHOST
#                      (libtawcroot-testhost.so on Android)
#   tests              cleat runner: prod + test sources, hosted libc
#   programs/          guest fixtures; static ones are per-arch .S
#
# Android ABIs need ANDROID_NDK_HOME; tests need deps/cleat. Both are set
# up by build.sh. Every object class depends on a stamp holding its flags
# (and the link stamp its object list), so flag, toolchain or source-set
# changes rebuild exactly what they affect.

ABI   ?= host
REPO  := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/..)
T     := $(REPO)/tawcroot
TS    := $(T)/tests
PROG  := $(TS)/integration/programs
CLEAT := $(REPO)/deps/cleat
OUT   ?= $(REPO)/build/tawcroot-$(ABI)
OBJ   := $(OUT)/.obj

# BASE: fixed image base. tawcroot is non-PIE so the seccomp filter can
# allowlist its raw-syscall return address (notes/tawcroot/sigsys-handler.md
# "Why non-PIE"). RUN_DIR: where `tests` finds the binaries at run time.
ifeq ($(ABI),host)
  ARCH := $(shell uname -m)
  ifneq ($(ARCH),x86_64)
    $(error ABI=host only supports x86_64 hosts (got $(ARCH)))
  endif
  BASE := 0x10000000
  # Trap-mode UBSan: no runtime, UB is SIGILL. Alignment stays off: the ELF
  # loader and dirent walkers read packed kernel structs. `make UBSAN=`
  # gives an uninstrumented build (perf/run-perf.sh).
  UBSAN ?= -fsanitize=undefined -fsanitize-trap=all -fno-sanitize=alignment
  ARCH_CFLAGS := $(UBSAN)
  READELF := readelf
  PROD_BIN := tawcroot
  TESTHOST_BIN := tawcroot-testhost
  RUN_DIR := $(OUT)
  TESTS_SAN := -fsanitize=address,undefined -fno-sanitize-recover=all
  # gcc-only flag, hence host-only.
  TESTS_ARCH_CFLAGS := -fno-tree-loop-distribute-patterns
  # Per checkout, so parallel worktrees never share fixed test paths. Short:
  # AF_UNIX tests need sun_path headroom.
  TEST_TMPDIR := /tmp/tawcroot-test-$(shell printf %s '$(REPO)' | sha1sum | cut -c1-8)
else
  ARCH := $(ABI)
  ifeq ($(ABI),x86_64)
    BASE := 0x40000000
  else ifeq ($(ABI),aarch64)
    BASE := 0x2000000000
    # Inline LDAXR/STLXR CAS; outline atomics live in compiler-rt, which
    # -nostdlib does not link.
    ARCH_CFLAGS := -mno-outline-atomics
  else
    $(error unknown ABI '$(ABI)' (host, x86_64 or aarch64))
  endif
  NDK_BIN ?= $(ANDROID_NDK_HOME)/toolchains/llvm/prebuilt/linux-x86_64/bin
  CC := $(NDK_BIN)/$(ABI)-linux-android29-clang
  READELF := $(NDK_BIN)/llvm-readelf
  STRIP := $(NDK_BIN)/llvm-strip
  ARCH_LDFLAGS := -Wl,-z,max-page-size=16384
  PROD_BIN := libtawcroot.so
  TESTHOST_BIN := libtawcroot-testhost.so
  # Matches scripts/lib/tawc-scratch.sh; test.sh --device pushes here.
  RUN_DIR := /data/local/tmp/tawc-dev
  TEST_TMPDIR := $(RUN_DIR)/tt-rootless
endif

# --- flags ---

# Freestanding and libc-free: we provide _start and issue every syscall
# through the raw stub. No stack protector (no canary runtime). The frame
# cap is the SIGSYS handler stack budget, see include/stack_budget.h.
# EXTRA_CFLAGS: optional hook, e.g. -DTAWCROOT_TRACE=1.
TAWC_CFLAGS := -O2 -fno-strict-aliasing -fno-stack-protector -fvisibility=hidden \
    -fno-exceptions -fno-asynchronous-unwind-tables -ffreestanding \
    -Wall -Wextra -Werror -Wframe-larger-than=1024 -D_GNU_SOURCE -I$(T)/include \
    $(ARCH_CFLAGS) $(EXTRA_CFLAGS)
TAWC_LDFLAGS := -static -nostdlib -nostartfiles -Wl,--build-id=none \
    -Wl,-z,noexecstack -Wl,-z,relro $(ARCH_LDFLAGS) -Wl,--image-base=$(BASE)
# Test drivers run on the process's own stack and may use big frames.
TESTHOST_CFLAGS := $(TAWC_CFLAGS) -DTAWCROOT_TESTHOST=1 -I$(TS)/testhost/include \
    -Wno-frame-larger-than

# --- sources ---

# Prod link order decides the shipped bytes (reproducible builds), so it is
# pinned here; files not listed are appended in sorted order.
PROD_ORDER := main io strings filter filter_build handler dispatch rescue path \
    path_scratch path_walk \
    proc_shadow identity syscalls_fs syscalls_fs_legacy syscalls_link \
    syscalls_stat syscalls_xattr syscalls_fd linkstore dirent_filter \
    syscalls_control chroot shm signal_shadow sigalt syscalls_socket rtnl_emu \
    usercopy loader_elf loader_map loader_stack loader_io_prod loader_exec \
    proctitle exec_state exec_handler syscalls_exec supervisor
SRC_C   := $(sort $(wildcard $(T)/src/*.c))
PROD_C  := $(filter $(SRC_C),$(PROD_ORDER:%=$(T)/src/%.c)) \
           $(filter-out $(PROD_ORDER:%=$(T)/src/%.c),$(SRC_C))
ARCH_S  := $(T)/src/arch/$(ARCH)_stub.S $(T)/src/arch/$(ARCH)_loader_jump.S
TESTHOST_C := $(sort $(wildcard $(TS)/testhost/src/*.c))
CLEAT_C := $(sort $(wildcard $(CLEAT)/stc/src/*.c $(CLEAT)/src/*.c))
# Test cases: every .c directly in these dirs. The tests binary links the
# whole prod tree with the raw-syscall stub swapped for the hosted shim; of
# the asm only the loader trampoline (no _start, no globals) is safe.
TEST_C  := $(sort $(wildcard $(addprefix $(TS)/,$(addsuffix /*.c,unit hosted handler integration))))
TESTS_SRC := $(CLEAT_C) $(PROD_C) $(TEST_C) $(T)/src/arch/$(ARCH)_loader_jump.S

# Fixtures: static_<name>.c is freestanding C (programs/fixture.h),
# static_<name>_$(ARCH).S hand asm, any other <name>.c a dynamic one.
FIXTURES := $(sort $(patsubst $(PROG)/%_$(ARCH).S,%,$(wildcard $(PROG)/*_$(ARCH).S)) \
                   $(patsubst $(PROG)/%.c,%,$(wildcard $(PROG)/*.c)))
FIX_FLAGS_dynamic_big_stack := -fstack-clash-protection
FIX_C_FLAGS := -static -nostdlib -ffreestanding -fno-builtin -fno-stack-protector \
    -fno-asynchronous-unwind-tables -fno-pie -O2 -Wall -Wextra -Werror

# --- test runner flags ---

FIX_DEFINES := $(foreach n,$(FIXTURES),-DTAWCROOT_$(shell echo $(n) | tr a-z A-Z)_BIN=\"$(RUN_DIR)/programs/$(n)\")
# C23 for cleat (nullptr, [[maybe_unused]]); warnings as in cleat's meson.build.
TESTS_CFLAGS := -std=c23 -O2 -fno-strict-aliasing -D_GNU_SOURCE \
    $(TESTS_SAN) $(TESTS_ARCH_CFLAGS) \
    -Wno-missing-braces -Wno-unused-function -Wno-format-zero-length \
    -Wno-error=unused-variable -Wno-error=unused-parameter \
    -Wno-error=unused-function -Wno-error=unused-but-set-variable \
    -Wno-error=format-zero-length -Werror=implicit-function-declaration \
    -Werror=return-type -Werror=incompatible-pointer-types \
    -I$(CLEAT)/include -I$(CLEAT)/include/cleat -I$(CLEAT)/stc/include \
    -I$(T)/include -ffile-prefix-map=$(REPO)/= \
    -DTAWCROOT_TESTHOST_BIN=\"$(RUN_DIR)/tawcroot-testhost\" \
    -DTAWCROOT_PROD_BIN=\"$(RUN_DIR)/tawcroot\" \
    -DTAWCROOT_ANDROID_FILTER_WRAP=\"$(RUN_DIR)/programs/wrap\" \
    -DTAWCROOT_TEST_TMPDIR=\"$(TEST_TMPDIR)\" \
    $(FIX_DEFINES)
TESTS_LDFLAGS := $(TESTS_SAN) -lm -pthread

# --- objects and stamps ---

obj = $(patsubst $(REPO)/%,$(OBJ)/$(1)/%.o,$(2))
PROD_OBJS     := $(call obj,prod,$(PROD_C) $(ARCH_S))
TESTHOST_OBJS := $(call obj,testhost,$(PROD_C) $(TESTHOST_C) $(ARCH_S))
TESTS_OBJS    := $(call obj,tests,$(TESTS_SRC))

# $(call stamp,NAME,VALUE...): $(OBJ)/NAME.stamp, rewritten only when the
# value changes. (Two substs = string inequality.)
$(shell mkdir -p $(OBJ))
stamp_val = $(strip $(2) $(3))
stamp = $(if $(subst $(stamp_val),,$(file <$(OBJ)/$(1).stamp))$(subst $(file <$(OBJ)/$(1).stamp),,$(stamp_val)),$(file >$(OBJ)/$(1).stamp,$(stamp_val)))$(OBJ)/$(1).stamp

PROD_CC_STAMP     := $(call stamp,prod-cc,$(CC) $(TAWC_CFLAGS))
TESTHOST_CC_STAMP := $(call stamp,testhost-cc,$(CC) $(TESTHOST_CFLAGS))
TESTS_CC_STAMP    := $(call stamp,tests-cc,$(CC) $(TESTS_CFLAGS))
PROD_LD_STAMP     := $(call stamp,prod-ld,$(TAWC_LDFLAGS) $(STRIP),$(PROD_OBJS))
TESTHOST_LD_STAMP := $(call stamp,testhost-ld,$(TAWC_LDFLAGS) $(STRIP),$(TESTHOST_OBJS))
TESTS_LD_STAMP    := $(call stamp,tests-ld,$(TESTS_LDFLAGS),$(TESTS_OBJS))
FIX_STAMP         := $(call stamp,fixtures,$(CC) $(FIX_FLAGS_dynamic_big_stack) $(FIX_C_FLAGS))

ifeq ($(ABI),host)
# test.sh wipes this dir around each run.
$(file >$(OUT)/test-tmpdir,$(TEST_TMPDIR))
endif

# --- targets ---

.DELETE_ON_ERROR:
.PHONY: all tawcroot tawcroot-testhost tests fixtures clean
all: tawcroot tawcroot-testhost tests fixtures
tawcroot: $(OUT)/$(PROD_BIN)
tawcroot-testhost: $(OUT)/$(TESTHOST_BIN)
tests: $(OUT)/tests
fixtures: $(addprefix $(OUT)/programs/,$(FIXTURES) wrap)
clean:
	rm -rf $(OUT)

# Strip (Android), then check the binary is a static ET_EXEC (no PT_INTERP)
# whose entry is just above BASE.
define link_tawc
$(CC) $(TAWC_LDFLAGS) -Wl,-soname,$(@F) $(filter %.o,$^) -o $@
$(if $(STRIP),$(STRIP) $@)
@t=$$($(READELF) -h $@ | awk '/Type:/ {print $$2}'); \
e=$$($(READELF) -h $@ | awk '/Entry/ {print $$4}'); \
if [ "$$t" != EXEC ] || $(READELF) -l $@ | grep -q INTERP \
   || [ $$((e - $(BASE))) -lt 0 ] || [ $$((e - $(BASE))) -gt 1048576 ]; then \
    echo "$@: type=$$t entry=$$e, want static EXEC just above $(BASE)" >&2; exit 1; \
fi
endef

$(OUT)/$(PROD_BIN): $(PROD_OBJS) $(PROD_LD_STAMP)
	$(link_tawc)

$(OUT)/$(TESTHOST_BIN): $(TESTHOST_OBJS) $(TESTHOST_LD_STAMP)
	$(link_tawc)

$(OUT)/tests: $(TESTS_OBJS) $(TESTS_LD_STAMP)
	$(CC) $(filter %.o,$^) $(TESTS_LDFLAGS) -o $@

$(OBJ)/prod/%.o: $(REPO)/% $(PROD_CC_STAMP)
	@mkdir -p $(@D)
	$(CC) $(TAWC_CFLAGS) -MMD -MP -c $< -o $@

$(OBJ)/testhost/%.o: $(REPO)/% $(TESTHOST_CC_STAMP)
	@mkdir -p $(@D)
	$(CC) $(TESTHOST_CFLAGS) -MMD -MP -c $< -o $@

$(OBJ)/tests/%.c.o: $(REPO)/%.c $(TESTS_CC_STAMP)
	@mkdir -p $(@D)
	$(CC) $(TESTS_CFLAGS) -MMD -MP -c $< -o $@

$(OBJ)/tests/%.S.o: $(REPO)/%.S $(TESTS_CC_STAMP)
	@mkdir -p $(@D)
	$(CC) -c $< -o $@

# Named after the source, and included only for sources that exist, so a
# fixture moving between .S and .c never trips over a stale dep file.
FIX_DEP = -MMD -MP -MF $(OBJ)/programs/$(<F).d

$(OUT)/programs/static_%: $(PROG)/static_%.c $(FIX_STAMP)
	@mkdir -p $(@D) $(OBJ)/programs
	$(CC) $(FIX_C_FLAGS) -Wl,--build-id=none $(FIX_DEP) $< -o $@

$(OUT)/programs/%: $(PROG)/%_$(ARCH).S $(FIX_STAMP)
	@mkdir -p $(@D) $(OBJ)/programs
	$(CC) -static -nostdlib -O2 -Wl,--build-id=none $(FIX_DEP) $< -o $@

$(OUT)/programs/%: $(PROG)/%.c $(FIX_STAMP)
	@mkdir -p $(@D) $(OBJ)/programs
	$(CC) -O2 $(FIX_FLAGS_$*) -Wl,--build-id=none $(FIX_DEP) $< -o $@

# Installs an Android-untrusted_app-shape seccomp filter, then execs argv.
$(OUT)/programs/wrap: $(TS)/handler/androidfilter/wrap.c $(FIX_STAMP)
	@mkdir -p $(@D) $(OBJ)/programs
	$(CC) -O2 -Wall -Wextra -Werror -Wl,--build-id=none $(FIX_DEP) $< -o $@

-include $(PROD_OBJS:.o=.d) $(TESTHOST_OBJS:.o=.d) $(TESTS_OBJS:.o=.d) \
         $(patsubst $(PROG)/%,$(OBJ)/programs/%.d,$(wildcard $(PROG)/*_$(ARCH).S $(PROG)/*.c)) \
         $(OBJ)/programs/wrap.c.d

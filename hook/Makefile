OS := $(shell uname -s)
MACHINE := $(shell uname -m)
OUT := build
GO ?= go
CPPFLAGS += -Iinclude -Isrc
CFLAGS += -std=c11 -O3 -fPIC -fvisibility=hidden -Wall -Wextra -Werror
PROBES := $(addprefix $(OUT)/,abi_check io_probe bench_probe)
SOURCES := $(wildcard src/*.c)
.DELETE_ON_ERROR:
.PHONY: all probes clean stage-embed test-batch
all:

ifeq ($(OS),Darwin)
override CC := /usr/bin/clang
CPPFLAGS += -D_DARWIN_C_SOURCE
LINKER := -fuse-ld=/usr/bin/ld
EXT := dylib
GOOS := darwin
ARCHS := $(if $(filter arm64,$(MACHINE)),arm64 arm64e,x86_64)
LIB := libovnfs_hook.dylib
PROBE_RPATH := @loader_path
# The new FTS ABI is a separate set of loader symbols, absent before macOS 27.
# Test the selected SDK *and deployment target* (including SDKROOT/CFLAGS)
# rather than assuming that the build host and deployment OS are identical.
NFTS := $(shell printf '%s\n' '\#include <Availability.h>' '\#if __has_include(<fts_new.h>) && __MAC_OS_X_VERSION_MIN_REQUIRED >= 270000' yes '\#endif' | $(CC) $(CPPFLAGS) $(CFLAGS) -E -P -x c -)
ifneq ($(filter yes,$(NFTS)),)
CPPFLAGS += -DOVNFS_HAVE_NFTS=1
NFTS_OBJ := hook_nfts.o
endif

define slice
OBJS_$(1) := $$(patsubst src/%.c,$$(OUT)/$(1)/%.o,$$(SOURCES)) $$(addprefix $$(OUT)/$(1)/,$$(NFTS_OBJ))
$$(OUT)/$(1)/%.o: src/%.c
	@mkdir -p $$(@D)
	$$(CC) $$(CPPFLAGS) $$(CFLAGS) -arch $(1) -MMD -MP -c $$< -o $$@
$$(OUT)/$(1)/hook_nfts.o: src/hook_fts.c
	@mkdir -p $$(@D)
	$$(CC) $$(CPPFLAGS) $$(CFLAGS) -arch $(1) -DWANT_FTS_NEW=1 -DOVNFS_NFTS=1 -MMD -MP -c $$< -o $$@
$$(OUT)/$(1)/$$(LIB): $$(OBJS_$(1))
	$$(CC) $$(LINKER) -arch $(1) -dynamiclib -install_name @rpath/$$(LIB) -Wl,-dead_strip $$(LDFLAGS) -o $$@ $$^
-include $$(OBJS_$(1):.o=.d)
endef
$(foreach arch,$(ARCHS),$(eval $(call slice,$(arch))))

$(OUT)/$(LIB): $(foreach arch,$(ARCHS),$(OUT)/$(arch)/$(LIB))
	/usr/bin/lipo -create $^ -output $@
	@set -e; for arch in $(ARCHS); do /usr/bin/lipo $@ -verify_arch $$arch; done
	/usr/bin/codesign -f -s - --timestamp=none $@
	/usr/bin/codesign --verify --strict $@
	@set -e; for arch in $(ARCHS); do \
		deps=$$(/usr/bin/otool -arch $$arch -L $@) && \
		printf '%s\n' "$$deps" | awk 'NR > 1 {if ($$1 == "/usr/lib/libSystem.B.dylib") seen++; else if ($$1 != "@rpath/$(LIB)") {print "unexpected dependency: " $$1; bad=1}} END {exit bad || seen != 1}' || exit 1; \
	done
else ifeq ($(OS),Linux)
CPPFLAGS += -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64
# Preloaded at process start; avoid a dynamic TLS resolver dependency on ld.so.
CFLAGS += -ftls-model=initial-exec
EXT := so
GOOS := linux
LIB := libovnfs_hook.so
PROBE_RPATH := $$ORIGIN
OBJECTS := $(patsubst src/%.c,$(OUT)/linux/%.o,$(SOURCES))
$(OUT)/linux/%.o: src/%.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@
$(OUT)/$(LIB): $(OBJECTS) libovnfs_hook.map
	$(CC) -shared -Wl,-soname,$(LIB) -Wl,--version-script=libovnfs_hook.map -Wl,--no-undefined -Wl,--as-needed $(LDFLAGS) -o $@ $(OBJECTS) -ldl -pthread
	@deps=$$(readelf -d $@) && printf '%s\n' "$$deps" | awk '/\(NEEDED\)/ {if ($$NF == "[libc.so.6]") seen++; else if ($$NF != "[libpthread.so.0]" && $$NF != "[libdl.so.2]") {print "unexpected dependency: " $$NF; bad=1}} END {exit bad || seen != 1}'
-include $(OBJECTS:.o=.d)
else
$(error unsupported OS $(OS))
endif

all: $(OUT)/$(LIB)
probes: $(PROBES) $(OUT)/batch_probe
$(OUT)/batch_probe: $(OUT)/probes/batch_probe.o $(OUT)/$(LIB)
	$(CC) $(LINKER) $(LDFLAGS) -o $@ $< -L$(OUT) -lovnfs_hook -Wl,-rpath,'$(PROBE_RPATH)' -pthread
test-batch: $(OUT)/batch_probe
ifeq ($(OVNFS_HOOK_BIN),)
	cd .. && CGO_ENABLED=0 $(GO) build -o '$(abspath $(OUT)/batch-daemon)' .
endif
	sh tests/run_batch.sh '$(abspath $(OUT)/batch_probe)' '$(abspath $(OUT)/$(LIB))' '$(or $(OVNFS_HOOK_BIN),$(abspath $(OUT)/batch-daemon))'
$(PROBES): $(OUT)/%: $(OUT)/probes/%.o
	$(CC) $(LINKER) $(LDFLAGS) -o $@ $< -pthread $(if $(filter Linux,$(OS)),-ldl)
$(OUT)/probes/%.o: tests/%.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@
-include $(patsubst $(OUT)/%,$(OUT)/probes/%.d,$(PROBES)) $(OUT)/probes/batch_probe.d

GOARCH := $(if $(filter arm64 aarch64,$(MACHINE)),arm64,$(if $(filter x86_64,$(MACHINE)),amd64))
stage-embed: $(OUT)/$(LIB)
	@test -n "$(GOARCH)"
	install -m 755 $< ../internal/hooklib/libovnfs_hook_$(GOOS)_$(GOARCH).$(EXT)

clean:
	rm -rf $(OUT)

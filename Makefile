GO ?= go
HOOK_EXT := $(if $(filter Darwin,$(shell uname -s)),dylib,so)
HOOK_LIB := libovnfs_hook.$(HOOK_EXT)

.PHONY: build hook build-embed test test-hook bench-hook clean

build: hook
	mkdir -p bin
	CGO_ENABLED=0 $(GO) build -o bin/ovnfs .
	cp hook/build/$(HOOK_LIB) bin/.$(HOOK_LIB).tmp && mv -f bin/.$(HOOK_LIB).tmp bin/$(HOOK_LIB)
	cp hook/build/bench_probe bin/ovnfs-bench-probe.tmp && mv -f bin/ovnfs-bench-probe.tmp bin/ovnfs-bench-probe

hook:
	$(MAKE) -C hook all probes

build-embed:
	$(MAKE) -C hook stage-embed
	mkdir -p bin
	CGO_ENABLED=0 $(GO) build -tags embed_hook -o bin/ovnfs .

test:
	$(GO) test -race ./...

test-hook: build
	OVNFS_HOOK_BIN="$(CURDIR)/bin/ovnfs" OVNFS_HOOK_LIB="$(CURDIR)/hook/build/$(HOOK_LIB)" OVNFS_HOOK_PROBES="$(CURDIR)/hook/build" $(GO) test -tags hooktest -race -v ./shmfs/... .

bench-hook: build
	bin/ovnfs bench --compare --suite full

clean:
	$(MAKE) -C hook clean
	rm -f bin/ovnfs bin/ovnfs-bench-probe bin/libovnfs_hook.so bin/libovnfs_hook.dylib internal/hooklib/libovnfs_hook_*.so internal/hooklib/libovnfs_hook_*.dylib

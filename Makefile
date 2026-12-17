# NOSaic — top-level build entry point.
#
# The gate this file exists to satisfy: a fresh clone on a machine with only
# Docker and make must pass `make check`. Every target therefore runs inside
# the pinned builder container by default. Set NATIVE=1 to use host tools
# instead, which is faster for local iteration but is not what CI does.

include builder/images.env

# Host-specific overrides (docker network, proxies, apt flags). Git-ignored:
# a local quirk must never become everyone's default.
-include local.mk

export

SHELL      := /bin/bash

# Resource limits.
#
# A toolchain build will otherwise take the whole machine: GCC's memory use
# scales with -j, and on Docker's vfs storage driver the I/O multiplies too.
# On a 6-core box, -j6 drove load average past 70 and exhausted memory. These
# defaults are deliberately conservative -- a build that makes the machine
# unusable is a broken build, however fast it would have been.
#
# Raise them in local.mk on a machine with headroom.
NPROC      := $(shell nproc 2>/dev/null || echo 2)
MEM_TOTAL  := $(shell free -m 2>/dev/null | awk '/^Mem:/{print $$2}' || echo 4096)
CPUS       ?= $(shell v=$$(( $(NPROC) / 3 )); [ $$v -lt 1 ] && v=1; echo $$v)
MEMORY     ?= $(shell v=$$(( $(MEM_TOTAL) / 3 )); [ $$v -lt 2048 ] && v=2048; echo $${v}m)
JOBS       ?= $(CPUS)
REPO_ROOT  := $(shell pwd)
OUT        := $(REPO_ROOT)/out
VERSION    := $(shell cat VERSION 2>/dev/null || echo 0.0.0-dev)
COMMIT     := $(shell git rev-parse --short HEAD 2>/dev/null || echo unknown)
LDFLAGS    := -X github.com/salvaged-silicon/nosaic-switch/internal/version.Version=$(VERSION) \
              -X github.com/salvaged-silicon/nosaic-switch/internal/version.Commit=$(COMMIT)

# Run a command in the builder container, or on the host when NATIVE=1.
ifeq ($(NATIVE),1)
  RUN :=
else
  # -t allocates a TTY, which is wanted for readable build output and is wrong
  # for anything whose output is captured: a TTY turns every newline into CRLF,
  # so a captured package list yields names with a trailing carriage return and
  # the build looks for recipes/linux\r/recipe.yml. RUN_CAPTURE has no TTY.
  RUN := docker run --rm -t $(if $(DOCKER_NETWORK),--network $(DOCKER_NETWORK),) \
           --cpus=$(CPUS) --memory=$(MEMORY) \
           -e JOBS=$(JOBS) \
           -v $(REPO_ROOT):/src -w /src \
           -v nosaic-gocache:/root/.cache/go-build \
           -v nosaic-gomod:/root/go/pkg/mod \
           -e HOME=/root \
           $(BUILDER_IMAGE)
endif

# Same as RUN but without a TTY, for commands whose output is read by make.
RUN_CAPTURE = $(subst --rm -t,--rm,$(RUN))

# Same as RUN but with stdin attached, for the interactive VM. Without -i the
# console is read-only and you cannot log in.
RUN_TTY = $(subst --rm -t,--rm -it,$(RUN))

.DEFAULT_GOAL := help

## help: list targets
help:
	@echo "NOSaic $(VERSION) ($(COMMIT))"
	@echo
	@sed -n 's/^## //p' $(MAKEFILE_LIST) | awk -F': ' '{printf "  %-14s %s\n", $$1, $$2}'
	@echo
	@echo "  NATIVE=1 <target>   use host tools instead of the builder container"
	@echo
	@echo "resource limits (override in local.mk):"
	@echo "  CPUS=$(CPUS)  MEMORY=$(MEMORY)  JOBS=$(JOBS)   (host: $(NPROC) cores, $(MEM_TOTAL)m)"

## builder: build the pinned build container
# How the container is built. Overridable so CI can add a shared layer cache
# without this target having to know anything about CI.
#
# The default is a plain build, which is right locally: the image is built once
# and reused, and a developer does not want their laptop talking to a cache
# service. In CI the same target runs three times in three jobs, and every one
# of those was a fresh apt-get from Ubuntu's mirrors -- eight minutes each, and
# each one a chance to fail on a network that has already failed once
# ("Failed to fetch ... Connection failed", a whole run lost to it). With a
# layer cache the apt step is fetched once and reused, so the common case does
# not touch the network at all.
BUILDER_BUILD ?= docker build

builder:
	$(BUILDER_BUILD) $(if $(DOCKER_NETWORK),--network=$(DOCKER_NETWORK),) \
	  --build-arg APT_FORCE_IPV4=$(if $(APT_FORCE_IPV4),$(APT_FORCE_IPV4),false) \
	  --build-arg UBUNTU_REF=$(UBUNTU_REF) \
	  --build-arg GO_VERSION=$(GO_VERSION) \
	  --build-arg GO_SHA256=$(GO_SHA256) \
	  --build-arg BUF_VERSION=$(BUF_VERSION) \
	  --build-arg BUF_SHA256=$(BUF_SHA256) \
	  --build-arg PROTOC_GEN_GO_VERSION=$(PROTOC_GEN_GO_VERSION) \
	  --build-arg PROTOC_GEN_CONNECT_GO_VERSION=$(PROTOC_GEN_CONNECT_GO_VERSION) \
	  -t $(BUILDER_IMAGE) -f builder/Dockerfile.build builder/

# Targets that run in the container need it to exist first.
ifeq ($(NATIVE),1)
  BUILDER_DEP :=
else
  BUILDER_DEP := builder-if-missing
endif

builder-if-missing:
	@docker image inspect $(BUILDER_IMAGE) >/dev/null 2>&1 || $(MAKE) builder

## check: validate the repo against the design invariants
check: $(BUILDER_DEP) fmt-check proto-check vet test
	@$(RUN) go run ./cmd/nosaic check

# Verify the active buf / protoc plugin versions match builder/images.env so
# NATIVE=1 host runs (and stale local builder containers) cannot silently
# diverge from CI's pinned toolchain.
proto-tools-check: $(BUILDER_DEP)
	@$(RUN) sh -eu -c ' \
	  got_buf=$$(buf --version); \
	  [ "$$got_buf" = "$(BUF_VERSION)" ] || { echo "buf version mismatch: got $$got_buf, want $(BUF_VERSION) (see builder/images.env; omit NATIVE=1 or rebuild builder)"; exit 1; }; \
	  got_go=$$(protoc-gen-go --version | awk "{print \$$2}"); \
	  [ "$$got_go" = "$(PROTOC_GEN_GO_VERSION)" ] || { echo "protoc-gen-go version mismatch: got $$got_go, want $(PROTOC_GEN_GO_VERSION) (see builder/images.env; omit NATIVE=1 or rebuild builder)"; exit 1; }; \
	  got_conn=$$(protoc-gen-connect-go --version); \
	  want_conn=$(patsubst v%,%,$(PROTOC_GEN_CONNECT_GO_VERSION)); \
	  [ "$$got_conn" = "$$want_conn" ] || { echo "protoc-gen-connect-go version mismatch: got $$got_conn, want $$want_conn (see builder/images.env; omit NATIVE=1 or rebuild builder)"; exit 1; }'

## proto: lint and regenerate protobuf + Connect-RPC stubs from proto/
proto: $(BUILDER_DEP) proto-tools-check
	@mkdir -p internal/mgmtapi/mgmtv1
	@$(RUN) sh -eu -c ' \
	  buf lint proto; \
	  find internal/mgmtapi/mgmtv1 -type f \( -name "*.pb.go" -o -name "*.connect.go" \) -delete; \
	  buf generate proto --template proto/buf.gen.yaml; \
	  chown -R $(shell id -u):$(shell id -g) internal/mgmtapi/mgmtv1'

proto-check: $(BUILDER_DEP) proto-tools-check
	@$(RUN) sh -eu -c ' \
	  buf lint proto; \
	  tmp=$$(mktemp -d); \
	  trap "rm -rf \"$$tmp\"" EXIT; \
	  buf generate proto --template proto/buf.gen.yaml -o "$$tmp"; \
	  diff -ruN -x README.md internal/mgmtapi/mgmtv1 "$$tmp/internal/mgmtapi/mgmtv1" \
	    || { echo "proto stubs are out of date — run: make proto"; exit 1; }'

## test: run unit tests
test: $(BUILDER_DEP) datapath-test
	@$(RUN) go test ./...

# The fm6000 datapath has host-side tests, and unlike every other datapath in
# this tree it needs no vendor SDK to build -- so there is nothing stopping
# them running everywhere the Go tests do. They check the things that are
# cheap on a workstation and expensive on a switch that leaves the PCI bus
# when it disagrees with you.
datapath-test: $(BUILDER_DEP)
	@$(RUN) make -C datapath/fm6000 test

## vet: static analysis
vet: $(BUILDER_DEP)
	@$(RUN) go vet ./...

## fmt: format the Go source
fmt: $(BUILDER_DEP)
	@$(RUN) gofmt -w -s cmd internal

fmt-check: $(BUILDER_DEP)
	@out=$$($(RUN) gofmt -l -s cmd internal); \
	if [ -n "$$out" ]; then echo "not gofmt-clean:"; echo "$$out"; exit 1; fi

## nosaic: build the CLI for this host
nosaic: $(BUILDER_DEP)
	@mkdir -p $(OUT)
	@$(RUN) go build -buildvcs=false -ldflags "$(LDFLAGS)" -o out/nosaic ./cmd/nosaic
	@echo "built $(OUT)/nosaic"

# --- toolchains (M1) -------------------------------------------------------
# ARCHES is derived from arch/, not listed here: a new architecture is a
# directory, the same way a new board is.
# Directories that actually define an architecture. A plain wildcard also
# matches arch/README.md, which then appears in every usage message as though
# it were a target you could build.
ARCHES := $(notdir $(patsubst %/,%,$(dir $(wildcard arch/*/arch.yml))))

## toolchains: build every architecture's toolchain
toolchains: $(addprefix toolchain-,$(ARCHES))

## toolchain: build one toolchain, e.g. make toolchain ARCH=x86_64
toolchain: $(BUILDER_DEP)
	@test -n "$(ARCH)" || { echo "usage: make toolchain ARCH=<one of: $(ARCHES)>"; exit 2; }
	@$(RUN) bootstrap/build.sh build $(ARCH)

toolchain-%: $(BUILDER_DEP)
	@$(RUN) bootstrap/build.sh build $*

## toolchain-seed: regenerate a defconfig from the upstream sample
toolchain-seed: $(BUILDER_DEP)
	@test -n "$(ARCH)" || { echo "usage: make toolchain-seed ARCH=<one of: $(ARCHES)>"; exit 2; }
	@$(RUN) bootstrap/build.sh seed $(ARCH)

## toolchain-test: prove a toolchain produces binaries that run
toolchain-test: $(BUILDER_DEP)
	@test -n "$(ARCH)" || { echo "usage: make toolchain-test ARCH=<one of: $(ARCHES)>"; exit 2; }
	@$(RUN) bootstrap/build.sh test $(ARCH)

toolchains-test: $(addprefix toolchain-test-,$(ARCHES))
toolchain-test-%: $(BUILDER_DEP)
	@$(RUN) bootstrap/build.sh test $*

# --- packages (M2) ---------------------------------------------------------
RECIPES := $(notdir $(patsubst %/,%,$(dir $(wildcard recipes/*/recipe.yml))))

## pkg: build one package, e.g. make pkg PKG=zlib ARCH=x86_64
pkg: $(BUILDER_DEP)
	@test -n "$(PKG)"  || { echo "usage: make pkg PKG=<one of: $(RECIPES)> ARCH=<arch>"; exit 2; }
	@test -n "$(ARCH)" || { echo "usage: make pkg PKG=$(PKG) ARCH=<one of: $(ARCHES)>"; exit 2; }
	@$(RUN) go run -ldflags "$(LDFLAGS)" ./cmd/nosaic pkg build $(PKG) --arch $(ARCH) --jobs $(JOBS)

## packages: build recipes in dependency order (PROFILE=minimal to narrow)
# Order comes from the resolver, not from the directory listing. Alphabetical
# order is wrong the moment one package needs another: it would attempt systemd
# before libcap and s6 before skalibs.
packages: $(BUILDER_DEP)
	@test -n "$(ARCH)" || { echo "usage: make packages ARCH=<one of: $(ARCHES)>"; exit 2; }
	@for p in $$($(RUN_CAPTURE) go run ./cmd/nosaic pkg order $(if $(PROFILE),--profile $(PROFILE),)); do \
	   $(RUN) go run -ldflags "$(LDFLAGS)" ./cmd/nosaic pkg build $$p --arch $(ARCH) --jobs $(JOBS) || exit 1; \
	 done

## kernel-boot: boot a built kernel under QEMU and run its own userspace
kernel-boot: $(BUILDER_DEP)
	@test -n "$(ARCH)" || { echo "usage: make kernel-boot ARCH=<one of: $(ARCHES)>"; exit 2; }
	@$(RUN) boot/virt/smoketest.sh $(ARCH)

## image: assemble a board's image, e.g. make image BOARD=virt-x86_64 [PROFILE=slim] [ARGS=--ram-boot]
# ARGS passes flags straight through to `nosaic build`. Without it the CLI's
# own options were unreachable from make, which is how a --ram-boot image got
# built without RAM boot and failed at the initramfs with "unknown slot".
image: $(BUILDER_DEP)
	@test -n "$(BOARD)" || { echo "usage: make image BOARD=<board>"; exit 2; }
	@$(RUN) go run -ldflags "$(LDFLAGS)" ./cmd/nosaic build $(BOARD) $(if $(PROFILE),--profile $(PROFILE),) $(ARGS)

## netboot: build a RAM-boot bundle to try on hardware without installing, e.g. make netboot BOARD=cisco-n3172tq
# A thin wrapper over `image ARGS=--ram-boot`, and it exists because that is
# not discoverable: the flag is what makes the image netbootable, and an image
# netbooted without it stops in a rescue shell looking for a disk slot.
#
# Only boards whose bootloader can fetch over the network produce a bundle.
netboot: $(BUILDER_DEP)
	@test -n "$(BOARD)" || { echo "usage: make netboot BOARD=<board>"; exit 2; }
	@$(RUN) go run -ldflags "$(LDFLAGS)" ./cmd/nosaic build $(BOARD) $(if $(PROFILE),--profile $(PROFILE),) --ram-boot $(ARGS)

## dataplane-test: drive the veth datapath with real interfaces
# Needs NET_ADMIN and SYS_ADMIN: it creates interfaces, in a private network
# namespace of its own so nothing outside is touched.
dataplane-test: $(BUILDER_DEP)
	@docker run --rm $(if $(DOCKER_NETWORK),--network $(DOCKER_NETWORK),) \
	  --cap-add NET_ADMIN --cap-add SYS_ADMIN \
	  --cpus=$(CPUS) --memory=$(MEMORY) \
	  -v $(REPO_ROOT):/src -w /src -v nosaic-gocache:/root/.cache/go-build \
	  -v nosaic-gomod:/root/go/pkg/mod \
	  $(BUILDER_IMAGE) bash boot/virt/dataplane-test.sh

## image-ab: prove the A/B upgrade commits and rolls back
image-ab: $(BUILDER_DEP)
	@test -n "$(BOARD)" || { echo "usage: make image-ab BOARD=<board>"; exit 2; }
	@$(RUN) boot/virt/abtest.sh $(BOARD)

## docs: regenerate docs/switches.md from the board directories
docs: nosaic
	@$(OUT)/nosaic docs index

## vm: run a built image as an interactive VM, e.g. make vm BOARD=virt-x86_64
vm: $(BUILDER_DEP)
	@test -n "$(BOARD)" || { echo "usage: make vm BOARD=<board>"; exit 2; }
	@$(RUN_TTY) boot/virt/vm.sh $(BOARD) $(if $(SLOT),$(SLOT),a)

## image-boot: boot a built image under QEMU
image-boot: $(BUILDER_DEP)
	@test -n "$(BOARD)" || { echo "usage: make image-boot BOARD=<board>"; exit 2; }
	@$(RUN) boot/virt/bootimage.sh $(BOARD)


## clean: remove build output and the package build trees
clean:
	@NOSAIC_RUN="$(RUN)" builder/reclaim.sh $(OUT) .cache/pkg .cache/image .cache/sysroot

## clean-toolchains: remove built toolchains
# crosstool-NG finalises each toolchain read-only, so a plain rm -rf fails on
# every file: you cannot unlink from a directory you cannot write.
clean-toolchains:
	@NOSAIC_RUN="$(RUN)" builder/reclaim.sh toolchain .cache/build-* .cache/crosstool-ng-* .cache/test-*
	@echo "toolchains and their build trees removed (sources kept in dl/, so a rebuild is offline)"

.PHONY: help builder builder-if-missing check test vet fmt fmt-check nosaic \
        toolchains toolchain toolchain-seed toolchain-test toolchains-test \
        pkg packages kernel-boot image image-boot image-ab vm docs dataplane-test \
        datapath-test \
        clean clean-toolchains

## datasheets: fetch the vendor datasheets into refs/ (not committed; see docs/datasheets.md)
datasheets:
	@mkdir -p refs
	@set -e; while read -r url name; do \
	  case "$$url" in \#*|"") continue;; esac; \
	  printf '  %-44s ' "$$name"; \
	  if curl -sSL -A "Mozilla/5.0" --max-time 180 -o "refs/$$name" "$$url"; then \
	    printf '%s  sha256=%s\n' "$$(stat -c %s refs/$$name)" "$$(sha256sum refs/$$name | cut -d' ' -f1)"; \
	  else printf 'FAILED\n'; fi; \
	done < docs/datasheets.urls
	@echo "  in refs/ -- not committed, see docs/datasheets.md"

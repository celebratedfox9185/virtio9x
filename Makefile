# Makefile - the handful of targets worth having.
#
# The scripts *are* the interface (tools/build_dos.sh, tests/run_all.sh,
# tools/sast.sh), because those are what CI calls and what the documentation
# names.  This file exists so that `make lint`, `make test` and `make build` are
# the guesses they should be, and so that `make check` is one command.  Nothing
# here does work the scripts do not: every target is one line, and `make -n`
# shows exactly what will run.
#
#   make build    the DOS side: drivers and every test tool
#   make win9x    the 32-bit side (needs a 98/ME DDK for the two miniports)
#   make lint     the static checks (tools/sast.sh)
#   make test     the DOS suite, a QEMU boot per test
#   make check    lint, then test
#   make release  the download bundles (build/release/)
#   make clean    build/ artefacts, never the 700 MB base image

SHELL := /bin/bash
BUILD_DOS   := tools/build_dos.sh
BUILD_WIN9X := tools/build_win9x.sh

# the environment the build and the tests need (see docs/RUNBOOK.md); the
# scripts fall back to these paths themselves, this is only for a shell that
# has neither
export WATCOM ?= $(HOME)/tools/ow
export FD_BOOT ?= $(HOME)/dl/fd/144m/x86BOOT.img
export MTOOLS_DIR ?= $(HOME)/tools/sysroot/usr/bin
export DDKROOT ?= $(HOME)/ddk/win98ddk

.PHONY: all build win9x lint lint-quick test check release clean

all: check build

build:
	bash $(BUILD_DOS) all

win9x:
	bash $(BUILD_WIN9X) all

lint:
	bash tools/sast.sh

# the fast subset a pre-commit hook runs (tools/install_hooks.sh)
lint-quick:
	bash tools/sast.sh --quick

test:
	bash tests/run_all.sh

check: lint build test

release:
	bash tools/make_release.sh all

clean:
	rm -f build/*.obj build/*.sys build/*.exe build/*.map build/*.log \
	      build/*.mpd build/*.vxd build/*.img build/*.iso build/*.png \
	      build/ci-*.out build/ci-*.log build/ci-*.pixels
	rm -rf build/release build/share9p build/ddkinc
	@echo "kept: build/win9x.img (the installed 98 SE machine), images/"

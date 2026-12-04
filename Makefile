# Lesma Makefile
# Shortcuts for common development tasks

.PHONY: all debug release configure-debug configure-release build test quick clean \
        format tidy fix lint help

# Default target
all: debug

# LLVM tools (clang-format, clang-tidy). Homebrew's LLVM is keg-only, so prefer its bin dir when
# present; override with `make LLVM_BIN=/path/to/llvm/bin/ ...` or put the tools on PATH.
LLVM_BIN ?= $(shell p=$$(brew --prefix llvm@23 2>/dev/null) && [ -d "$$p/bin" ] && echo "$$p/bin/")
CLANG_FORMAT ?= $(LLVM_BIN)clang-format
CLANG_TIDY ?= $(LLVM_BIN)clang-tidy
RUN_CLANG_TIDY ?= $(LLVM_BIN)run-clang-tidy -clang-tidy-binary $(CLANG_TIDY)

# =============================================================================
# Build targets
# =============================================================================

## Configure and build debug
debug: configure-debug
	cmake --build build/Debug

## Configure and build release
release: configure-release
	cmake --build build/Release

## Configure debug (uses CMake presets)
configure-debug:
	cmake --preset Debug

## Configure release (uses CMake presets)
configure-release:
	cmake --preset Release

## Build without reconfiguring (debug)
build:
	cmake --build build/Debug

## Build release without reconfiguring
build-release:
	cmake --build build/Release

# =============================================================================
# Test targets
# =============================================================================

## Run tests (debug)
test: debug
	ctest --test-dir build/Debug --output-on-failure

## Fast loop: rebuild only the CLI and run the JIT suite (FILTER=name to narrow)
quick:
	cmake --build build/Debug --target lesmac
	LESMA_TEST_FILTER="$(FILTER)" ./scripts/run_tests.sh build/Debug/lesma

## Run tests (release)
test-release: release
	ctest --test-dir build/Release --output-on-failure

# =============================================================================
# Code quality targets
# =============================================================================

## Format all source files with clang-format
format:
	@echo "Formatting source files..."
	@find src \( -name '*.cpp' -o -name '*.h' \) -print | xargs $(CLANG_FORMAT) -i
	@echo "Done."

# Detect OS for platform-specific settings
UNAME_S := $(shell uname -s)

# Clang-tidy extra args (fixes stdlib path mismatch between Apple Clang and Homebrew LLVM)
ifeq ($(UNAME_S),Darwin)
  SDKROOT := $(shell xcrun --show-sdk-path)
  TIDY_EXTRA_ARGS := -extra-arg=-isystem -extra-arg=$(SDKROOT)/usr/include/c++/v1 \
                     -extra-arg=-isystem -extra-arg=$(SDKROOT)/usr/include
else
  TIDY_EXTRA_ARGS :=
endif

## Source directories to check
HEADER_FILTER := $(shell pwd)/(src|tests)/.*
SOURCE_FILTER := (src|tests)/.*\.cpp$$

## Run clang-tidy checks (no fixes)
lint:
	@echo "Running clang-tidy..."
	@$(RUN_CLANG_TIDY) -p build/Debug $(TIDY_EXTRA_ARGS) -header-filter='$(HEADER_FILTER)' '$(SOURCE_FILTER)' 2>&1 \
		| grep -E "^$(shell pwd)/(src|tests)/.*: (warning|error):" | head -50

## Run clang-tidy checks with full output (includes analysis notes)
lint-verbose:
	@echo "Running clang-tidy (verbose)..."
	@$(RUN_CLANG_TIDY) -p build/Debug $(TIDY_EXTRA_ARGS) -header-filter='$(HEADER_FILTER)' '$(SOURCE_FILTER)' 2>&1 | tail -100

## Run clang-tidy and apply fixes
tidy:
	@echo "Running clang-tidy with fixes..."
	@$(RUN_CLANG_TIDY) -p build/Debug $(TIDY_EXTRA_ARGS) -header-filter='$(HEADER_FILTER)' -fix '$(SOURCE_FILTER)'
	@echo "Done."

## Full fix: run tidy + format
fix: tidy format
	@echo "All fixes applied."

# =============================================================================
# Clean targets
# =============================================================================

## Clean debug build
clean:
	rm -rf build/Debug

## Clean release build
clean-release:
	rm -rf build/Release

## Clean all builds
clean-all:
	rm -rf build

# =============================================================================
# Help
# =============================================================================

## Show this help
help:
	@echo "Lesma Makefile"
	@echo ""
	@echo "Usage: make [target]"
	@echo ""
	@echo "Build targets:"
	@echo "  debug            Configure and build debug (default)"
	@echo "  release          Configure and build release"
	@echo "  build            Build debug without reconfiguring"
	@echo "  build-release    Build release without reconfiguring"
	@echo "  configure-debug  Configure debug only"
	@echo "  configure-release Configure release only"
	@echo ""
	@echo "Test targets:"
	@echo "  test             Run tests (debug)"
	@echo "  quick            Rebuild CLI + JIT tests only (FILTER=name to narrow)"
	@echo "  test-release     Run tests (release)"
	@echo ""
	@echo "Code quality:"
	@echo "  format           Format code with clang-format"
	@echo "  lint             Run clang-tidy (no fixes)"
	@echo "  tidy             Run clang-tidy and apply naming fixes"
	@echo "  fix              Run tidy + format"
	@echo ""
	@echo "Clean:"
	@echo "  clean            Clean debug build"
	@echo "  clean-release    Clean release build"
	@echo "  clean-all        Clean all builds"

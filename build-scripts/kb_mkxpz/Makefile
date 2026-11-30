# kb_mkxpz iOS build orchestrator
# Phase 0: Ruby MRI static lib        (make ruby / make test-link)
# Phase 1: All native dependencies     (make deps / make <libname>)
# Phase 2: mkxp-z engine              (make mkxpz)
# Phase 3+: pigeon wiring, Flutter integration

ARCH        := arm64
PLATFORM    := iphoneos
MINIMUM_IOS := 13.0

BUILD_PREFIX := $(CURDIR)/build-ios-$(ARCH)

include scripts/ios.make

.PHONY: all ruby test-link mkxpz clean clean-ruby clean-mkxpz help

all: deps ruby mkxpz

# ── Phase 0: Ruby MRI spike ──────────────────────────────────────────────────

ruby:
	@bash scripts/build-ruby.sh

clean-ruby:
	@bash scripts/build-ruby.sh --clean

# Phase 0 validation: compile and link the test harness against libruby-static.a.
# The binary is arm64-ios and will not RUN on macOS, but a clean link with
# no undefined symbols is sufficient to validate the static lib.
RUBY_SRC_DIR   := $(CURDIR)/downloads/ios-$(ARCH)/ruby
RUBY_BUILD_DIR := $(RUBY_SRC_DIR)/build-ios-$(ARCH)
RUBY_SRC_INCL  := $(RUBY_SRC_DIR)/include
RUBY_ARCH_INCL := $(RUBY_BUILD_DIR)/.ext/include/aarch64-ios

test-link: ruby
	@echo "── Compiling test/test_ruby.c for iOS $(ARCH) ──"
	@SDKROOT=$$(xcrun --sdk $(PLATFORM) --show-sdk-path) && \
	xcrun --sdk $(PLATFORM) clang \
	    -arch $(ARCH) \
	    -target $(ARCH)-apple-ios$(MINIMUM_IOS) \
	    -miphoneos-version-min=$(MINIMUM_IOS) \
	    -isysroot $$SDKROOT \
	    -I$(RUBY_SRC_INCL) \
	    -I$(RUBY_ARCH_INCL) \
	    -I$(BUILD_PREFIX)/include \
	    -L$(BUILD_PREFIX)/lib \
	    -o $(BUILD_PREFIX)/test_ruby_spike \
	    test/test_ruby.c \
	    -lruby-static \
	    -framework CoreFoundation \
	    -lz -lm && \
	echo "✅  Link OK: $(BUILD_PREFIX)/test_ruby_spike" && \
	echo "    lipo info:" && lipo -info $(BUILD_PREFIX)/test_ruby_spike

# ── Phase 2: mkxp-z engine ───────────────────────────────────────────────────

mkxpz: deps ruby
	@bash scripts/build-mkxpz.sh

clean-mkxpz:
	@bash scripts/build-mkxpz.sh --clean

# ── House-keeping ────────────────────────────────────────────────────────────

clean: clean-ruby clean-mkxpz
	rm -rf $(BUILD_PREFIX)

help:
	@echo "Targets:"
	@echo "  all         — Phase 1 deps + Phase 0 Ruby"
	@echo "  deps        — Phase 1: all native deps (SDL2, OpenAL, etc.)"
	@echo "  ruby        — Phase 0: libruby-static.a for iOS arm64"
	@echo "  test-link   — Phase 0: link test harness against libruby-static.a"
	@echo "  <libname>   — individual dep: libogg libvorbis libpng pixman freetype"
	@echo "                uchardet physfs openal openssl sdl2 sdl2image sdlsound sdl2ttf"
	@echo "  mkxpz       — Phase 2: libmkxpz.a (mkxp-z engine)"
	@echo "  clean-ruby  — Delete only the Ruby build directory"
	@echo "  clean-mkxpz — Delete only the mkxpz build directory"
	@echo "  clean       — Delete entire build-ios-arm64/ prefix"

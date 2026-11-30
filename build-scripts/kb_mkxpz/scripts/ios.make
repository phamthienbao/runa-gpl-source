# Native dependency builds for iOS arm64.
# Based on mkxp-z macOS Dependencies/common.make, adapted for iOS cross-compile.
# Include from the top-level Makefile: include scripts/ios.make

SDKROOT    := $(shell xcrun --sdk $(PLATFORM) --show-sdk-path)
CC_IOS     := xcrun --sdk $(PLATFORM) clang
CXX_IOS    := xcrun --sdk $(PLATFORM) clang++
AR_IOS     := xcrun --sdk $(PLATFORM) ar
RANLIB_IOS := xcrun --sdk $(PLATFORM) ranlib
# Full paths for CMake (can't handle multi-word tool strings)
CC_IOS_PATH     := $(shell xcrun --sdk $(PLATFORM) --find clang)
CXX_IOS_PATH    := $(shell xcrun --sdk $(PLATFORM) --find clang++)
AR_IOS_PATH     := $(shell xcrun --sdk $(PLATFORM) --find ar)
RANLIB_IOS_PATH := $(shell xcrun --sdk $(PLATFORM) --find ranlib)

TARGET_TRIPLE := $(ARCH)-apple-ios$(MINIMUM_IOS)
ARCH_FLAGS    := -arch $(ARCH) -target $(TARGET_TRIPLE) -isysroot $(SDKROOT) -O2

LIBDIR    := $(BUILD_PREFIX)/lib
INCDIR    := $(BUILD_PREFIX)/include
PKGCFGDIR := $(LIBDIR)/pkgconfig
DLDIR     := $(CURDIR)/downloads/ios-$(ARCH)
NPROC     := $(shell sysctl -n hw.ncpu)
GITHUB    := https://github.com
CLONE     := git clone -q

# ── autoconf cross-compile env ────────────────────────────────────────────────
CONF_ENV := \
	PKG_CONFIG_LIBDIR=$(PKGCFGDIR) \
	CC="$(CC_IOS) $(ARCH_FLAGS)" \
	CXX="$(CXX_IOS) $(ARCH_FLAGS)" \
	AR="$(AR_IOS)" \
	RANLIB="$(RANLIB_IOS)" \
	CFLAGS="-I$(INCDIR)" \
	LDFLAGS="-L$(LIBDIR)"

CONF_ARGS := \
	--prefix=$(BUILD_PREFIX) \
	--host=aarch64-apple-ios \
	--build=aarch64-apple-darwin \
	--enable-static \
	--disable-shared \
	--disable-dependency-tracking

CONFIGURE := $(CONF_ENV) ./configure $(CONF_ARGS)
AUTOGEN   := $(CONF_ENV) ./autogen.sh $(CONF_ARGS)

# ── CMake iOS flags ───────────────────────────────────────────────────────────
# -DCMAKE_SYSTEM_NAME=iOS selects the iOS toolchain within CMake.
# Passing CMAKE_C_FLAGS/CMAKE_EXE_LINKER_FLAGS propagates our arch flags.
CMAKE_FLAGS := \
	-DCMAKE_SYSTEM_NAME=iOS \
	-DCMAKE_OSX_ARCHITECTURES=$(ARCH) \
	-DCMAKE_OSX_DEPLOYMENT_TARGET=$(MINIMUM_IOS) \
	-DCMAKE_OSX_SYSROOT=$(SDKROOT) \
	-DCMAKE_INSTALL_PREFIX=$(BUILD_PREFIX) \
	-DCMAKE_PREFIX_PATH=$(BUILD_PREFIX) \
	-DCMAKE_FIND_ROOT_PATH=$(BUILD_PREFIX) \
	-DCMAKE_C_COMPILER="$(CC_IOS_PATH)" \
	-DCMAKE_CXX_COMPILER="$(CXX_IOS_PATH)" \
	-DCMAKE_AR="$(AR_IOS_PATH)" \
	-DCMAKE_RANLIB="$(RANLIB_IOS_PATH)" \
	-DCMAKE_C_FLAGS="$(ARCH_FLAGS) -I$(INCDIR)" \
	-DCMAKE_CXX_FLAGS="$(ARCH_FLAGS) -I$(INCDIR)" \
	-DCMAKE_EXE_LINKER_FLAGS="-L$(LIBDIR)" \
	-DCMAKE_BUILD_TYPE=Release \
	-DBUILD_SHARED_LIBS=OFF \
	-DCMAKE_POLICY_VERSION_MINIMUM=3.5

CMAKE := PKG_CONFIG_LIBDIR=$(PKGCFGDIR) cmake .. $(CMAKE_FLAGS)

# ── init ──────────────────────────────────────────────────────────────────────
.PHONY: init_dirs deps \
	libogg libvorbis libtheora libpng pixman freetype uchardet physfs \
	openal openssl sdl2 sdl2image sdlsound sdl2ttf fluidlite

init_dirs:
	@mkdir -p $(LIBDIR) $(INCDIR) $(PKGCFGDIR) $(DLDIR)

deps: libogg libvorbis libtheora libpng pixman freetype uchardet physfs \
      openal openssl sdl2 sdl2image sdlsound sdl2ttf fluidlite
	@echo ""
	@echo "✅  All Phase 1 deps built in $(BUILD_PREFIX)"

# ── libogg 1.3.6 ─────────────────────────────────────────────────────────────
libogg: init_dirs $(LIBDIR)/libogg.a

$(LIBDIR)/libogg.a: $(DLDIR)/ogg/Makefile
	cd $(DLDIR)/ogg; make -j$(NPROC); make install

$(DLDIR)/ogg/Makefile: $(DLDIR)/ogg/configure
	cd $(DLDIR)/ogg; $(CONFIGURE) --enable-static=true --enable-shared=false

$(DLDIR)/ogg/configure: $(DLDIR)/ogg/autogen.sh
	cd $(DLDIR)/ogg; ./autogen.sh

$(DLDIR)/ogg/autogen.sh:
	$(CLONE) $(GITHUB)/xiph/ogg -b v1.3.6 $(DLDIR)/ogg

# ── libvorbis 1.3.7 ───────────────────────────────────────────────────────────
libvorbis: init_dirs libogg $(LIBDIR)/libvorbis.a

$(LIBDIR)/libvorbis.a: $(LIBDIR)/libogg.a $(DLDIR)/vorbis/cmakebuild/Makefile
	cd $(DLDIR)/vorbis/cmakebuild; make -j$(NPROC); make install

$(DLDIR)/vorbis/cmakebuild/Makefile: $(DLDIR)/vorbis/CMakeLists.txt
	mkdir -p $(DLDIR)/vorbis/cmakebuild
	cd $(DLDIR)/vorbis/cmakebuild; $(CMAKE) -DBUILD_SHARED_LIBS=OFF

$(DLDIR)/vorbis/CMakeLists.txt:
	$(CLONE) $(GITHUB)/xiph/vorbis -b v1.3.7 $(DLDIR)/vorbis

# ── libtheora (xiph HEAD) ─────────────────────────────────────────────────────
libtheora: init_dirs libogg libvorbis $(LIBDIR)/libtheora.a

$(LIBDIR)/libtheora.a: $(LIBDIR)/libogg.a $(DLDIR)/theora/Makefile
	cd $(DLDIR)/theora; make -j$(NPROC); make install

$(DLDIR)/theora/Makefile: $(DLDIR)/theora/configure
	cd $(DLDIR)/theora; \
	$(CONFIGURE) \
		--with-ogg=$(BUILD_PREFIX) \
		--enable-shared=false --enable-static=true \
		--disable-examples --disable-encode

$(DLDIR)/theora/configure: $(DLDIR)/theora/autogen.sh
	cd $(DLDIR)/theora; ./autogen.sh

$(DLDIR)/theora/autogen.sh:
	$(CLONE) $(GITHUB)/xiph/theora $(DLDIR)/theora

# ── libpng 1.6.50 ─────────────────────────────────────────────────────────────
libpng: init_dirs $(LIBDIR)/libpng.a

$(LIBDIR)/libpng.a: $(DLDIR)/libpng/Makefile
	cd $(DLDIR)/libpng; make -j$(NPROC); make install

$(DLDIR)/libpng/Makefile: $(DLDIR)/libpng/configure
	cd $(DLDIR)/libpng; \
	$(CONFIGURE) --enable-shared=no --enable-static=yes

$(DLDIR)/libpng/configure:
	$(CLONE) $(GITHUB)/pnggroup/libpng -b v1.6.50 $(DLDIR)/libpng

# ── pixman 0.42.2 ─────────────────────────────────────────────────────────────
pixman: init_dirs $(LIBDIR)/libpixman-1.a

$(LIBDIR)/libpixman-1.a: $(DLDIR)/pixman/Makefile
	make -C $(DLDIR)/pixman -j$(NPROC)
	make -C $(DLDIR)/pixman install

$(DLDIR)/pixman/Makefile: $(DLDIR)/pixman/autogen.sh
	cd $(DLDIR)/pixman; \
	$(AUTOGEN) --enable-static=yes --enable-shared=no \
		--disable-arm-a64-neon --disable-arm-neon --disable-arm-simd

$(DLDIR)/pixman/autogen.sh:
	$(CLONE) https://gitlab.freedesktop.org/pixman/pixman \
		-b pixman-0.42.2 $(DLDIR)/pixman

# ── freetype2 (mkxp-z fork) ───────────────────────────────────────────────────
freetype: init_dirs $(LIBDIR)/libfreetype.a

$(LIBDIR)/libfreetype.a: $(DLDIR)/freetype/Makefile
	cd $(DLDIR)/freetype; make -j$(NPROC); make install

$(DLDIR)/freetype/Makefile: $(DLDIR)/freetype/configure
	cd $(DLDIR)/freetype; \
	$(CONFIGURE) --enable-static=true --enable-shared=false

$(DLDIR)/freetype/configure: $(DLDIR)/freetype/autogen.sh
	cd $(DLDIR)/freetype; ./autogen.sh

$(DLDIR)/freetype/autogen.sh:
	$(CLONE) $(GITHUB)/mkxp-z/freetype2 $(DLDIR)/freetype

# ── uchardet 0.0.8 ────────────────────────────────────────────────────────────
uchardet: init_dirs $(LIBDIR)/libuchardet.a

$(LIBDIR)/libuchardet.a: $(DLDIR)/uchardet/cmakebuild/Makefile
	cd $(DLDIR)/uchardet/cmakebuild; make -j$(NPROC); make install

$(DLDIR)/uchardet/cmakebuild/Makefile: $(DLDIR)/uchardet/CMakeLists.txt
	mkdir -p $(DLDIR)/uchardet/cmakebuild
	cd $(DLDIR)/uchardet/cmakebuild; $(CMAKE) -DBUILD_SHARED_LIBS=OFF -DBUILD_BINARY=OFF

$(DLDIR)/uchardet/CMakeLists.txt:
	$(CLONE) https://gitlab.freedesktop.org/uchardet/uchardet \
		-b v0.0.8 $(DLDIR)/uchardet

# ── PhysFS 3.2.0 ──────────────────────────────────────────────────────────────
physfs: init_dirs $(LIBDIR)/libphysfs.a

$(LIBDIR)/libphysfs.a: $(DLDIR)/physfs/cmakebuild/Makefile
	cd $(DLDIR)/physfs/cmakebuild; make -j$(NPROC); make install

$(DLDIR)/physfs/cmakebuild/Makefile: $(DLDIR)/physfs/CMakeLists.txt
	mkdir -p $(DLDIR)/physfs/cmakebuild
	cd $(DLDIR)/physfs/cmakebuild; \
	$(CMAKE) -DPHYSFS_BUILD_STATIC=TRUE -DPHYSFS_BUILD_SHARED=FALSE -DPHYSFS_BUILD_TEST=FALSE

$(DLDIR)/physfs/CMakeLists.txt:
	$(CLONE) $(GITHUB)/icculus/physfs -b release-3.2.0 $(DLDIR)/physfs

# ── OpenAL-Soft 1.24.3 ────────────────────────────────────────────────────────
# iOS uses CoreAudio. Disable all POSIX backends.
openal: init_dirs $(LIBDIR)/libopenal.a

$(LIBDIR)/libopenal.a: $(DLDIR)/openal/cmakebuild/Makefile
	cd $(DLDIR)/openal/cmakebuild; make -j$(NPROC); make install

$(DLDIR)/openal/cmakebuild/Makefile: $(DLDIR)/openal/CMakeLists.txt
	mkdir -p $(DLDIR)/openal/cmakebuild
	cd $(DLDIR)/openal/cmakebuild; \
	$(CMAKE) \
		-DLIBTYPE=STATIC \
		-DALSOFT_EXAMPLES=OFF \
		-DALSOFT_UTILS=OFF \
		-DALSOFT_TESTS=OFF \
		-DALSOFT_BACKEND_COREAUDIO=ON \
		-DALSOFT_BACKEND_ALSA=OFF \
		-DALSOFT_BACKEND_OSS=OFF \
		-DALSOFT_BACKEND_PULSEAUDIO=OFF \
		-DALSOFT_BACKEND_SNDFILE=OFF \
		-DALSOFT_BACKEND_WAVE=OFF \
		-DALSOFT_BACKEND_PORTAUDIO=OFF

$(DLDIR)/openal/CMakeLists.txt:
	$(CLONE) $(GITHUB)/kcat/openal-soft -b 1.24.3 $(DLDIR)/openal

# ── OpenSSL 3.0.12 ────────────────────────────────────────────────────────────
# ios64-xcrun is OpenSSL's built-in iOS arm64 config that calls xcrun internally.
openssl: init_dirs $(LIBDIR)/libssl.a

$(LIBDIR)/libssl.a: $(DLDIR)/openssl/Makefile
	cd $(DLDIR)/openssl; make -j$(NPROC); make install_sw

$(DLDIR)/openssl/Makefile: $(DLDIR)/openssl/Configure
	cd $(DLDIR)/openssl; \
	PKG_CONFIG_LIBDIR=$(PKGCFGDIR) \
	./Configure ios64-xcrun \
		no-shared no-tests no-ui-console \
		--prefix=$(BUILD_PREFIX) \
		--openssldir=$(BUILD_PREFIX)

$(DLDIR)/openssl/Configure:
	$(CLONE) $(GITHUB)/openssl/openssl $(DLDIR)/openssl \
		--single-branch -b openssl-3.0.12 --depth 1

# ── SDL2 (mkxp-z fork, branch mkxp-z-2.28.1) ─────────────────────────────────
sdl2: init_dirs $(LIBDIR)/libSDL2.a

$(LIBDIR)/libSDL2.a: $(DLDIR)/sdl2/cmakebuild/Makefile
	cd $(DLDIR)/sdl2/cmakebuild; make -j$(NPROC); make install

$(DLDIR)/sdl2/cmakebuild/Makefile: $(DLDIR)/sdl2/CMakeLists.txt
	mkdir -p $(DLDIR)/sdl2/cmakebuild
	cd $(DLDIR)/sdl2/cmakebuild; \
	$(CMAKE) \
		-DSDL_STATIC=ON \
		-DSDL_SHARED=OFF \
		-DSDL_VIDEO_OPENGL=OFF \
		-DSDL_VIDEO_OPENGLES=ON \
		-DSDL_RENDER_D3D=OFF

$(DLDIR)/sdl2/CMakeLists.txt:
	$(CLONE) $(GITHUB)/mkxp-z/SDL $(DLDIR)/sdl2 -b mkxp-z-2.28.1
	@bash $(CURDIR)/scripts/patch-sdl2.sh $(DLDIR)/sdl2

# ── SDL_image (mkxp-z fork, branch mkxp-z) ───────────────────────────────────
sdl2image: init_dirs sdl2 libpng $(LIBDIR)/libSDL2_image.a

$(LIBDIR)/libSDL2_image.a: $(DLDIR)/sdl2_image/cmakebuild/Makefile
	cd $(DLDIR)/sdl2_image/cmakebuild; make -j$(NPROC); make install

$(DLDIR)/sdl2_image/cmakebuild/Makefile: $(DLDIR)/sdl2_image/CMakeLists.txt
	mkdir -p $(DLDIR)/sdl2_image/cmakebuild
	cd $(DLDIR)/sdl2_image/cmakebuild; \
	$(CMAKE) \
		-DSDL2IMAGE_PNG=ON \
		-DSDL2IMAGE_PNG_SHARED=OFF \
		-DSDL2IMAGE_JPG=ON \
		-DSDL2IMAGE_JPG_SHARED=OFF \
		-DSDL2IMAGE_JXL=OFF \
		-DSDL2IMAGE_WEBP=OFF \
		-DSDL2IMAGE_BACKEND_IMAGEIO=OFF \
		-DSDL2IMAGE_VENDORED=ON

$(DLDIR)/sdl2_image/CMakeLists.txt:
	$(CLONE) $(GITHUB)/mkxp-z/SDL_image $(DLDIR)/sdl2_image -b mkxp-z
	cd $(DLDIR)/sdl2_image; ./external/download.sh

# ── SDL_sound (mkxp-z fork, branch git) ──────────────────────────────────────
sdlsound: init_dirs sdl2 libogg libvorbis $(LIBDIR)/libSDL2_sound.a

$(LIBDIR)/libSDL2_sound.a: $(DLDIR)/sdl_sound/cmakebuild/Makefile
	cd $(DLDIR)/sdl_sound/cmakebuild; make -j$(NPROC); make install

$(DLDIR)/sdl_sound/cmakebuild/Makefile: $(DLDIR)/sdl_sound/CMakeLists.txt
	mkdir -p $(DLDIR)/sdl_sound/cmakebuild
	cd $(DLDIR)/sdl_sound/cmakebuild; \
	$(CMAKE) \
		-DSDLSOUND_BUILD_SHARED=OFF \
		-DSDLSOUND_BUILD_TEST=OFF \
		-DSDLSOUND_DECODER_COREAUDIO=OFF

$(DLDIR)/sdl_sound/CMakeLists.txt:
	$(CLONE) $(GITHUB)/mkxp-z/SDL_sound $(DLDIR)/sdl_sound -b git

# ── SDL_ttf (mkxp-z fork, branch mkxp-z) ─────────────────────────────────────
sdl2ttf: init_dirs sdl2 freetype $(LIBDIR)/libSDL2_ttf.a

$(LIBDIR)/libSDL2_ttf.a: $(DLDIR)/sdl2_ttf/Makefile
	cd $(DLDIR)/sdl2_ttf; make -j$(NPROC); make install

$(DLDIR)/sdl2_ttf/Makefile: $(DLDIR)/sdl2_ttf/configure
	cd $(DLDIR)/sdl2_ttf; \
	$(CONFIGURE) --enable-static=true --enable-shared=false

$(DLDIR)/sdl2_ttf/configure: $(DLDIR)/sdl2_ttf/autogen.sh
	cd $(DLDIR)/sdl2_ttf; ./autogen.sh

$(DLDIR)/sdl2_ttf/autogen.sh:
	$(CLONE) $(GITHUB)/mkxp-z/SDL_ttf $(DLDIR)/sdl2_ttf -b mkxp-z

# ── FluidLite (SF2 MIDI synthesizer — no glib dependency) ─────────────────────
# Provides fluidsynth-compatible API (fluid_synth_t, new_fluid_synth, etc.)
# without requiring glib2. Enables MIDI BGM/BGS playback for RPG Maker XP/VX/Ace.
# After install, creates fluidsynth.pc so mkxp-z's -Dshared_fluid=true finds it.
fluidlite: init_dirs $(LIBDIR)/libfluidlite.a

$(LIBDIR)/libfluidlite.a: $(DLDIR)/fluidlite/cmakebuild/Makefile
	cd $(DLDIR)/fluidlite/cmakebuild; make -j$(NPROC); make install
	@echo '#include "fluidlite.h"' > $(INCDIR)/fluidsynth.h
	@echo '#ifndef FLUIDSYNTH_VERSION_MAJOR' >> $(INCDIR)/fluidsynth.h
	@echo '#define FLUIDSYNTH_VERSION_MAJOR FLUIDLITE_VERSION_MAJOR' >> $(INCDIR)/fluidsynth.h
	@echo '#endif' >> $(INCDIR)/fluidsynth.h
	@echo 'prefix=$(BUILD_PREFIX)'                                         > $(PKGCFGDIR)/fluidsynth.pc
	@echo 'libdir=$${prefix}/lib'                                         >> $(PKGCFGDIR)/fluidsynth.pc
	@echo 'includedir=$${prefix}/include'                                 >> $(PKGCFGDIR)/fluidsynth.pc
	@echo ''                                                              >> $(PKGCFGDIR)/fluidsynth.pc
	@echo 'Name: fluidsynth'                                              >> $(PKGCFGDIR)/fluidsynth.pc
	@echo 'Description: FluidLite SF2 MIDI synthesizer (iOS static)'     >> $(PKGCFGDIR)/fluidsynth.pc
	@echo 'Version: 2.3.0'                                                >> $(PKGCFGDIR)/fluidsynth.pc
	@echo 'Libs: -L$${prefix}/lib -lfluidlite'                           >> $(PKGCFGDIR)/fluidsynth.pc
	@echo 'Cflags: -I$${prefix}/include'                                  >> $(PKGCFGDIR)/fluidsynth.pc
	@echo "   created fluidsynth.pc stub → FluidLite"

$(DLDIR)/fluidlite/cmakebuild/Makefile: $(DLDIR)/fluidlite/CMakeLists.txt
	mkdir -p $(DLDIR)/fluidlite/cmakebuild
	cd $(DLDIR)/fluidlite/cmakebuild; \
	$(CMAKE) \
		-DBUILD_STATIC_LIBS=ON \
		-DBUILD_SHARED_LIBS=OFF \
		-DFLUIDLITE_BUILD_TESTS=OFF

$(DLDIR)/fluidlite/CMakeLists.txt:
	$(CLONE) $(GITHUB)/divideconcept/FluidLite $(DLDIR)/fluidlite

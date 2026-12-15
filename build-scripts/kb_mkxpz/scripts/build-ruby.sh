#!/usr/bin/env bash
# Phase 0 spike: cross-compile Ruby MRI (mkxp-z/ruby:mkxp-z-3.1.3) for iOS arm64.
# Goal: libruby-static.a that links cleanly against a C test harness on device.
#
# Usage:  ./scripts/build-ruby.sh [--clean]
#
# Output: build-ios-arm64/lib/libruby-static.a
#         build-ios-arm64/include/ruby*/

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=./env.sh
source "$SCRIPT_DIR/env.sh"

LIBDIR="$BUILD_PREFIX/lib"
INCLUDEDIR="$BUILD_PREFIX/include"

RUBY_BRANCH=mkxp-z-3.1.3
RUBY_REPO=https://github.com/mkxp-z/ruby.git
RUBY_SRC="$DOWNLOADS/ruby"
RUBY_BUILD="$RUBY_SRC/build-ios-$ARCH"
PATCH_DIR="$MKXPZ_DIR/patches"

# ── Clean ────────────────────────────────────────────────────────────────────
if [[ "${1:-}" == "--clean" ]]; then
    echo "── Cleaning Ruby build ──"
    rm -rf "$RUBY_BUILD"
    exit 0
fi

# ── Clone ────────────────────────────────────────────────────────────────────
if [ ! -d "$RUBY_SRC/.git" ]; then
    echo "── Cloning mkxp-z/ruby @ $RUBY_BRANCH ──"
    git clone -q "$RUBY_REPO" "$RUBY_SRC" \
        --single-branch -b "$RUBY_BRANCH" --depth 1
else
    echo "── Ruby source already cloned ──"
fi

cd "$RUBY_SRC"

# Remove bundled gems — they have native extensions (.so) that can't be built
# on iOS, and mkxp-z doesn't need them (rbs, debug, etc.).
if [ -d "$RUBY_SRC/.bundle/gems" ]; then
    rm -rf "$RUBY_SRC/.bundle"
    echo "── Removed bundled gems ──"
fi

# ── Patches ──────────────────────────────────────────────────────────────────
# Patch 1: disable DYLD_INSERT_LIBRARIES probing (no-op on iOS, keeps
# configure clean). Apply to both configure.ac and the pre-generated
# configure so we don't need to regenerate (and require autoreconf).
for _target in configure.ac configure; do
    if grep -q 'PRELOADENV=DYLD_INSERT_LIBRARIES' "$_target" 2>/dev/null; then
        sed -i '' 's/: *\$\${PRELOADENV=DYLD_INSERT_LIBRARIES}.*//g' "$_target" || true
        echo "── Applied DYLD patch to $_target ──"
    fi
done

# Patch 2: guard the system() fallback in process.c for iOS.
# The iOS SDK marks system() as unavailable; this block only compiles
# when HAVE_WORKING_FORK and HAVE_SPAWNV are both absent (iOS), so we
# add !TARGET_OS_IPHONE (predefined=1 by the arm64-apple-ios clang target).
# Two sites need patching: the rb_execarg_commandline block and its internal
# conditional that calls system().
PROC_C="$RUBY_SRC/process.c"

# Site 2: guard system() call inside rb_spawn_process
# The iOS SDK marks system() as unavailable; since neither fork nor spawnv
# exist on iOS, we add TARGET_OS_IPHONE as an additional branch that returns
# ENOSYS rather than trying to call system().
python3 - "$PROC_C" << 'PYEOF'
import sys, re
path = sys.argv[1]
text = open(path).read()
old = (
    '# else\n'
    '    status = system(rb_execarg_commandline(eargp, &prog));\n'
    '    pid = 1;\t\t\t/* dummy */\n'
    '    rb_last_status_set((status & 0xff) << 8, pid);\n'
    '# endif'
)
new = (
    '# elif !TARGET_OS_IPHONE\n'
    '    status = system(rb_execarg_commandline(eargp, &prog));\n'
    '    pid = 1;\t\t\t/* dummy */\n'
    '    rb_last_status_set((status & 0xff) << 8, pid);\n'
    '# else\n'
    '    pid = -1;\n'
    '    rb_last_status_set(0x7f << 8, pid);\n'
    '# endif'
)
if old in text:
    open(path, 'w').write(text.replace(old, new, 1))
    print("── Patched process.c site 2: system() -> ENOSYS on iOS ──")
else:
    print("── process.c site 2: already patched or pattern changed ──")
PYEOF

# Patch 3: generic fail-open for alias-to-undefined-method in vm_method.c's
# rb_alias() -- the single shared implementation behind BOTH the `alias`
# keyword and Module#alias_method. Many community RGSS/RPG-Maker scripts
# write `alias new_name possibly_missing_method` at the top of a monkey-patch
# without guarding it; if the target genuinely doesn't exist in this exact
# game/engine combination, Ruby's normal behavior (rb_print_undef ->
# NameError) aborts the ENTIRE enclosing script eval, silently losing
# everything the rest of that script was going to define -- not just the one
# broken feature. Observed via "Atline, Town of Gears": script 125
# ("A1共通処理") does `alias a1_common_gi_wait_for_message wait_for_message`
# on Game_Interpreter, but nothing in that game's bundled scripts ever
# defines Game_Interpreter#wait_for_message first -- so the alias raised,
# and everything script 125 defined after that one line was lost for the
# whole session. Fixes this class of bug generically for ANY game hitting
# the same "alias into a possibly-missing method" pattern, not just this
# one title. Guarded by RUNA_STRICT (off on-device, on only for the
# host-Ruby dev harness) so a future strict-auditing pass can still see
# these as real failures.
VM_METHOD_C="$RUBY_SRC/vm_method.c"
python3 - "$VM_METHOD_C" << 'PYEOF'
import sys
path = sys.argv[1]
with open(path) as f:
    txt = f.read()

old_fwd = "void\nrb_alias(VALUE klass, ID alias_name, ID original_name)\n{\n"
new_fwd = (
    "/* Runa: generic fail-open for alias-to-undefined-method (the `alias`\n"
    " * keyword and Module#alias_method both funnel through rb_alias below).\n"
    " * Many community RGSS scripts write `alias new_name possibly_missing`\n"
    " * at the top of a monkey-patch without guarding it; if the target\n"
    " * doesn't exist in this exact game/engine combination, Ruby's normal\n"
    " * behavior (rb_print_undef -> NameError) aborts the ENTIRE enclosing\n"
    " * script/eval, silently losing everything defined after that one line\n"
    " * -- not just the one broken feature. See build-ruby.sh Patch 3. */\n"
    "static int\n"
    "runa_alias_should_raise(void)\n"
    "{\n"
    "    if (!rb_const_defined(rb_cObject, rb_intern(\"RUNA_STRICT\")))\n"
    "        return 0;\n"
    "    return RTEST(rb_const_get(rb_cObject, rb_intern(\"RUNA_STRICT\")));\n"
    "}\n"
    "\n"
    "static void\n"
    "runa_alias_log_fallback(VALUE klass, ID original_name)\n"
    "{\n"
    "    if (!rb_const_defined(rb_cObject, rb_intern(\"RUNA_DIAG\")))\n"
    "        return;\n"
    "    VALUE runaDiag = rb_const_get(rb_cObject, rb_intern(\"RUNA_DIAG\"));\n"
    "    VALUE subject = rb_class_path(klass);\n"
    "    rb_funcall(runaDiag, rb_intern(\"miss\"), 4,\n"
    "               ID2SYM(rb_intern(\"method\")),\n"
    "               subject,\n"
    "               ID2SYM(original_name),\n"
    "               rb_str_new_cstr(\"alias target was undefined\"));\n"
    "}\n"
    "\n"
    "static VALUE\n"
    "runa_alias_fallback_noop(int argc, VALUE *argv, VALUE self)\n"
    "{\n"
    "    return Qnil;\n"
    "}\n"
    "\n"
    "void\n"
    "rb_alias(VALUE klass, ID alias_name, ID original_name)\n"
    "{\n"
)

old_raise = (
    "    if (UNDEFINED_METHOD_ENTRY_P(orig_me) ||\n"
    "\tUNDEFINED_REFINED_METHOD_P(orig_me->def)) {\n"
    "\tif ((!RB_TYPE_P(klass, T_MODULE)) ||\n"
    "\t    (orig_me = search_method(rb_cObject, original_name, &defined_class),\n"
    "\t     UNDEFINED_METHOD_ENTRY_P(orig_me))) {\n"
    "\t    rb_print_undef(klass, original_name, METHOD_VISI_UNDEF);\n"
    "\t}\n"
    "    }\n"
)
new_raise = (
    "    if (UNDEFINED_METHOD_ENTRY_P(orig_me) ||\n"
    "\tUNDEFINED_REFINED_METHOD_P(orig_me->def)) {\n"
    "\tif ((!RB_TYPE_P(klass, T_MODULE)) ||\n"
    "\t    (orig_me = search_method(rb_cObject, original_name, &defined_class),\n"
    "\t     UNDEFINED_METHOD_ENTRY_P(orig_me))) {\n"
    "\t    if (!runa_alias_should_raise()) {\n"
    "\t        rb_define_method(klass, rb_id2name(original_name),\n"
    "\t                          runa_alias_fallback_noop, -1);\n"
    "\t        runa_alias_log_fallback(klass, original_name);\n"
    "\t        goto again;\n"
    "\t    }\n"
    "\t    rb_print_undef(klass, original_name, METHOD_VISI_UNDEF);\n"
    "\t}\n"
    "    }\n"
)

missing = []
if old_fwd not in txt:
    missing.append('rb_alias signature')
if old_raise not in txt:
    missing.append('rb_print_undef raise block')

if missing:
    print(f"   WARNING: vm_method.c patch anchors not found: {missing} -- check upstream diff")
else:
    txt = txt.replace(old_fwd, new_fwd, 1)
    txt = txt.replace(old_raise, new_raise, 1)
    with open(path, 'w') as f:
        f.write(txt)
    print("── Patched vm_method.c: rb_alias() fails open on undefined alias target ──")
PYEOF

# Patch 4: serve a class variable written at PLAIN top level from Object
# instead of raising, which is what Ruby 1.8 (RGSS1's own Ruby) and every Ruby
# through 2.7 did. Ruby 3.0 made it a RuntimeError, which kills one
# game before its first frame: its one packed script section `eval`s every
# file in Data/Scripts/, and 004_Win32API.rb:62 opens the $MKXP branch with a
# bare `@@RGSSWINDOW=nil`.
#
# Deliberately does NOT cover `class << obj` / instance_eval, which reach the
# top level by the same walk -- reviving those would resurrect two script
# sections that are dead on purpose (Atline's window resizer, Sin Path
# Diorama's GDI Graphics.snap_to_bitmap replacement). The full reasoning, the
# library census and the anchors live in the patcher itself, which is a real
# file rather than an inline heredoc so that tools/cvar_toplevel/ can apply it
# to a host-Ruby tree and replay it off-device.
python3 "$PATCH_DIR/ruby-cvar-toplevel.py" "$RUBY_SRC/vm_insnhelper.c"

# Patch 5: `begin ... else ... end` with no `rescue` is a warning again, not a
# hard SyntaxError. Ruby 2.6 promoted it; every Ruby an RGSS engine shipped
# accepted it and ran both bodies in sequence, which is what
# `new_bodystmt`'s `block_append` still does -- the semantics are present and
# merely unreachable. one game's 700_OnlineBattles.rb has two, and one
# SyntaxError in a folder-loaded file kills that game's whole launch.
python3 "$PATCH_DIR/ruby-else-without-rescue.py" "$RUBY_SRC/parse.y"

# Patch 6 (RUNA-768): a private Kernel method called WITH a receiver goes to
# the receiver's own method_missing when the game wrote one. mkxp-z's fork
# switches visibility off (`goto call_anyway` in vm_call_method), so one game's
# `@popup_confirm_window.select(0)` ran IO.select instead of its window's
# method_missing and the game closed.
# Visibility stays off everywhere else; the gate, the uncached call site and
# the Runa-file exclusion are explained in the patcher.
python3 "$PATCH_DIR/ruby-private-to-method-missing.py" "$RUBY_SRC/vm_insnhelper.c"

# Ensure the auxiliary files (config.guess, config.sub) that configure needs
# are present in tool/. autoreconf --install installs them from automake.
# This only needs to run once per clone; it's a no-op if already present.
if [ ! -f tool/config.guess ]; then
    echo "── Running autoreconf --install (to set up config.guess / config.sub) ──"
    autoreconf --install 2>&1 | tail -5
fi

# Regenerate configure only if configure.ac is newer than configure.
if [ ! -f configure ] || [ configure.ac -nt configure ]; then
    echo "── Running autoconf ──"
    autoconf
fi

# ── iOS SDK stub headers ─────────────────────────────────────────────────────
# sys/vnode.h is macOS-only; dir.c includes it unconditionally under __APPLE__.
# Provide a stub that supplies only the DTYPE_* constants Ruby actually uses.
mkdir -p "$BUILD_PREFIX/include/sys"
if [ ! -f "$BUILD_PREFIX/include/sys/vnode.h" ]; then
    cp "$SCRIPT_DIR/../build-ios-arm64/include/sys/vnode.h" \
       "$BUILD_PREFIX/include/sys/vnode.h" 2>/dev/null || \
    cat > "$BUILD_PREFIX/include/sys/vnode.h" << 'EOF'
/* iOS stub — sys/vnode.h does not exist on iOS.
   Provides only the constants Ruby dir.c needs. */
#ifndef _IOS_SYS_VNODE_STUB_H
#define _IOS_SYS_VNODE_STUB_H
#define DTYPE_UNKNOWN 0
#define DTYPE_FIFO    1
#define DTYPE_CHR     2
#define DTYPE_DIR     4
#define DTYPE_BLK     6
#define DTYPE_REG     8
#define DTYPE_LNK    10
#define DTYPE_SOCK   12
#define DTYPE_WHT    14
#define VNON   0
#define VREG   1
#define VDIR   2
#define VBLK   3
#define VCHR   4
#define VLNK   5
#define VT_HFS  16
#define VT_CIFS 23
#define VT_APFS 25
#endif
EOF
fi

# ── Configure ────────────────────────────────────────────────────────────────
mkdir -p "$RUBY_BUILD"
cd "$RUBY_BUILD"

if [ ! -f Makefile ]; then
    echo "── Configuring Ruby for iOS $ARCH (SDK: $(basename "$SDKROOT")) ──"

    # --host=aarch64-apple-ios differs from --build=aarch64-apple-darwin, which
    # triggers autoconf's cross-compilation mode — configure will compile but
    # NOT run test binaries (iOS arm64 binaries can't run on macOS).
    # CC contains the base clang; CFLAGS carries the iOS target flags so
    # autoconf can identify the compiler separately from the arch flags.
    CC="xcrun --sdk $PLATFORM clang" \
    CXX="xcrun --sdk $PLATFORM clang++" \
    AR="$AR" \
    RANLIB="$RANLIB" \
    CFLAGS="-I$BUILD_PREFIX/include -arch $ARCH -target ${ARCH}-apple-ios${MIN_IOS} -isysroot $SDKROOT -O2 -std=gnu99 -DRUBY_FUNCTION_NAME_STRING=__func__" \
    CXXFLAGS="-I$BUILD_PREFIX/include -arch $ARCH -target ${ARCH}-apple-ios${MIN_IOS} -isysroot $SDKROOT -O2" \
    LDFLAGS="-arch $ARCH -target ${ARCH}-apple-ios${MIN_IOS} -isysroot $SDKROOT -framework CoreFoundation" \
    PKG_CONFIG_LIBDIR="$PKG_CONFIG_LIBDIR" \
    ../configure \
        --host=aarch64-apple-ios \
        --build="$RBUILD" \
        --prefix="$BUILD_PREFIX" \
        --enable-install-static-library \
        --disable-shared \
        --with-static-linked-ext \
        --disable-rubygems \
        --disable-install-doc \
        --with-out-ext=fiddle,gdbm,win32ole,win32,syslog,pty,readline,io/console,bigdecimal \
        --without-gmp \
        --without-openssl \
        --disable-jit-support \
        --with-coroutine=arm64 \
        ac_cv_func_fork=no \
        ac_cv_func_vfork=no \
        ac_cv_func_execve=no \
        ac_cv_func_system=no \
        ac_cv_have_decl_environ=no \
        rb_cv_binary_elf=no \
        rb_cv_have_signbit=yes \
        ac_cv_header_sys_vnode_h=no \
        ac_cv_header_sys_sendfile_h=no \
        ac_cv_func_sendfile=no \
        ac_cv_func_getentropy=no \
        ac_cv_func_fdatasync=no
else
    echo "── Makefile already exists — skipping configure ──"
fi

# ── Build ────────────────────────────────────────────────────────────────────
# Skip if already built — re-running make triggers mjit_config.h rebuilds that
# fail on iOS cross-compile (host ruby can't load the aarch64-ios fake target).
if [ -f "$LIBDIR/libruby-static.a" ]; then
    echo "── libruby-static.a already in prefix — skipping core build ──"
    lipo -info "$LIBDIR/libruby-static.a"
else
    echo "── Building Ruby ($NPROC jobs) ──"
    # Build the static library target directly.
    # --with-static-linked-ext already baked all extensions into libruby-static.a.
    # Bundled gems (rbs, debug) are NOT needed and fail on iOS; skip them by
    # targeting libruby-static.a directly instead of the default `all` target.
    make -j"$NPROC" libruby-static.a 2>&1 | tee "$MKXPZ_DIR/ruby-build.log" | tail -20

    echo "── Installing Ruby headers + static lib ──"
    # Install only headers and static lib; skip bundled gems entirely.
    make install-nodoc DESTDIR= 2>/dev/null || true

    # Fallback: copy directly from the build tree if make install failed.
    mkdir -p "$LIBDIR" "$INCLUDEDIR"
    if [ ! -f "$LIBDIR/libruby-static.a" ]; then
        cp "$RUBY_BUILD/libruby-static.a" "$LIBDIR/"
    fi
    # Headers: source tree + arch-specific header
    if [ ! -d "$INCLUDEDIR/ruby" ]; then
        cp -r "$RUBY_SRC/include/ruby" "$INCLUDEDIR/"
        cp "$RUBY_SRC/include/ruby.h" "$INCLUDEDIR/"
    fi
    ARCH_INCL="$RUBY_BUILD/.ext/include/aarch64-ios"
    if [ -d "$ARCH_INCL" ]; then
        cp -r "$ARCH_INCL" "$INCLUDEDIR/ruby-arch"
    fi
fi

# ── Statically link real zlib + digest (md5/sha1/sha2) extensions ───────────
# libruby-static.a is Ruby's own "bare core, no extensions" embedding target
# (common.mk's INITOBJS = dmyext.o + dmyenc.o unconditionally for this exact
# target -- confirmed by inspecting the generated Makefile, not a
# misconfiguration of this script). Embedders are expected to compile each
# wanted ext/*/*.c themselves and call its Init_ function at Ruby startup.
# This project's compat layer had been hand-stubbing every C-extension-backed
# stdlib gap in Ruby preload (Timeout, Socket, etc.) for months without
# realizing libruby-static.a never had any ext/* linked in at all -- this
# section gives zlib and digest (MD5/SHA1/SHA2) their real, correct native
# implementations instead of another preload stub. Socket/OpenSSL/net-http
# deliberately stay as graceful-failure preload stubs (see mkxpz_bridge.mm) --
# real networking from imported games is an explicit product/privacy
# decision, not a build gap.
LIBRUBY_SYMS="$(nm "$LIBDIR/libruby-static.a" 2>/dev/null || true)"
if [[ "$LIBRUBY_SYMS" == *" T _Init_zlib"* ]]; then
    echo "── zlib/digest extensions already linked into libruby-static.a — skipping ──"
else
    echo "── Compiling real zlib + digest (md5/sha1/sha2) extensions ──"
    # Use the PERSISTENT installed headers ($INCLUDEDIR/ruby-arch), not
    # $RUBY_BUILD/.ext/include/aarch64-ios directly. The latter is only
    # populated as a side effect of `make` running in THIS exact $RUBY_BUILD
    # directory; the "already built, skip core build" branch above can leave
    # a freshly-reconfigured $RUBY_BUILD (e.g. after --clean, while an older
    # $LIBDIR/libruby-static.a from a prior run still exists) where `make`
    # never ran and this directory is empty. $INCLUDEDIR/ruby-arch is copied
    # from that same source during a successful build's install step (below)
    # and persists across --clean, so it's always in sync with whatever
    # libruby-static.a is currently installed at $LIBDIR.
    if [ ! -d "$INCLUDEDIR/ruby-arch/ruby" ]; then
        echo "❌  $INCLUDEDIR/ruby-arch missing -- run a full build-ruby.sh (without --clean-then-skip) first"
        exit 1
    fi
    EXTOBJ_DIR="$RUBY_BUILD/.runa-ext-objs"
    mkdir -p "$EXTOBJ_DIR"
    cd "$EXTOBJ_DIR"

    EXT_CC=(xcrun --sdk "$PLATFORM" clang)
    EXT_COMMON=(
        -I"$INCLUDEDIR/ruby-arch" -I"$RUBY_SRC/include" -I"$RUBY_SRC"
        -arch "$ARCH" -target "${ARCH}-apple-ios${MIN_IOS}" -isysroot "$SDKROOT"
        -O2 -std=gnu99 -DRUBY_FUNCTION_NAME_STRING=__func__ -DRUBY_EXPORT
    )

    "${EXT_CC[@]}" "${EXT_COMMON[@]}" \
        -DOS_CODE=OS_UNIX -DHAVE_CRC32_COMBINE -DHAVE_ADLER32_COMBINE \
        -c "$RUBY_SRC/ext/zlib/zlib.c" -o zlib.o

    "${EXT_CC[@]}" "${EXT_COMMON[@]}" -I"$RUBY_SRC/ext/digest" \
        -c "$RUBY_SRC/ext/digest/digest.c" -o digest.o

    "${EXT_CC[@]}" "${EXT_COMMON[@]}" \
        -I"$RUBY_SRC/ext/digest/md5" -I"$RUBY_SRC/ext/digest" \
        -c "$RUBY_SRC/ext/digest/md5/md5.c" -o md5.o
    "${EXT_CC[@]}" "${EXT_COMMON[@]}" \
        -I"$RUBY_SRC/ext/digest" -I"$RUBY_SRC/ext/digest/md5" \
        -c "$RUBY_SRC/ext/digest/md5/md5init.c" -o md5init.o

    "${EXT_CC[@]}" "${EXT_COMMON[@]}" \
        -I"$RUBY_SRC/ext/digest/sha1" -I"$RUBY_SRC/ext/digest" \
        -c "$RUBY_SRC/ext/digest/sha1/sha1.c" -o sha1.o
    "${EXT_CC[@]}" "${EXT_COMMON[@]}" \
        -I"$RUBY_SRC/ext/digest" -I"$RUBY_SRC/ext/digest/sha1" \
        -c "$RUBY_SRC/ext/digest/sha1/sha1init.c" -o sha1init.o

    # sha2.c needs -DRUBY for its own byte-order fallback (sha2.h checks
    # `#ifdef RUBY` to auto-derive BYTE_ORDER from WORDS_BIGENDIAN, which we
    # also don't define -- correctly defaults to little-endian for arm64).
    "${EXT_CC[@]}" "${EXT_COMMON[@]}" -DRUBY \
        -I"$RUBY_SRC/ext/digest/sha2" -I"$RUBY_SRC/ext/digest" \
        -c "$RUBY_SRC/ext/digest/sha2/sha2.c" -o sha2.o
    "${EXT_CC[@]}" "${EXT_COMMON[@]}" -DRUBY \
        -I"$RUBY_SRC/ext/digest" -I"$RUBY_SRC/ext/digest/sha2" \
        -c "$RUBY_SRC/ext/digest/sha2/sha2init.c" -o sha2init.o

    echo "── Appending extension objects into libruby-static.a ──"
    $AR -r "$LIBDIR/libruby-static.a" \
        zlib.o digest.o md5.o md5init.o sha1.o sha1init.o sha2.o sha2init.o
    $RANLIB "$LIBDIR/libruby-static.a" 2>/dev/null || echo "⚠️  ranlib failed on libruby-static.a -- archive symbol table may be stale"

    cd "$RUBY_BUILD"
    echo "── zlib + digest extensions linked into libruby-static.a ──"
fi

# ── ext/json (parser + generator), for mkxp-z patch #86 ────────────────────
# A game that bundles Ruby's own json.rb (one game ships
# `Ruby Library 3.0.0/`) requires json/ext/parser and json/ext/generator,
# which mkxp-z's Windows Ruby has built in. binding-mri.cpp registers these
# with ruby_init_ext, so they run only on that require. Init_parser and
# Init_generator are renamed because the names are too generic to link
# beside every other library in the app unprefixed.
LIBRUBY_SYMS="$(nm "$LIBDIR/libruby-static.a" 2>/dev/null || true)"
if [[ "$LIBRUBY_SYMS" == *" T _Init_json_ext_parser"* ]]; then
    echo "── json extension already linked into libruby-static.a — skipping ──"
else
    echo "── Compiling ext/json (parser + generator) ──"
    if [ ! -d "$INCLUDEDIR/ruby-arch/ruby" ]; then
        echo "❌  $INCLUDEDIR/ruby-arch missing -- run a full build-ruby.sh first"
        exit 1
    fi
    EXTOBJ_DIR="$RUBY_BUILD/.runa-ext-objs"
    mkdir -p "$EXTOBJ_DIR"
    cd "$EXTOBJ_DIR"

    JSON_CC=(xcrun --sdk "$PLATFORM" clang)
    JSON_COMMON=(
        -I"$INCLUDEDIR/ruby-arch" -I"$RUBY_SRC/include" -I"$RUBY_SRC"
        -I"$RUBY_SRC/ext/json/fbuffer"
        -arch "$ARCH" -target "${ARCH}-apple-ios${MIN_IOS}" -isysroot "$SDKROOT"
        -O2 -std=gnu99 -DRUBY_FUNCTION_NAME_STRING=__func__ -DRUBY_EXPORT
        -DHAVE_RUBY_ENCODING_H -DHAVE_RB_ENC_RAISE -DHAVE_RB_ENC_INTERNED_STR
    )
    "${JSON_CC[@]}" "${JSON_COMMON[@]}" -I"$RUBY_SRC/ext/json/parser" \
        -DInit_parser=Init_json_ext_parser \
        -c "$RUBY_SRC/ext/json/parser/parser.c" -o json_parser.o
    "${JSON_CC[@]}" "${JSON_COMMON[@]}" -I"$RUBY_SRC/ext/json/generator" \
        -DJSON_GENERATOR -DInit_generator=Init_json_ext_generator \
        -c "$RUBY_SRC/ext/json/generator/generator.c" -o json_generator.o

    $AR -r "$LIBDIR/libruby-static.a" json_parser.o json_generator.o
    $RANLIB "$LIBDIR/libruby-static.a" 2>/dev/null || echo "⚠️  ranlib failed on libruby-static.a -- archive symbol table may be stale"

    cd "$RUBY_BUILD"
    echo "── json extension linked into libruby-static.a ──"
fi

# ── Verify ───────────────────────────────────────────────────────────────────
STATIC_LIB="$BUILD_PREFIX/lib/libruby-static.a"
if [ -f "$STATIC_LIB" ]; then
    SIZE=$(du -sh "$STATIC_LIB" | cut -f1)
    echo ""
    echo "✅  Ruby spike complete!"
    echo "    $STATIC_LIB ($SIZE)"
    echo ""
    echo "    Verify iOS arm64 arch:"
    lipo -info "$STATIC_LIB"
    echo ""
    echo "    Next: make test-link  (compile test/test_ruby.c against this lib)"
else
    echo "❌  libruby-static.a not found — check ruby-build.log"
    exit 1
fi

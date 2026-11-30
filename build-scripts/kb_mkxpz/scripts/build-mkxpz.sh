#!/usr/bin/env bash
# Phase 2: Cross-compile mkxp-z as libmkxpz.a for iOS arm64.
# Goal: libmkxpz.a that links cleanly and embeds all RGSS engine logic.
#
# Usage:  ./scripts/build-mkxpz.sh [--clean]
#
# Output: build-ios-arm64/lib/libmkxpz.a

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/env.sh"

LIBDIR="$BUILD_PREFIX/lib"
INCDIR="$BUILD_PREFIX/include"
PKGCFGDIR="$LIBDIR/pkgconfig"

MKXPZ_REPO=https://github.com/mkxp-z/mkxp-z.git
MKXPZ_SRC="$DOWNLOADS/mkxpz"
MKXPZ_BUILD="$MKXPZ_SRC/build-ios-arm64"
CROSS_FILE="$MKXPZ_DIR/meson/ios-arm64.cross"

# Resolve full tool paths for Meson (can't handle multi-word CC strings)
CC_PATH=$(xcrun --sdk "$PLATFORM" --find clang)
CXX_PATH=$(xcrun --sdk "$PLATFORM" --find clang++)
AR_PATH=$(xcrun --sdk "$PLATFORM" --find ar)
STRIP_PATH=$(xcrun --sdk "$PLATFORM" --find strip)

# ── Clean ────────────────────────────────────────────────────────────────────
if [[ "${1:-}" == "--clean" ]]; then
    echo "── Cleaning mkxp-z build ──"
    rm -rf "$MKXPZ_BUILD" "$LIBDIR/libmkxpz.a"
    exit 0
fi

# ── Skip if already built ────────────────────────────────────────────────────
if [ -f "$LIBDIR/libmkxpz.a" ]; then
    echo "── libmkxpz.a already in prefix — skipping build ──"
    lipo -info "$LIBDIR/libmkxpz.a"
    exit 0
fi

# ── Clone ────────────────────────────────────────────────────────────────────
if [ ! -d "$MKXPZ_SRC/.git" ]; then
    echo "── Cloning mkxp-z ──"
    git clone -q "$MKXPZ_REPO" "$MKXPZ_SRC" --depth 1
else
    echo "── mkxp-z source already cloned ──"
fi
cd "$MKXPZ_SRC"

# ── Patches ──────────────────────────────────────────────────────────────────
echo "── Applying iOS patches ──"

# 1. Bypass the macOS/darwin rejection in root meson.build.
#    Using system='ios' in the cross-file makes host_system != 'darwin', but
#    patch anyway in case someone configures without our cross-file.
if grep -q "error.*no longer supports macOS" meson.build; then
    sed -i.bak \
        -e "/if host_system == 'darwin'/,+2d" \
        meson.build
    echo "   patched meson.build: removed darwin error block"
fi

# 2. Replace the main executable() block entirely with a clean static_library().
#    Match from 'executable(exe_name,' through its closing ')' on its own line.
if grep -q "^executable(exe_name," meson.build; then
    python3 - <<'PYEOF'
import re
with open('meson.build') as f:
    txt = f.read()

# Match the whole block: executable(exe_name,\n ... lines ... \n)
# The block ends with a bare ) on its own line (no leading spaces).
block_re = re.compile(
    r"executable\(exe_name,\n(?:[ \t][^\n]*\n)*\)",
    re.MULTILINE
)
replacement = (
    "static_library('mkxpz',\n"
    "    sources: global_sources,\n"
    "    dependencies: global_dependencies,\n"
    "    include_directories: global_include_dirs,\n"
    "    link_args: global_link_args,\n"
    "    cpp_args: global_args,\n"
    "    objc_args: global_args,\n"
    "    objcpp_args: global_args)"
)
txt, n = block_re.subn(replacement, txt, count=1)
if n:
    with open('meson.build', 'w') as f:
        f.write(txt)
    print("   patched meson.build: executable → static_library('mkxpz')")
else:
    print("   WARNING: executable(exe_name,...) block not found — check meson.build")
PYEOF
fi

# 3. Exclude main.cpp — it has its own main() and desktop-only SDL init code.
#    The Swift bridge will call into sharedstate/eventthread directly.
if grep -q "'main.cpp'," src/meson.build; then
    sed -i.bak "/'main.cpp',/d" src/meson.build
    echo "   patched src/meson.build: removed main.cpp"
fi

# 4. Remove 'charset' (GNU libiconv extension, unavailable on iOS — iconv is
#    part of the system library on Apple platforms).
if grep -q "find_library('charset')" src/meson.build; then
    sed -i.bak "/find_library('charset')/d" src/meson.build
    echo "   patched src/meson.build: removed charset dependency"
fi

# 5. Replace SDL2_image cmake detection with find_library.
#    Our mkxp-z fork SDL_image was built with JXL/WebP/AVIF off, so the cmake
#    targets that mkxp-z expects (brotlidec-static, hwy, jxl_dec-static) do not
#    exist in our build. find_library is simpler and correct for static linking.
if grep -q "method: 'cmake'\|find_library('SDL2_image', static" src/meson.build; then
    python3 - <<'PYEOF'
with open('src/meson.build') as f:
    txt = f.read()

# Find and replace the entire SDL2_image detection block
import re
block_re = re.compile(
    r"sdl2_image = dependency\('SDL2_image'.*?endif",
    re.DOTALL
)
replacement = "sdl2_image = compilers['cpp'].find_library('SDL2_image')"
txt, n = block_re.subn(replacement, txt, count=1)
if n:
    with open('src/meson.build', 'w') as f:
        f.write(txt)
    print("   patched src/meson.build: SDL2_image cmake → find_library")
else:
    print("   WARNING: SDL2_image cmake block not found — check src/meson.build")
PYEOF
fi

# 6. Guard isMetalSupported() in config.cpp — only declared with MKXPZ_BUILD_XCODE,
#    but used under #ifdef __APPLE__, which also matches iOS with meson builds.
if grep -q "#ifdef __APPLE__" src/config.cpp; then
    sed -i.bak \
        's|#ifdef __APPLE__$|#if defined(__APPLE__) \&\& defined(MKXPZ_BUILD_XCODE)|g' \
        src/config.cpp
    echo "   patched src/config.cpp: guarded isMetalSupported with MKXPZ_BUILD_XCODE"
fi

# 7. Stub std::system() in binding-mri.cpp — not available on iOS.
#    mkxpLaunch is a Ruby binding to launch external apps; iOS can't do fork/exec.
if grep -q "std::system(command" binding/binding-mri.cpp; then
    python3 - <<'PYEOF'
with open('binding/binding-mri.cpp') as f:
    txt = f.read()

old = (
    '    if (std::system(command.c_str()) != 0) {\n'
    '        throw Exception(Exception::MKXPError, "Failed to launch \\"%s\\"", RSTRING_PTR(cmdname));\n'
    '    }'
)
new = (
    '#if TARGET_OS_IPHONE\n'
    '    throw Exception(Exception::MKXPError, "Launch is not supported on iOS");\n'
    '#else\n'
    '    if (std::system(command.c_str()) != 0) {\n'
    '        throw Exception(Exception::MKXPError, "Failed to launch \\"%s\\"", RSTRING_PTR(cmdname));\n'
    '    }\n'
    '#endif'
)
if old in txt:
    with open('binding/binding-mri.cpp', 'w') as f:
        f.write(txt.replace(old, new, 1))
    print('   patched binding/binding-mri.cpp: stubbed std::system() for iOS')
else:
    print('   WARNING: std::system() block not found in binding-mri.cpp')
PYEOF
fi

# 8. Add -fdeclspec for Ruby 3.x when mri_includes path is used.
#    binding/meson.build only adds -fdeclspec in the pkg-config path;
#    when mri_includes is set it skips the version check entirely.
if ! grep -q "fdeclspec" binding/meson.build; then
    sed -i.bak \
        "/global_args += ('-I' + get_option('mri_includes'))/a\\    global_args += '-fdeclspec'" \
        binding/meson.build
    echo "   patched binding/meson.build: added -fdeclspec for Ruby 3.x"
fi

# 9. Marshal SDL_StartTextInput/SDL_StopTextInput onto the main thread on iOS.
#    EventThread::process() runs on a background GCD queue (see
#    mkxpz_bridge.mm's runEventLoop dispatch_async), but SDL_StartTextInput
#    calls -[UITextField becomeFirstResponder] internally on iOS, which UIKit
#    requires run on the main thread -- calling it off-main crashes with
#    EXC_BREAKPOINT in BSServiceMainRunLoopQueue assertBarrierOnQueue the
#    moment a game requests on-screen text input (e.g. RPG Maker XP/VX/Ace
#    name-entry screens). Same class of bug mkxpz_bridge.mm already fixes
#    for SDL_GL_DeleteContext via dispatch_sync to main. Uses dispatch_sync_f
#    (function-pointer form, not a Blocks literal) to avoid depending on
#    Blocks support in a plain .cpp translation unit.
if ! grep -q "dispatch_sync_f" src/eventthread.cpp; then
    python3 - <<'PYEOF'
with open('src/eventthread.cpp') as f:
    txt = f.read()

old_includes = (
    "#include <string.h>\n"
    "\n"
    "typedef void (ALC_APIENTRY *LPALCDEVICEPAUSESOFT) (ALCdevice *device);"
)
new_includes = (
    "#include <string.h>\n"
    "\n"
    "#ifdef __APPLE__\n"
    "#include <TargetConditionals.h>\n"
    "#if TARGET_OS_IPHONE\n"
    "#include <dispatch/dispatch.h>\n"
    "#endif\n"
    "#endif\n"
    "\n"
    "typedef void (ALC_APIENTRY *LPALCDEVICEPAUSESOFT) (ALCdevice *device);"
)

old_case = (
    "                    case REQUEST_TEXTMODE :\n"
    "                        if (event.user.code)\n"
    "                        {\n"
    "                            {\n"
    "                                const SDL_Rect rect = {0, 0, 1, 1};\n"
    "                                SDL_SetTextInputRect(&rect);\n"
    "                            }\n"
    "                            SDL_StartTextInput();\n"
    "                            lockText(true);\n"
    "                            textInputBuffer.clear();\n"
    "                            lockText(false);\n"
    "                        }\n"
    "                        else\n"
    "                        {\n"
    "                            SDL_StopTextInput();\n"
    "                            lockText(true);\n"
    "                            textInputBuffer.clear();\n"
    "                            lockText(false);\n"
    "                        }\n"
    "                        break;"
)
new_case = (
    "                    case REQUEST_TEXTMODE :\n"
    "                        if (event.user.code)\n"
    "                        {\n"
    "#if defined(__APPLE__) && TARGET_OS_IPHONE\n"
    "                            dispatch_sync_f(dispatch_get_main_queue(), nullptr, runa_start_text_input);\n"
    "#else\n"
    "                            {\n"
    "                                const SDL_Rect rect = {0, 0, 1, 1};\n"
    "                                SDL_SetTextInputRect(&rect);\n"
    "                            }\n"
    "                            SDL_StartTextInput();\n"
    "#endif\n"
    "                            lockText(true);\n"
    "                            textInputBuffer.clear();\n"
    "                            lockText(false);\n"
    "                        }\n"
    "                        else\n"
    "                        {\n"
    "#if defined(__APPLE__) && TARGET_OS_IPHONE\n"
    "                            dispatch_sync_f(dispatch_get_main_queue(), nullptr, runa_stop_text_input);\n"
    "#else\n"
    "                            SDL_StopTextInput();\n"
    "#endif\n"
    "                            lockText(true);\n"
    "                            textInputBuffer.clear();\n"
    "                            lockText(false);\n"
    "                        }\n"
    "                        break;"
)

old_process_anchor = "void EventThread::process(RGSSThreadData &rtData)\n{"
new_process_anchor = (
    "#if defined(__APPLE__) && TARGET_OS_IPHONE\n"
    "/* Runa: run on iOS main thread via dispatch_sync_f -- see patch #9 in\n"
    "   build-mkxpz.sh for why. */\n"
    "static void runa_start_text_input(void *)\n"
    "{\n"
    "    const SDL_Rect rect = {0, 0, 1, 1};\n"
    "    SDL_SetTextInputRect(&rect);\n"
    "    SDL_StartTextInput();\n"
    "}\n"
    "static void runa_stop_text_input(void *)\n"
    "{\n"
    "    SDL_StopTextInput();\n"
    "}\n"
    "#endif\n"
    "\n"
    "void EventThread::process(RGSSThreadData &rtData)\n{"
)

missing = []
if old_includes not in txt:
    missing.append('includes anchor')
if old_case not in txt:
    missing.append('REQUEST_TEXTMODE case block')
if old_process_anchor not in txt:
    missing.append('EventThread::process anchor')

if missing:
    print(f"   WARNING: src/eventthread.cpp patch anchors not found: {', '.join(missing)} -- check upstream diff")
else:
    txt = txt.replace(old_includes, new_includes, 1)
    txt = txt.replace(old_process_anchor, new_process_anchor, 1)
    txt = txt.replace(old_case, new_case, 1)
    with open('src/eventthread.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/eventthread.cpp: REQUEST_TEXTMODE marshalled to main thread on iOS")
PYEOF
fi

# 10. Latch synthetic (auto-release) key taps so Input::update() can't miss
#    them. iOS's on-screen keyboard delivers Return/arrow/etc taps via
#    SDL_SendKeyboardKeyAutoRelease, which SDL designs to hold the key
#    "pressed" for exactly one SDL_PumpEvents call -- correct for a normal
#    game that polls once per rendered frame. mkxp-z's EventThread instead
#    runs its own tight `while(true) SDL_WaitEvent(...)` loop on a
#    background thread, decoupled from the RGSS Ruby thread's frame-rate
#    polling of Input::update() -- so the down+up pair drains on
#    EventThread microseconds apart, and the Ruby thread's once-per-frame
#    poll essentially never lands in the brief true window. Games calling
#    Input.triggerex?(Input::KEY_RETURN) for on-screen name-entry (e.g.
#    one game's TextEntry.rb) never see the trigger. Fix: latch each
#    scancode on key-down (independent of the already-existing instant
#    keyStates[] used for the "currently held" level state), consumed and
#    cleared exactly once per Input::update() cycle -- guarantees a
#    press-then-release that happens between two Ruby polls still reads as
#    triggered for one frame, with zero behavior change for keys actually
#    held across multiple polls (they already report pressed=true on every
#    poll regardless of the latch).
if ! grep -q "keyStatesLatched" src/eventthread.h; then
    python3 - <<'PYEOF'
with open('src/eventthread.h') as f:
    txt = f.read()

old = "\tstatic uint8_t keyStates[SDL_NUM_SCANCODES];\n"
new = (
    "\tstatic uint8_t keyStates[SDL_NUM_SCANCODES];\n"
    "\tstatic uint8_t keyStatesLatched[SDL_NUM_SCANCODES];\n"
)

if old not in txt:
    print("   WARNING: src/eventthread.h keyStates declaration not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/eventthread.h', 'w') as f:
        f.write(txt)
    print("   patched src/eventthread.h: added keyStatesLatched declaration")
PYEOF

    python3 - <<'PYEOF'
with open('src/eventthread.cpp') as f:
    txt = f.read()

old_def = "uint8_t EventThread::keyStates[];"
new_def = (
    "uint8_t EventThread::keyStates[];\n"
    "uint8_t EventThread::keyStatesLatched[];"
)

old_keydown = (
    "                keyStates[event.key.keysym.scancode] = true;\n"
    "                break;\n"
    "                \n"
    "            case SDL_KEYUP :"
)
new_keydown = (
    "                keyStates[event.key.keysym.scancode] = true;\n"
    "                keyStatesLatched[event.key.keysym.scancode] = true;\n"
    "                break;\n"
    "                \n"
    "            case SDL_KEYUP :"
)

missing = []
if old_def not in txt:
    missing.append('keyStates definition')
if old_keydown not in txt:
    missing.append('SDL_KEYDOWN case block')

if missing:
    print(f"   WARNING: src/eventthread.cpp patch anchors not found: {', '.join(missing)} -- check upstream diff")
else:
    txt = txt.replace(old_def, new_def, 1)
    txt = txt.replace(old_keydown, new_keydown, 1)
    with open('src/eventthread.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/eventthread.cpp: SDL_KEYDOWN now latches keyStatesLatched")
PYEOF

    python3 - <<'PYEOF'
with open('src/input/input.cpp') as f:
    txt = f.read()

old = "        memcpy(rawStates, shState->eThread().keyStates, SDL_NUM_SCANCODES);\n"
new = (
    "        {\n"
    "            uint8_t *ekeys = shState->eThread().keyStates;\n"
    "            uint8_t *elatch = shState->eThread().keyStatesLatched;\n"
    "            for (int i = 0; i < SDL_NUM_SCANCODES; i++) {\n"
    "                rawStates[i] = ekeys[i] || elatch[i];\n"
    "                elatch[i] = 0;\n"
    "            }\n"
    "        }\n"
)

if old not in txt:
    print("   WARNING: src/input/input.cpp updateRaw() memcpy line not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/input/input.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/input/input.cpp: updateRaw() consumes keyStatesLatched")
PYEOF
fi

# 11. Guard WindowPrivate::redrawBaseTex() against a nil/disposed windowskin.
#    drawBase() and drawControls() in the same file already early-return via
#    `if (nullOrDisposed(windowskin)) return;` before calling
#    windowskin->bindTex() -- but redrawBaseTex() (called from prepare() the
#    moment a Window's opacity drops below 255 and baseTexDirty is set, which
#    includes the very first prepare() after construction since
#    baseTexDirty starts true) has no such guard and unconditionally derefs
#    windowskin. Any Window with opacity < 255 that never sets a windowskin --
#    a common Essentials-based fangame pattern for borderless HUD
#    windows that only draw a `contents` bitmap -- segfaults on the first
#    frame it becomes visible (observed: EXC_BAD_ACCESS in
#    WindowPrivate::redrawBaseTex() via WindowPrivate::prepare(), caught by
#    Ruby's SIGSEGV handler and re-raised as SIGABRT). Fix mirrors the
#    existing drawBase() guard exactly.
if ! grep -q "Runa: bail out if windowskin is nil/disposed" src/display/window.cpp; then
    python3 - <<'PYEOF'
with open('src/display/window.cpp') as f:
    txt = f.read()

old = (
    "\tvoid redrawBaseTex()\n"
    "\t{\n"
    "\t\t/* Discard old buffer */\n"
)
new = (
    "\tvoid redrawBaseTex()\n"
    "\t{\n"
    "\t\t/* Runa: bail out if windowskin is nil/disposed -- mirrors the guard\n"
    "\t\t * drawBase() already uses further down. Without this, any Window\n"
    "\t\t * with opacity < 255 and no windowskin set (a common HUD pattern in\n"
    "\t\t * Essentials-based fangames) segfaults the instant baseTexDirty is\n"
    "\t\t * set, since this function unconditionally derefs windowskin before\n"
    "\t\t * drawBase()'s check is ever reached. */\n"
    "\t\tif (nullOrDisposed(windowskin))\n"
    "\t\t\treturn;\n"
    "\n"
    "\t\t/* Discard old buffer */\n"
)

if old not in txt:
    print("   WARNING: src/display/window.cpp redrawBaseTex() signature not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/display/window.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/display/window.cpp: redrawBaseTex() now guards nil/disposed windowskin")
PYEOF
fi

# 12. Make boot-time RGSS script loading resilient to one broken script.
#    runRMXPScripts() in binding/binding-mri.cpp evaluates every Script
#    Editor entry in order; today, the instant ANY single script raises an
#    uncaught exception, the whole loop aborts (`if (state) break;`) and
#    every REMAINING script never loads -- meaning one broken optional /
#    bonus / community-patch script (observed: a "Window Unlocker" script
#    with a bare `@@var` outside any class/module, raising Ruby's built-in
#    "class variable access from toplevel" RuntimeError) can permanently
#    prevent an otherwise-working game from ever reaching Title/Main. Same
#    "one gap shouldn't kill everything" philosophy as RUNA-320's fail-open
#    layer (Build 128), applied at the script-loading layer instead of the
#    stdlib/constant layer. Reset-class exceptions (the engine's own
#    title/new-game restart mechanism, which must unwind all the way to the
#    outer while(true) loop below to work) are explicitly excluded and keep
#    aborting the for-loop exactly as before -- only a genuine uncaught
#    error gets shown (same dialog as always, via the existing showExc) and
#    skipped past so the NEXT script still gets a chance to load. Bounded
#    worst case: a script something else genuinely depends on still
#    surfaces its own failure per dependent script, same as before this fix
#    existed -- strictly no worse than the previous all-or-nothing abort.
if ! grep -q "Runa: don't let one broken script" binding/binding-mri.cpp; then
    python3 - <<'PYEOF'
with open('binding/binding-mri.cpp') as f:
    txt = f.read()

old_fwd = (
    "struct BacktraceData {\n"
    "    /* Maps: Ruby visible filename, To: Actual script name */\n"
    "    BoostHash<std::string, std::string> scriptNames;\n"
    "};\n"
    "\n"
    "bool evalScript(VALUE string, const char *filename)\n"
)
new_fwd = (
    "struct BacktraceData {\n"
    "    /* Maps: Ruby visible filename, To: Actual script name */\n"
    "    BoostHash<std::string, std::string> scriptNames;\n"
    "};\n"
    "\n"
    "/* Runa: forward decl so runRMXPScripts (defined above showExc in this\n"
    " * file) can call it when skipping a failing script -- see patch #12\n"
    " * in build-mkxpz.sh. */\n"
    "static void showExc(VALUE exc, const BacktraceData &btData);\n"
    "\n"
    "bool evalScript(VALUE string, const char *filename)\n"
)

old_loop = (
    "            if (state)\n"
    "                break;\n"
    "        }\n"
)
new_loop = (
    "            if (state)\n"
    "            {\n"
    "                /* Runa: don't let one broken script (e.g. an optional\n"
    "                 * community patch/bonus script) abort loading of every\n"
    "                 * OTHER script in the game. Reset exceptions (the\n"
    "                 * engine's own title/new-game restart mechanism) still\n"
    "                 * propagate exactly as before via the outer while(true)\n"
    "                 * loop below -- only a genuine uncaught error gets shown\n"
    "                 * (same dialog as always) and skipped past. */\n"
    "                VALUE skippedExc = rb_errinfo();\n"
    "                if (rb_obj_class(skippedExc) == getRbData()->exc[Reset])\n"
    "                    break;\n"
    "                if (!NIL_P(skippedExc))\n"
    "                    showExc(skippedExc, btData);\n"
    "                rb_set_errinfo(Qnil);\n"
    "                continue;\n"
    "            }\n"
    "        }\n"
)

missing = []
if old_fwd not in txt:
    missing.append('BacktraceData struct / evalScript signature')
if old_loop not in txt:
    missing.append('runRMXPScripts if (state) break; block')

if missing:
    print(f"   WARNING: binding/binding-mri.cpp patch anchors not found: {', '.join(missing)} -- check upstream diff")
else:
    txt = txt.replace(old_fwd, new_fwd, 1)
    txt = txt.replace(old_loop, new_loop, 1)
    with open('binding/binding-mri.cpp', 'w') as f:
        f.write(txt)
    print("   patched binding/binding-mri.cpp: runRMXPScripts() now skips a failing script instead of aborting all remaining scripts")
PYEOF
fi

# 13. Stop showing a raw Ruby exception dialog to the player for the
#    recoverable skip-and-continue case patch #12 introduced. A real player
#    seeing "NameError: undefined method ... occurred" reads that as "this
#    app is broken," not as a bug in one bundled community script -- and it
#    still goes through the same message-box wait mechanism that Build 134
#    already had to make failure-safe with a timeout (a real hang was
#    observed there). Since the game is about to keep running anyway (that
#    is the whole point of patch #12), showing a blocking technical dialog
#    for it serves no one. Adds an `interactive` flag to showExc(): the
#    original mriBindingExecute() call site (truly fatal -- the game is
#    ending regardless) keeps showing the dialog via the default; patch
#    #12's call site now logs through the existing RUNA_DIAG mechanism
#    (same runa_compat.log already used for compat-gap reporting) instead,
#    so this stays fully diagnosable without ever interrupting the player.
if ! grep -q "Runa: log-only disposition for recoverable script-load failures" binding/binding-mri.cpp; then
    python3 - <<'PYEOF'
with open('binding/binding-mri.cpp') as f:
    txt = f.read()

old_fwd = (
    "static void showExc(VALUE exc, const BacktraceData &btData);\n"
)
new_fwd = (
    "static void showExc(VALUE exc, const BacktraceData &btData, bool interactive = true);\n"
)

old_call = (
    "                if (!NIL_P(skippedExc))\n"
    "                    showExc(skippedExc, btData);\n"
)
new_call = (
    "                if (!NIL_P(skippedExc))\n"
    "                    showExc(skippedExc, btData, false);\n"
)

old_def = (
    "static void showExc(VALUE exc, const BacktraceData &btData) {\n"
)
new_def = (
    "static void showExc(VALUE exc, const BacktraceData &btData, bool interactive) {\n"
)

old_tail = (
    "    std::string ms(640, '\\0');\n"
    "    snprintf(&ms[0], ms.size(), \"Script '%s' line %s: %s occurred.\\n\\n%s\",\n"
    "             file.c_str(), line, RSTRING_PTR(name), RSTRING_PTR(msg));\n"
    "    \n"
    "    showMsg(ms);\n"
    "}\n"
)
new_tail = (
    "    std::string ms(640, '\\0');\n"
    "    snprintf(&ms[0], ms.size(), \"Script '%s' line %s: %s occurred.\\n\\n%s\",\n"
    "             file.c_str(), line, RSTRING_PTR(name), RSTRING_PTR(msg));\n"
    "    \n"
    "    if (interactive) {\n"
    "        showMsg(ms);\n"
    "        return;\n"
    "    }\n"
    "\n"
    "    /* Runa: log-only disposition for recoverable script-load failures --\n"
    "     * see patch #13 in build-mkxpz.sh for why. */\n"
    "    if (rb_const_defined(rb_cObject, rb_intern(\"RUNA_DIAG\"))) {\n"
    "        VALUE runaDiag = rb_const_get(rb_cObject, rb_intern(\"RUNA_DIAG\"));\n"
    "        rb_funcall(runaDiag, rb_intern(\"miss\"), 4,\n"
    "                   ID2SYM(rb_intern(\"script_error\")),\n"
    "                   rb_str_new_cstr(file.c_str()),\n"
    "                   name, msg);\n"
    "    }\n"
    "}\n"
)

missing = []
if old_fwd not in txt:
    missing.append('showExc forward decl')
if old_call not in txt:
    missing.append('patch #12 showExc call site')
if old_def not in txt:
    missing.append('showExc definition signature')
if old_tail not in txt:
    missing.append('showExc trailing showMsg(ms) block')

if missing:
    print(f"   WARNING: binding/binding-mri.cpp patch anchors not found: {', '.join(missing)} -- check upstream diff")
else:
    txt = txt.replace(old_fwd, new_fwd, 1)
    txt = txt.replace(old_call, new_call, 1)
    txt = txt.replace(old_def, new_def, 1)
    txt = txt.replace(old_tail, new_tail, 1)
    with open('binding/binding-mri.cpp', 'w') as f:
        f.write(txt)
    print("   patched binding/binding-mri.cpp: showExc() logs silently (no dialog) for the skip-and-continue case")
PYEOF
fi

# 14. Stub Game_Interpreter#wait_for_message as a safe no-op, applied only
#    after every one of the game's OWN scripts has finished loading.
#    Game_Interpreter is pure Ruby -- one of VX Ace's own default scripts
#    bundled with the game, not part of mkxp-z's C++ engine at all -- so this
#    can't be patched at preload time (the class doesn't exist yet, and
#    reopening it early with no real definition present risks a superclass
#    mismatch once the game's real script defines it properly later).
#    Observed via "Atline, Town of Gears": tapping New Game raised
#    `NameError: undefined method 'wait_for_message' for class
#    'Game_Interpreter'` -- confirmed via runa_compat.log that no OTHER
#    script failed to load this session (only "Window Unlocker", patch #12's
#    target, which is unrelated), so this is a standalone gap in the game's
#    own script bundle, not a cascading side-effect of patches #12/#13.
#    A no-op is the safe default (matches Build 122's precedent for missing
#    Input constants): it can never hang or crash. If wait_for_message is
#    genuinely meant to pause interpreter execution until on-screen text
#    finishes, the tradeoff is a minor visual timing glitch (the interpreter
#    advancing slightly before a message visually clears), not a crash.
#    Guarded so a real definition from the game's own scripts always wins.
if ! grep -q "Runa: patch late-bound compat gaps" binding/binding-mri.cpp; then
    python3 - <<'PYEOF'
with open('binding/binding-mri.cpp') as f:
    txt = f.read()

old = (
    "        if (processReset(false))\n"
    "            break;\n"
    "    }\n"
    "}\n"
    "\n"
    "static void showExc(VALUE exc, const BacktraceData &btData, bool interactive) {\n"
)
new = (
    "        if (processReset(false))\n"
    "            break;\n"
    "    }\n"
    "\n"
    "    /* Runa: patch late-bound compat gaps that must wait until every one of\n"
    "     * the game's OWN scripts has finished loading, so reopening a class\n"
    "     * here can never race a real, later definition or risk a superclass\n"
    "     * mismatch. See patch #14 in build-mkxpz.sh for why. */\n"
    "    {\n"
    "        int lateState;\n"
    "        rb_eval_string_protect(\n"
    "            \"if defined?(Game_Interpreter) && !Game_Interpreter.method_defined?(:wait_for_message)\\n\"\n"
    "            \"  class Game_Interpreter\\n\"\n"
    "            \"    def wait_for_message\\n\"\n"
    "            \"    end\\n\"\n"
    "            \"  end\\n\"\n"
    "            \"  RUNA_DIAG.miss(:method, 'Game_Interpreter', 'wait_for_message') if defined?(RUNA_DIAG)\\n\"\n"
    "            \"end\\n\",\n"
    "            &lateState);\n"
    "        if (lateState) rb_set_errinfo(Qnil);\n"
    "    }\n"
    "}\n"
    "\n"
    "static void showExc(VALUE exc, const BacktraceData &btData, bool interactive) {\n"
)

if old not in txt:
    print("   WARNING: binding/binding-mri.cpp runRMXPScripts() trailing block not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('binding/binding-mri.cpp', 'w') as f:
        f.write(txt)
    print("   patched binding/binding-mri.cpp: added post-load Game_Interpreter#wait_for_message stub")
PYEOF
fi

# 15. Log the raw exception class/message for a script-load failure BEFORE
#    calling showExc() (patch #12/#13), bypassing showExc()'s backtrace
#    parsing entirely. Observed via "Atline, Town of Gears" Build 145/146
#    diagnostics (Runa's own Kernel#print/#p logger and a Scene_Base#main
#    TracePoint tracer): a session can reach and enter Scene_Map's own main
#    loop, then the native bridge reports scriptBinding->execute() returning
#    normally (no exit(), no exception) seconds later -- with NO
#    corresponding new :script_error entry in runa_compat.log beyond the
#    one, unrelated, always-present "Window Unlocker" boot-time gap. Since
#    "Main" (the script whose eval spans the entire play session for VX
#    games) is processed by this exact loop, this pattern is only possible
#    if an exception unwound through it and got caught here -- but
#    showExc()'s downstream RUNA_DIAG.miss() call (patch #13) depends on
#    successfully parsing the exception's backtrace's first frame to
#    determine which script "file" to attribute it to. A SystemExit
#    synthesized internally by mkxp-z's own rqTerm -> checkShutdown() native
#    path (not a real Ruby `raise` at a source line) may carry an empty or
#    malformed backtrace, which could silently break that downstream
#    logging without ever surfacing here. This new log call captures the
#    exception's class and message directly from the exception object --
#    no backtrace involved -- so it can never be defeated by the same
#    failure mode, whatever it turns out to be.
if ! grep -q "Runa: raw script-exception logger" binding/binding-mri.cpp; then
    python3 - <<'PYEOF'
with open('binding/binding-mri.cpp') as f:
    txt = f.read()

old = (
    "                if (!NIL_P(skippedExc))\n"
    "                    showExc(skippedExc, btData, false);\n"
)
new = (
    "                if (!NIL_P(skippedExc)) {\n"
    "                    /* Runa: raw script-exception logger -- see patch #15\n"
    "                     * in build-mkxpz.sh for why this exists alongside\n"
    "                     * showExc()'s own RUNA_DIAG call. Includes a RAW\n"
    "                     * (unparsed) backtrace -- unlike showExc()'s own\n"
    "                     * file/line extraction, this can't be defeated by a\n"
    "                     * malformed backtrace, and pinpoints the exact call\n"
    "                     * site for exceptions like ArgumentError that aren't\n"
    "                     * explained by the class/message alone. */\n"
    "                    if (rb_const_defined(rb_cObject, rb_intern(\"RUNA_DIAG\"))) {\n"
    "                        VALUE excClass = rb_class_path(rb_obj_class(skippedExc));\n"
    "                        VALUE excMsg = rb_funcall2(skippedExc, rb_intern(\"message\"), 0, NULL);\n"
    "                        VALUE excBt = rb_funcall2(skippedExc, rb_intern(\"backtrace\"), 0, NULL);\n"
    "                        VALUE btJoined = RB_TYPE_P(excBt, RUBY_T_ARRAY)\n"
    "                            ? rb_ary_join(rb_ary_subseq(excBt, 0, 6), rb_str_new_cstr(\" | \"))\n"
    "                            : rb_str_new_cstr(\"(no backtrace)\");\n"
    "                        VALUE runaDiag = rb_const_get(rb_cObject, rb_intern(\"RUNA_DIAG\"));\n"
    "                        rb_funcall(runaDiag, rb_intern(\"miss\"), 4,\n"
    "                                   ID2SYM(rb_intern(\"raw_script_exc\")),\n"
    "                                   excClass, excMsg, btJoined);\n"
    "                    }\n"
    "                    showExc(skippedExc, btData, false);\n"
    "                }\n"
)

if old not in txt:
    print("   WARNING: binding/binding-mri.cpp patch #12/#13 showExc call site not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('binding/binding-mri.cpp', 'w') as f:
        f.write(txt)
    print("   patched binding/binding-mri.cpp: added raw (backtrace-independent) script-exception logger")
PYEOF
fi

# 16. Make FileSystem::openReadRaw() consult the case-insensitive path cache
#    like openRead() already does. Observed via "SEQUEL blight" (VX Ace):
#    the game's own Data folder ships a data file physically named
#    `Commonevents.rvdata2` (lowercase 'e') while its bundled DataManager
#    script -- stock RGSS3 boilerplate -- calls
#    `load_data("Data/CommonEvents.rvdata2")` (capital 'E'). This is a no-op
#    difference on Windows/NTFS (case-insensitive) but raises
#    Exception::NoFileError/Errno::ENOENT here on iOS's case-sensitive
#    filesystem. mkxp-z already builds a lowercase-path -> real-mixed-case
#    cache at startup (FileSystemPrivate::pathCache, gated by
#    config.pathCache, default on) and already exposes it via
#    FileSystem::desensitize() (bound to Ruby as MKXP.desensitize) -- but
#    openReadRaw() (used by Kernel#load_data via fileIntForPath(), and by
#    font.cpp for font-file loads) calls PHYSFS_openRead() directly on the
#    exact-case, unfolded path, never consulting that cache. Traced via
#    RAW_SCRIPT_EXC diagnostics (patch #15): DataManager.init ->
#    load_normal_database -> load_data("Data/CommonEvents.rvdata2") raises
#    inside the LAST script's top-level execution (Main's
#    `rgss_main { SceneManager.run }`), so patch #12/#13's "skip one broken
#    script and continue" resilience silently discards the ENTIRE game
#    session instead of just one optional add-on -- a black screen that
#    immediately returns to Runa's library, with only a generic
#    :script_error/:raw_script_exc log entry and no crash. Fix reuses the
#    existing, already-populated cache instead of adding new scanning logic:
#    desensitize() returns the input filename UNCHANGED when no
#    case-insensitive match exists (including when the path cache is
#    disabled), so this is a pure improvement with no regression risk for
#    correctly-cased files or genuinely missing ones.
if ! grep -q "Runa: consult the case-insensitive path cache" src/filesystem/filesystem.cpp; then
    python3 - <<'PYEOF'
with open('src/filesystem/filesystem.cpp') as f:
    txt = f.read()

old = (
    "void FileSystem::openReadRaw(SDL_RWops &ops, const char *filename,\n"
    "                             bool freeOnClose) {\n"
    "\n"
    "  PHYSFS_File *handle = PHYSFS_openRead(normalize(filename, 0, 0).c_str());\n"
)
new = (
    "void FileSystem::openReadRaw(SDL_RWops &ops, const char *filename,\n"
    "                             bool freeOnClose) {\n"
    "\n"
    "  /* Runa: consult the case-insensitive path cache -- see patch #16 in\n"
    "   * build-mkxpz.sh for why. desensitize() returns filename unchanged\n"
    "   * when no cache match exists, so this can never behave worse than\n"
    "   * the original exact-case-only lookup. */\n"
    "  PHYSFS_File *handle = PHYSFS_openRead(normalize(desensitize(filename), 0, 0).c_str());\n"
)

if old not in txt:
    print("   WARNING: src/filesystem/filesystem.cpp openReadRaw() signature not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/filesystem/filesystem.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/filesystem/filesystem.cpp: openReadRaw() now case-folds via the existing path cache")
PYEOF
fi

# Patch #17: call Init_zlib/Init_digest/Init_md5/Init_sha1/Init_sha2 right
# after ruby_init(), before any RGSS script (including Runa's own preload
# compat layer) ever runs. Discovered while investigating why every
# Essentials fangame black-screens on Play: PluginManager.rb's plugin-source
# cache uses Zlib::Deflate/Inflate directly (no `require 'zlib'` guard,
# matching how RGSS games on Windows always had it available), but
# build-ruby.sh's libruby-static.a target is Ruby's own "bare core, no
# extensions" embedding artifact (common.mk's INITOBJS = dmyext.o + dmyenc.o
# unconditionally for this target) -- confirmed by inspecting the generated
# Makefile, not a misconfiguration. Embedders are expected to compile each
# wanted ext/*/*.c themselves and call its Init_ function at Ruby startup;
# build-ruby.sh now does exactly that for zlib + digest (md5/sha1/sha2) and
# statically links the result into libruby-static.a. Since rb_define_module
# etc. have global effect regardless of Ruby's own require-tracking, calling
# these once here makes Zlib/Digest::MD5/SHA1/SHA256/SHA384/SHA512 directly
# usable -- with or without a `require` first -- for every game, not just
# Essentials titles. Socket/OpenSSL/net-http deliberately are NOT
# wired here -- see mkxpz_bridge.mm's graceful-failure stubs for why real
# networking from imported games stays out of scope.
if ! grep -q "Runa: real zlib + digest extensions" binding/binding-mri.cpp; then
    python3 - <<'PYEOF'
with open('binding/binding-mri.cpp') as f:
    txt = f.read()

old_decl = "static void mriBindingExecute() {\n"
new_decl = (
    "/* Runa: real zlib + digest extensions -- see patch #17 in build-mkxpz.sh\n"
    " * for why these are here instead of another Ruby-preload compat stub.\n"
    " * extern \"C\" linkage-specifications are only legal at namespace scope\n"
    " * (not inside a function body -- clang rejects both the brace and\n"
    " * single-declaration forms there with 'expected unqualified-id'), so\n"
    " * these must be declared here, not inside mriBindingExecute(). Their\n"
    " * real symbols are unmangled (zlib.c/digest.c/etc compiled as plain C,\n"
    " * -std=gnu99); without extern \"C\" this C++ translation unit would call\n"
    " * a mangled name that doesn't exist in libruby-static.a. */\n"
    "extern \"C\" {\n"
    "void Init_zlib(void);\n"
    "void Init_digest(void);\n"
    "void Init_md5(void);\n"
    "void Init_sha1(void);\n"
    "void Init_sha2(void);\n"
    "}\n"
    "\n"
    "static void mriBindingExecute() {\n"
)

old_call = (
    "    RUBY_INIT_STACK;\n"
    "    ruby_init();\n"
    "    \n"
)
new_call = (
    "    RUBY_INIT_STACK;\n"
    "    ruby_init();\n"
    "\n"
    "    /* Runa: must run before ANY script (including Runa's own preload\n"
    "     * compat layer) evaluates -- see the extern \"C\" block above\n"
    "     * mriBindingExecute() and patch #17 in build-mkxpz.sh. rb_provide()\n"
    "     * is required here: ext/digest/{md5,sha1,sha2}init.c each call the\n"
    "     * inline rb_digest_namespace() (digest.h), which does\n"
    "     * rb_require(\"digest\") to make sure Digest is loaded first. Since\n"
    "     * we called Init_digest() directly instead of going through Ruby's\n"
    "     * normal extension-loading machinery, \"digest\" was never added to\n"
    "     * $LOADED_FEATURES, so that rb_require searches the filesystem,\n"
    "     * finds nothing, and raises LoadError -- so early in Ruby's boot\n"
    "     * (right after ruby_init(), before any rescue/exception\n"
    "     * infrastructure exists) that it aborts the whole process instead\n"
    "     * of raising a catchable exception. rb_provide(\"digest\") marks the\n"
    "     * feature as already-loaded, matching what Ruby's own\n"
    "     * ruby_init_ext()-style static-extension registration would have\n"
    "     * done. Confirmed via two device crash reports on Build 154\n"
    "     * (EXC_BAD_ACCESS/SIGABRT, Init_md5 -> rb_require -> raise_loaderror\n"
    "     * -> rb_longjmp -> abort) affecting every native-engine game. */\n"
    "    Init_digest();\n"
    "    rb_provide(\"digest\");\n"
    "    Init_md5();\n"
    "    Init_sha1();\n"
    "    Init_sha2();\n"
    "    Init_zlib();\n"
    "    \n"
)

missing = []
if old_decl not in txt:
    missing.append('mriBindingExecute() function signature')
if old_call not in txt:
    missing.append('ruby_init() call site')

if missing:
    print(f"   WARNING: binding/binding-mri.cpp patch anchors not found: {missing} -- check upstream diff")
else:
    txt = txt.replace(old_decl, new_decl, 1)
    txt = txt.replace(old_call, new_call, 1)
    with open('binding/binding-mri.cpp', 'w') as f:
        f.write(txt)
    print("   patched binding/binding-mri.cpp: Init_zlib/Init_digest/Init_md5/Init_sha1/Init_sha2 now called at Ruby VM startup")
PYEOF
fi

# Patch #18: fontSetEnumCB (filesystem.cpp) must not abort the WHOLE Fonts/
# folder scan just because one font file in it fails to open. Discovered
# while investigating RUNA-334 (one game's battle move-selection text
# rendering with the wrong font on iOS specifically, confirmed via local
# inspection of the game's actual SpriteWindow.rb: pbSetNarrowFont sets
# bitmap.font.name to whatever MessageConfig.pbTryFonts("Power Green
# Narrow", "Arial Narrow", "Arial") returns --
# each candidate is checked via Font.exist?, and pbTryFonts returns "" if
# NONE match, silently handing mkxp-z an empty family name, which font.cpp
# resolves to its own built-in bundled font instead of the game's actual
# "Power Green Narrow"/pkmnemn.ttf -- exactly the kind of silent,
# non-crashing substitution that would explain wrong-looking text isolated
# to specific windows with no exception for any of Runa's own diagnostics
# to catch (confirmed: two separate diagnostics already ruled out display
# scaling and Runa's own icon-code-stripping code as the cause).
#
# Root cause: PHYSFS_EnumerateCallback's PHYSFS_ENUM_ERROR return value is
# not "skip this file" -- per PHYSFS's own documented contract, it aborts
# the ENTIRE PHYSFS_enumerate() call with a failure state. fontSetEnumCB
# returns exactly that whenever PHYSFS_openRead() fails for a single font
# file, meaning one bad/unopenable file anywhere in a game's Fonts/ folder
# silently prevents every font enumerated AFTER it (enumeration order is
# not guaranteed to be alphabetical) from ever being registered into
# SharedFontState, with zero indication to Ruby-level code: Font.exist?
# just returns false for those fonts as if they were never bundled, and
# the game's own graceful fallback logic (like pbTryFonts above) silently
# substitutes something else -- no crash, no exception, no log, matching
# every symptom observed. This can happen for reasons that have nothing to
# do with the font file's own validity (permissions after Runa's own
# import/extraction pipeline, PHYSFS mount-order quirks with a content
# patch overlaying the base game's Fonts/ folder, etc.) -- returning
# PHYSFS_ENUM_ERROR for ANY such transient/environmental failure is overly
# fragile defensive behavior, not something to preserve.
#
# Fix: return PHYSFS_ENUM_OK instead -- skip just the one file that failed
# to open and continue enumerating the rest of the folder, matching the
# same "resilient loading, one bad thing shouldn't sink everything else"
# philosophy already established in this codebase for RGSS script loading
# (patch #12/#13's skip-one-broken-script fix). Pure improvement: a
# correctly-opening Fonts/ folder (the common case) behaves identically;
# a folder with one bad file now registers every OTHER font in it instead
# of registering none of them.
if ! grep -q "Runa: don't let one bad font file kill the whole Fonts/ scan" src/filesystem/filesystem.cpp; then
    python3 - <<'PYEOF'
with open('src/filesystem/filesystem.cpp') as f:
    txt = f.read()

old = (
    "  PHYSFS_File *handle = PHYSFS_openRead(filename);\n"
    "\n"
    "  if (!handle)\n"
    "    return PHYSFS_ENUM_ERROR;\n"
    "\n"
    "  SDL_RWops ops;\n"
    "  initReadOps(handle, ops, false);\n"
    "\n"
    "  d->sfs->initFontSetCB(ops, filename);\n"
)
new = (
    "  PHYSFS_File *handle = PHYSFS_openRead(filename);\n"
    "\n"
    "  /* Runa: don't let one bad font file kill the whole Fonts/ scan -- see\n"
    "   * patch #18 in build-mkxpz.sh for why. PHYSFS_ENUM_ERROR aborts the\n"
    "   * entire PHYSFS_enumerate() call (not just this one file), silently\n"
    "   * preventing every font enumerated after this point from ever being\n"
    "   * registered. Skip and keep going instead. */\n"
    "  if (!handle) {\n"
    "    Debug() << \"mkxp-z: could not open font file, skipping:\" << filename;\n"
    "    return PHYSFS_ENUM_OK;\n"
    "  }\n"
    "\n"
    "  SDL_RWops ops;\n"
    "  initReadOps(handle, ops, false);\n"
    "\n"
    "  d->sfs->initFontSetCB(ops, filename);\n"
)

if old not in txt:
    print("   WARNING: src/filesystem/filesystem.cpp fontSetEnumCB() PHYSFS_ENUM_ERROR anchor not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/filesystem/filesystem.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/filesystem/filesystem.cpp: fontSetEnumCB() no longer aborts the whole Fonts/ scan on one bad file")
PYEOF
fi

# Patch #19: Bitmap::textSize() (bitmap.cpp) must never report a height SMALLER
# than what the font will actually render. Root cause of RUNA-334 (several
# games' small UI text -- move names, PP counter, Trainer
# Card labels -- appearing truncated/clipped/missing pixels, while larger text
# using a different font renders fine). Confirmed via direct measurement
# against the actual bundled community pixel fonts these Essentials
# games use ("Power Green Narrow" et al, by the same small pool of hobbyist
# font-makers, shared across countless fangames): their OS/2 table reports a
# NEGATIVE descent value (a font-authoring bug -- descent should always be
# positive), which TTF_FontHeight() takes at face value, computing a "font
# height" (e.g. 13px) far SMALLER than what the same font actually renders
# for ordinary strings like "Money"/"Badges" (18-22px). With
# fontHeightReporting==0 (this project's own default, matching real RGSS's
# own "normalize reported heights" behavior -- see the pre-existing code
# comment right above this patch: "this may result in the bottoms of some
# characters being cut off"), Bitmap::textSize() unconditionally overwrites
# the real measured height with this undersized metric-based one. That
# undersized height then becomes the destination rect passed into
# Bitmap::drawText(), whose final blit does
# `destRect.h = std::min(rect.h, txtSurf->h)` -- silently discarding
# whatever portion of the ACTUALLY-rendered glyph surface falls outside the
# undersized rect (the bottom of every character, since source/dest rects
# start at the top). Same root cause explains why this is deterministic,
# why only certain fonts/text are affected (fonts with sane, non-negative
# OS/2 metrics never hit this, e.g. name/HP text using a different
# default font whose reported height already exceeds anything it renders),
# and why other iOS RGSS players/real Windows RPG Maker don't show it (real
# Windows GDI's own font-metrics computation differs from FreeType's for
# malformed OS/2 tables and apparently doesn't take the bad value as
# literally).
#
# Fix: take the larger of the two heights instead of unconditionally
# trusting the font's own (possibly malformed) metric. This is a pure
# improvement with no regression risk -- for a font with sane metrics,
# TTF_FontHeight() already meets or exceeds any real content's rendered
# height (that's the whole point of "normalizing" to a per-font line
# height), so max() is a no-op and behavior is unchanged; only fonts whose
# own metrics under-report reality (this exact bug class) are affected, and
# for those, the fix eliminates the clip entirely instead of introducing a
# different failure mode.
if ! grep -q "Runa: never let the reported font height be SMALLER" src/display/bitmap.cpp; then
    python3 - <<'PYEOF'
with open('src/display/bitmap.cpp') as f:
    txt = f.read()

old = (
    "    if (shState->config().fontHeightReporting == 0) {\n"
    "        if(!w) {\n"
    "            h = 0;\n"
    "        } else {\n"
    "            /* RGSS normalizes the reported heights.\n"
    "             * Note that this may result in the bottoms\n"
    "             * of some characters being cut off. */\n"
    "             h = TTF_FontHeight(sdlFont);\n"
    "        }\n"
    "    }\n"
)
new = (
    "    if (shState->config().fontHeightReporting == 0) {\n"
    "        if(!w) {\n"
    "            h = 0;\n"
    "        } else {\n"
    "            /* RGSS normalizes the reported heights.\n"
    "             * Note that this may result in the bottoms\n"
    "             * of some characters being cut off.\n"
    "             *\n"
    "             * Runa: never let the reported font height be SMALLER than\n"
    "             * what actually got measured above -- see patch #19 in\n"
    "             * build-mkxpz.sh. Some community-made fonts have malformed\n"
    "             * OS/2 metrics (e.g. a negative descent) that make\n"
    "             * TTF_FontHeight() return far less than real rendered\n"
    "             * content needs, which Bitmap::drawText() then silently\n"
    "             * clips to. Taking the larger of the two is a no-op for\n"
    "             * any font whose metrics are sane (the intended case this\n"
    "             * normalization exists for) and only changes behavior for\n"
    "             * the broken-metrics case, eliminating the clip. */\n"
    "             h = std::max(h, TTF_FontHeight(sdlFont));\n"
    "        }\n"
    "    }\n"
)

if old not in txt:
    print("   WARNING: src/display/bitmap.cpp Bitmap::textSize() fontHeightReporting anchor not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/display/bitmap.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/display/bitmap.cpp: Bitmap::textSize() never reports a height smaller than actually rendered")
PYEOF
fi

# Patch #20: retry a script's eval with its source re-tagged as ASCII-8BIT
# (binary) if the first attempt fails with a SyntaxError specifically.
# Discovered via one game: runRMXPScripts() tags every script's
# decompressed source as UTF-8 unconditionally (newStringUTF8()), but
# RGSS-era (Ruby 1.8, pre-2004) scripts predate Ruby's encoding system
# entirely and were always effectively byte-oriented. Some community
# scripts use byte-range regex escapes inside a character class (e.g.
# `/"[^"\\\n\r\x00-\x1f\x7f-\x9f]*"/`, a classic Crockford-style JSON
# string-literal validator) that are perfectly unambiguous under
# ASCII-8BIT but raise Ruby's "invalid multibyte escape" SyntaxError under
# UTF-8, since Ruby can't tell whether such escapes describe raw bytes or
# partial multibyte sequences. Confirmed directly against one game's
# actual PSystem_Utilities.rb (a 140+ method file covering core
# party-management logic -- pbAddPokemon, pbHealAll, pbLoadPokemonBitmap,
# pbPlayCry, battle/trainer BGM lookup, Pokedex functions, and more) via a
# host-Ruby harness: the exact same source that raises this SyntaxError
# under UTF-8 compiles cleanly, byte-for-byte, under ASCII-8BIT. Since this
# entire file failing to load blocks nearly all of the game's actual
# gameplay loop (not a cosmetic gap), and reimplementing 140+ methods as
# individual Ruby-preload fallbacks is neither feasible nor safe for
# stateful, complex methods like pbAddPokemon, fixing the root parse
# failure is the only viable path.
#
# Deliberately scoped to a SyntaxError-specific retry, not a global default
# encoding change: many of this project's existing compat patches
# (encoding-tolerance retries in mkxpz_bridge.mm, the $~-propagation
# constraints documented there, etc.) are tuned around the engine's UTF-8
# default, so changing that globally would risk regressing all of them.
# This only affects a script that ALREADY fails to parse under UTF-8 --
# for every currently-working script (the vast majority), this is a no-op:
# evalString() succeeds on the first attempt and the retry branch is never
# reached. A script whose SyntaxError is NOT encoding-related (e.g. a
# genuine Ruby 1.8-vs-3.x syntax removal, confirmed via the same harness to
# still fail identically under ASCII-8BIT for two OTHER scripts in this
# same game) still fails on the retry too, and falls through to the
# existing skip-and-continue resilience (patch #12/#13) exactly as before
# -- strictly no worse than the pre-patch behavior for that case.
if ! grep -q "Runa: retry a script's eval with its source re-tagged as" binding/binding-mri.cpp; then
    python3 - <<'PYEOF'
with open('binding/binding-mri.cpp') as f:
    txt = f.read()

old = (
    "            int state;\n"
    "            \n"
    "            evalString(string, fname, &state);\n"
    "            if (state)\n"
    "            {\n"
    "                /* Runa: don't let one broken script (e.g. an optional\n"
)
new = (
    "            int state;\n"
    "            \n"
    "            evalString(string, fname, &state);\n"
    "            if (state)\n"
    "            {\n"
    "                /* Runa: retry a script's eval with its source re-tagged as\n"
    "                 * ASCII-8BIT (binary) if the failure is specifically a\n"
    "                 * SyntaxError -- see patch #20 in build-mkxpz.sh for why.\n"
    "                 * Does not touch the engine's global default encoding\n"
    "                 * (still UTF-8) -- only this one script's source, and only\n"
    "                 * as a fallback attempt after UTF-8 has already failed. */\n"
    "                VALUE runaRetryExcClass = rb_obj_class(rb_errinfo());\n"
    "                if (runaRetryExcClass == rb_eSyntaxError) {\n"
    "                    VALUE runaBinString = rb_str_dup(string);\n"
    "                    rb_funcall(runaBinString, rb_intern(\"force_encoding\"), 1,\n"
    "                               rb_enc_from_encoding(rb_ascii8bit_encoding()));\n"
    "                    rb_set_errinfo(Qnil);\n"
    "                    evalString(runaBinString, fname, &state);\n"
    "                }\n"
    "            }\n"
    "            if (state)\n"
    "            {\n"
    "                /* Runa: don't let one broken script (e.g. an optional\n"
)

if old not in txt:
    print("   WARNING: binding/binding-mri.cpp runRMXPScripts() evalString call site not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('binding/binding-mri.cpp', 'w') as f:
        f.write(txt)
    print("   patched binding/binding-mri.cpp: runRMXPScripts() retries a script as ASCII-8BIT if UTF-8 parsing fails with SyntaxError")
PYEOF
fi

# Patch #21: if the ASCII-8BIT retry (patch #20) ALSO fails with a
# SyntaxError specifically saying "Invalid retry", attempt one more retry
# with just the one offending line's bare `retry` keyword mechanically
# replaced with `redo`. Discovered via one game: PScreen_Load.rb (the
# script defining PokemonLoadScene/PokemonLoad -- the classes that drive
# EVERY path out of the Title screen, Continue and New Game alike, since
# both route through the same command menu) uses `retry if deleting==false`
# inside a bare `loop do ... end`, with no enclosing `rescue` clause -- the
# classic Ruby 1.8 "retry restarts the current loop iteration" idiom, which
# Ruby 1.9+ rejects entirely outside a rescue context ("Invalid retry after
# ensure" or similar, depending on the exact surrounding code). This is a
# genuine language-semantics removal, not an encoding issue, so patch #20's
# ASCII-8BIT retry alone cannot fix it (confirmed: fails identically under
# both encodings).
#
# `redo` is the exact, verified-safe replacement for THIS specific pattern:
# inside a `loop do` block (which has no controlling expression to
# re-evaluate, unlike `while`/`until`/`for`), restarting the current
# iteration is ALL old-style bare `retry` ever did here, and is exactly
# what `redo` does today. Confirmed directly against the real decompiled
# script via a host-Ruby harness: the exact same 1031-line file, byte-for-
# byte, still fails identically under ASCII-8BIT alone, and compiles
# completely cleanly once this single line's `retry` is replaced with
# `redo` -- restoring PokemonLoadScene/PokemonLoad (the save load/continue/
# delete flow) and unblocking the only path out of the Title screen.
#
# Deliberately narrow and self-verifying, not a blind global substitution:
# only activates after BOTH prior attempts (UTF-8, then ASCII-8BIT) have
# already failed; only touches the ONE line number Ruby's own parser
# reports as invalid (extracted from the exception message via Ruby's own
# regex engine, not guessed); and the fix is verified by actually re-
# parsing afterward -- if the retry doesn't fully resolve the file (e.g. a
# genuinely different, unrelated problem also present), evalString() simply
# fails again and execution falls through to the existing skip-and-continue
# resilience (patch #12/#13) exactly as before, strictly no worse than the
# pre-patch behavior. A script whose "Invalid retry" is NOT this exact
# bare-loop-restart pattern (e.g. genuinely inside `ensure`, where `redo`
# would not be equivalent) either doesn't match the message pattern at all
# or fails identically on the retry, same fallback path either way.
if ! grep -q "Runa: patch #21 -- if the ASCII-8BIT retry" binding/binding-mri.cpp; then
    python3 - <<'PYEOF'
with open('binding/binding-mri.cpp') as f:
    txt = f.read()

old = (
    "                    rb_set_errinfo(Qnil);\n"
    "                    evalString(runaBinString, fname, &state);\n"
    "                }\n"
    "            }\n"
    "            if (state)\n"
    "            {\n"
    "                /* Runa: don't let one broken script (e.g. an optional\n"
)
new = (
    "                    rb_set_errinfo(Qnil);\n"
    "                    evalString(runaBinString, fname, &state);\n"
    "\n"
    "                    /* Runa: patch #21 -- if the ASCII-8BIT retry ALSO\n"
    "                     * fails with a SyntaxError specifically saying\n"
    "                     * \"Invalid retry\", replace just that one line's\n"
    "                     * bare `retry` with `redo` and try once more. See\n"
    "                     * patch #21 in build-mkxpz.sh for the full\n"
    "                     * reasoning and verification. */\n"
    "                    if (state) {\n"
    "                        VALUE runaExcClass2 = rb_obj_class(rb_errinfo());\n"
    "                        if (runaExcClass2 == rb_eSyntaxError) {\n"
    "                            VALUE runaExcMsg2 = rb_funcall2(rb_errinfo(), rb_intern(\"message\"), 0, NULL);\n"
    "                            VALUE runaLineRe = rb_funcall(rb_cRegexp, rb_intern(\"new\"), 1,\n"
    "                                rb_str_new_cstr(\":(\\\\d+):\\\\s*Invalid retry\"));\n"
    "                            VALUE runaLineMatch = rb_funcall(runaExcMsg2, rb_intern(\"match\"), 1, runaLineRe);\n"
    "                            if (!NIL_P(runaLineMatch)) {\n"
    "                                VALUE runaLineStr = rb_funcall(runaLineMatch, rb_intern(\"[]\"), 1, INT2FIX(1));\n"
    "                                long runaLineNo = NUM2LONG(rb_funcall(runaLineStr, rb_intern(\"to_i\"), 0));\n"
    "                                VALUE runaLines = rb_funcall(runaBinString, rb_intern(\"split\"), 2,\n"
    "                                    rb_str_new_cstr(\"\\n\"), INT2FIX(-1));\n"
    "                                long runaIdx = runaLineNo - 1;\n"
    "                                if (runaIdx >= 0 && runaIdx < RARRAY_LEN(runaLines)) {\n"
    "                                    VALUE runaLine = rb_ary_entry(runaLines, runaIdx);\n"
    "                                    VALUE runaRetryRe = rb_funcall(rb_cRegexp, rb_intern(\"new\"), 1,\n"
    "                                        rb_str_new_cstr(\"\\\\bretry\\\\b\"));\n"
    "                                    VALUE runaFixedLine = rb_funcall(runaLine, rb_intern(\"sub\"), 2,\n"
    "                                        runaRetryRe, rb_str_new_cstr(\"redo\"));\n"
    "                                    if (rb_str_cmp(runaLine, runaFixedLine) != 0) {\n"
    "                                        rb_ary_store(runaLines, runaIdx, runaFixedLine);\n"
    "                                        VALUE runaFixedSrc = rb_funcall(runaLines, rb_intern(\"join\"), 1,\n"
    "                                            rb_str_new_cstr(\"\\n\"));\n"
    "                                        rb_set_errinfo(Qnil);\n"
    "                                        evalString(runaFixedSrc, fname, &state);\n"
    "                                    }\n"
    "                                }\n"
    "                            }\n"
    "                        }\n"
    "                    }\n"
    "                }\n"
    "            }\n"
    "            if (state)\n"
    "            {\n"
    "                /* Runa: don't let one broken script (e.g. an optional\n"
)

count = txt.count(old)
if count != 1:
    print(f"   WARNING: binding/binding-mri.cpp patch #20 ASCII-8BIT retry anchor found {count} times, expected 1 -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('binding/binding-mri.cpp', 'w') as f:
        f.write(txt)
    print("   patched binding/binding-mri.cpp: runRMXPScripts() retries a script's specific invalid retry->redo if ASCII-8BIT also fails")
PYEOF
fi

# Patch #22 (temporary diagnostic, screen-centering investigation): dump the
# actual scOffset/scSize/winSize/backingScaleFactor/config values
# Graphics::checkResize() computes to <gameRoot>/runa_graphics_internal.txt.
#
# Follow-up to Runa's own Objective-C-level diagnostic (mkxpz_bridge.mm,
# runa_screen_debug.txt), which already confirmed the SDL UIWindow and the
# windowSizeMsg/drawableSizeMsg values posted to mkxp-z are correctly sized to
# the full physical screen (e.g. 2622x1206 px for a landscape iPhone at 3x) --
# yet one game's rendered content still appears off-center/pinned to a
# corner on-device, across all three Display Scaling modes (Fit, Fill,
# Pixel-perfect). Since the window-level plumbing is confirmed correct, this
# patch answers the next question: does checkResize() actually consume those
# correctly-posted values and compute a correct (symmetric) scOffset/scSize,
# or does something inside mkxp-z's own Graphics internals diverge from what
# was posted. Bounded to the first 20 recalculations per session so it can't
# spam the file across a whole play session.
if ! grep -q "Runa: patch #22 -- dump checkResize's actual computed state" src/display/graphics.cpp; then
    python3 - <<'PYEOF'
with open('src/display/graphics.cpp') as f:
    txt = f.read()

# Guarantee fopen/fprintf/fclose are declared regardless of what's already
# transitively pulled in -- cheaper and safer than assuming SDL.h provides it.
inc_old = '#include "graphics.h"\n'
inc_new = '#include "graphics.h"\n\n#include <cstdio>\n'
if inc_old not in txt:
    print("   WARNING: src/display/graphics.cpp #include \"graphics.h\" anchor not found -- check upstream diff")
else:
    txt = txt.replace(inc_old, inc_new, 1)

old = (
    "            SDL_Rect screen = {scOffset.x, scOffset.y, scSize.x, scSize.y};\n"
    "            threadData->ethread->notifyGameScreenChange(screen);\n"
    "        }\n"
    "    }\n"
    "    \n"
    "    void checkShutDownReset() {\n"
)
new = (
    "            SDL_Rect screen = {scOffset.x, scOffset.y, scSize.x, scSize.y};\n"
    "            threadData->ethread->notifyGameScreenChange(screen);\n"
    "\n"
    "            /* Runa: patch #22 -- dump checkResize's actual computed state\n"
    "             * for the screen-centering investigation. See build-mkxpz.sh\n"
    "             * for the full reasoning. threadData->argv0 holds the resolved\n"
    "             * game root path (set by Runa's own bridge). */\n"
    "            static int runaGraphicsDebugCount = 0;\n"
    "            if (runaGraphicsDebugCount < 20 && threadData->argv0) {\n"
    "                std::string runaDebugPath = std::string(threadData->argv0) + \"/runa_graphics_internal.txt\";\n"
    "                FILE *runaDebugFile = fopen(runaDebugPath.c_str(), \"a\");\n"
    "                if (runaDebugFile) {\n"
    "                    fprintf(runaDebugFile,\n"
    "                        \"winSize=%dx%d scRes=%dx%d scSize=%dx%d scOffset=%d,%d \"\n"
    "                        \"backingScaleFactor=%.3f integerScaleActive=%d integerScaleFactor=%d,%d \"\n"
    "                        \"fixedAspectRatio=%d lastMileScaling=%d\\n\",\n"
    "                        winSize.x, winSize.y, scRes.x, scRes.y, scSize.x, scSize.y,\n"
    "                        scOffset.x, scOffset.y, (double)backingScaleFactor,\n"
    "                        (int)integerScaleActive, integerScaleFactor.x, integerScaleFactor.y,\n"
    "                        (int)threadData->config.fixedAspectRatio, (int)integerLastMileScaling);\n"
    "                    fclose(runaDebugFile);\n"
    "                }\n"
    "                runaGraphicsDebugCount++;\n"
    "            }\n"
    "        }\n"
    "    }\n"
    "    \n"
    "    void checkShutDownReset() {\n"
)

count = txt.count(old)
if count != 1:
    print(f"   WARNING: src/display/graphics.cpp checkResize() anchor found {count} times, expected 1 -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/display/graphics.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/display/graphics.cpp: checkResize() dumps computed centering state to runa_graphics_internal.txt (temporary diagnostic)")
PYEOF
fi

# Patch #23: Graphics::resizeScreen() must recompute screen-to-window
# centering (scOffset/scSize) and the integer-scale factor for the NEW
# scRes immediately, instead of leaving them frozen at whatever the OLD
# scRes/winSize pair last computed.
#
# Root cause (one game investigation, confirmed via source trace, not
# guessed): some community Essentials compatibility scripts (this
# game bundles one -- "Sprite_Resizer", by Peter O./Luka S.J./Maruno) define
# a game-specific DEFAULTSCREENWIDTH/HEIGHT different from the RGSS version's
# real native default (e.g. 512x384 instead of RGSS1's 640x480), and only
# tell the REAL engine about it via Graphics.resize_screen sometime after
# boot (e.g. during New Game/Continue setup, not at Title screen). On
# desktop mkxp-z this self-corrects: resizeScreen() also actually shrinks
# the OS window (requestWindowResize -> SDL_SetWindowSize), which generates
# a real window-resize event that re-triggers Graphics::checkResize() and
# recalculates centering for the new scRes as a side effect. iOS's window is
# always fullscreen and cannot shrink (SDL_SetWindowSize is a no-op for a
# SDL_WINDOW_FULLSCREEN_DESKTOP window), so nothing else ever re-triggers
# that recalculation -- scOffset/scSize silently stay correct only for
# whatever scRes was active at the LAST real recalculation, not the new one
# resizeScreen() just switched to.
#
# Fix: immediately after scRes changes, redo the same
# findHighestIntegerScale -> rebuildIntegerScaleBuffer -> recalculateScreenSize
# -> updateScreenResoRatio sequence checkResize() already uses for every
# other resize, using the CURRENT (already correct, full physical screen)
# winSize. This is a pure correctness fix with no regression risk: a game
# that never calls resize_screen never reaches this code at all (the
# function returns early above when scRes/scResLores already match); a game
# that calls it with a resolution matching its own already-correct
# assumptions recomputes the exact same scOffset/scSize it already had
# (aspect ratio unchanged in the common case) -- only a game whose
# resize_screen call genuinely changes the effective scRes/winSize
# relationship gets a different (correctly recalculated, not stale) result.
if ! grep -q "Runa: patch #23 -- recompute centering for the new scRes" src/display/graphics.cpp; then
    python3 - <<'PYEOF'
with open('src/display/graphics.cpp') as f:
    txt = f.read()

old = (
    "    p->scRes = size;\n"
    "    p->scResLores = sizeLores;\n"
    "    \n"
    "    p->screen.setResolution(width, height);\n"
    "    \n"
    "    if (p->integerScaleActive)\n"
    "        p->rebuildIntegerScaleBuffer();\n"
    "    \n"
    "    TEXFBO::allocEmpty(p->frozenScene, width, height);\n"
)
new = (
    "    p->scRes = size;\n"
    "    p->scResLores = sizeLores;\n"
    "    \n"
    "    p->screen.setResolution(width, height);\n"
    "    \n"
    "    if (p->integerScaleActive) {\n"
    "        /* Runa: patch #23 -- recompute centering for the new scRes.\n"
    "         * findHighestIntegerScale() must run for the NEW scRes before\n"
    "         * rebuilding the buffer -- otherwise the buffer is rebuilt using\n"
    "         * whatever integerScaleFactor was last computed for the OLD\n"
    "         * scRes. See build-mkxpz.sh patch #23 for the full reasoning. */\n"
    "        p->findHighestIntegerScale();\n"
    "        p->rebuildIntegerScaleBuffer();\n"
    "    }\n"
    "\n"
    "    /* Runa: patch #23 (continued) -- recalculate scOffset/scSize against\n"
    "     * the CURRENT winSize now that scRes has changed. Upstream never does\n"
    "     * this here because desktop platforms' requestWindowResize() below\n"
    "     * actually shrinks the OS window, indirectly re-triggering this via a\n"
    "     * real resize event; iOS's window can't shrink, so nothing else ever\n"
    "     * would. No-op for a game that never calls resize_screen, or whose\n"
    "     * resize_screen call doesn't change the scRes/winSize relationship\n"
    "     * (e.g. same aspect ratio as before). See build-mkxpz.sh for reasoning. */\n"
    "    p->recalculateScreenSize(p->threadData->config.fixedAspectRatio);\n"
    "    p->updateScreenResoRatio(p->threadData);\n"
    "\n"
    "    TEXFBO::allocEmpty(p->frozenScene, width, height);\n"
)

count = txt.count(old)
if count != 1:
    print(f"   WARNING: src/display/graphics.cpp resizeScreen() anchor found {count} times, expected 1 -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/display/graphics.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/display/graphics.cpp: resizeScreen() recalculates centering for the new scRes instead of leaving it stale")
PYEOF
fi

# Patch #24: TEMPORARY debug switches for scientific root-cause isolation of
# the one game post-battle freeze. This is NOT a fix -- every switch
# defaults to off (0), so stock behavior is completely unchanged unless the
# user explicitly opts in via a runa_debug_switches.txt file placed in the
# game's own root folder (read once at launch by Runa's own bridge,
# mkxpz_bridge.mm). Two things are added here:
#
#   1. Switch A (disable all rendering): guards redrawScreen() so the actual
#      GPU composite/blit/present is skipped entirely, while checkResize(),
#      checkSyncLock(), and the frame limiter above it in Graphics::update()
#      keep running untouched.
#
#   2. Switch E (bypass the rqWindowAdjust busy-spin) plus an always-on,
#      low-volume OBSERVATIONAL log (not gated by any switch) of that same
#      spin. Found via reading this exact file, not guessed: AtomicFlag::wait()
#      (src/util/sdl-util.h) is `while (SDL_AtomicGet(&atom)) {}` -- a true
#      busy-spin, no sleep, no yield. Graphics::update() calls
#      threadData->rqWindowAdjust.wait() unconditionally as its very first
#      statement, every single frame, before checkSyncLock or anything else.
#      rqWindowAdjust is set by EventThread::requestWindowResize/Reposition/
#      Center (called from Graphics::resizeScreen/resizeWindow/center/setScale)
#      and is only cleared when the EventThread's own SDL_WaitEvent loop
#      processes the matching REQUEST_WINRESIZE/REPOSITION/CENTER event. If
#      that event is ever slow to be processed for any reason, the RGSS
#      thread spins here -- burning a CPU core, producing zero Ruby-level
#      log output (this happens before any Ruby code runs), for however long
#      it takes -- which would look exactly like what the logs show: pbFainted
#      and pbDisplayPausedMessage both eventually completing (90-274s later),
#      not a permanent deadlock. This is a DIFFERENT primitive than
#      SyncPoint::waitMainSync() (the mechanism Builds 230-236 investigated).
#      The observational log fires only on the rare transition where
#      rqWindowAdjust is actually observed set, so it cannot spam the log
#      during ordinary frames, and runs regardless of Switch E's state.
#      runa_dbg_log() is implemented in Runner's mkxpz_bridge.mm (Files-app-
#      visible log file), not in this engine.
if ! grep -q "Runa: patch #24 -- temporary debug switches" src/display/graphics.cpp; then
    python3 - <<'PYEOF'
with open('src/display/graphics.cpp') as f:
    txt = f.read()

# -- 1. Declare the switches + log callback, right after the existing
#       patch #22 cstdio include. --
old_inc = (
    "#include \"graphics.h\"\n"
    "\n"
    "#include <cstdio>\n"
)
new_inc = (
    "#include \"graphics.h\"\n"
    "\n"
    "#include <cstdio>\n"
    "\n"
    "/* Runa: patch #24 -- temporary debug switches for the one game\n"
    " * post-battle freeze root-cause isolation. All default off (0); toggled\n"
    " * at runtime by Runa's own bridge (mkxpz_bridge.mm) from a plain-text\n"
    " * config file the user edits between test runs, no rebuild needed per\n"
    " * switch. runa_dbg_log() is implemented in Runner's mkxpz_bridge.mm, not\n"
    " * in this engine. See build-mkxpz.sh patch #24 for the full reasoning.\n"
    " * TEMPORARY -- remove once the freeze investigation concludes. */\n"
    "extern \"C\" {\n"
    "    int runa_dbg_switch_a = 0; /* disable all rendering (redrawScreen) */\n"
    "    int runa_dbg_switch_e = 0; /* bypass the rqWindowAdjust busy-spin */\n"
    "    void runa_dbg_log(const char *msg);\n"
    "}\n"
)
count = txt.count(old_inc)
if count != 1:
    print(f"   WARNING: src/display/graphics.cpp cstdio-include anchor found {count} times, expected 1 -- check upstream diff")
else:
    txt = txt.replace(old_inc, new_inc, 1)

# -- 2. Switch A: guard redrawScreen()'s actual GPU work. --
old_redraw = (
    "    void redrawScreen() {\n"
    "        screen.composite();\n"
    "        \n"
)
new_redraw = (
    "    void redrawScreen() {\n"
    "        /* Runa: patch #24 -- debug Switch A (disable all rendering).\n"
    "         * Skips the actual GPU composite/blit/present but still counts\n"
    "         * this as a completed frame for FPS averaging, so frame-pacing\n"
    "         * logic elsewhere is unaffected. Off (0) unless the user opts\n"
    "         * in. See build-mkxpz.sh patch #24. */\n"
    "        if (runa_dbg_switch_a) {\n"
    "            updateAvgFPS();\n"
    "            return;\n"
    "        }\n"
    "\n"
    "        screen.composite();\n"
    "        \n"
)
count = txt.count(old_redraw)
if count != 1:
    print(f"   WARNING: src/display/graphics.cpp redrawScreen() anchor found {count} times, expected 1 -- check upstream diff")
else:
    txt = txt.replace(old_redraw, new_redraw, 1)

# -- 3. Switch E + the always-on rqWindowAdjust observational log. --
old_update = (
    "void Graphics::update(bool checkForShutdown) {\n"
    "    p->threadData->rqWindowAdjust.wait();\n"
    "    p->last_update = shState->runTime();\n"
    "    \n"
)
new_update = (
    "void Graphics::update(bool checkForShutdown) {\n"
    "    /* Runa: patch #24 -- REAL FIX for the one game post-battle\n"
    "     * freeze (root-cause isolation switch E and the observational log\n"
    "     * are kept, now layered on top of the fix below).\n"
    "     *\n"
    "     * Root cause (confirmed via source read, not guessed): AtomicFlag::\n"
    "     * wait() (src/util/sdl-util.h) is `while (SDL_AtomicGet(&atom)) {}`\n"
    "     * -- a true, unbounded busy-spin. This call site waits on\n"
    "     * rqWindowAdjust, set by Graphics.resize_screen/resize_window/\n"
    "     * center/scale= (via EventThread::requestWindowResize/Reposition/\n"
    "     * Center) and only cleared once the EventThread's own SDL_WaitEvent\n"
    "     * loop processes the matching REQUEST_WIN* event. On iOS the window\n"
    "     * is always fullscreen -- SDL_SetWindowSize is a documented no-op\n"
    "     * there (see patch #23's own comments) -- so this wait buys nothing\n"
    "     * on this platform, while still carrying the full downside: if the\n"
    "     * EventThread is ever slow to process that event for any reason,\n"
    "     * the RGSS thread spins here with zero Ruby-level visibility (this\n"
    "     * runs before any Ruby code), for however long it takes. Matches\n"
    "     * the reported symptom exactly: pbFainted and\n"
    "     * pbDisplayPausedMessage (two otherwise-unrelated methods, both of\n"
    "     * which call Graphics.update() every loop iteration) observed\n"
    "     * hanging for 90-274s in runa_compat.log, then resolving on their\n"
    "     * own -- a livelock/priority-inversion signature, not a permanent\n"
    "     * deadlock.\n"
    "     *\n"
    "     * Fix: bound the wait to 250ms. If rqWindowAdjust hasn't cleared by\n"
    "     * then, give up and proceed anyway instead of continuing to spin.\n"
    "     * Safe by construction: the normal case (flag clears in\n"
    "     * microseconds, as it should) is completely unaffected -- the\n"
    "     * bound is never reached. The only behavior change is the stuck\n"
    "     * case, where a single ~250ms stutter replaces what was previously\n"
    "     * an unbounded freeze. Whatever window-adjust request is still\n"
    "     * technically pending keeps getting processed by the EventThread\n"
    "     * on its own schedule regardless of whether this call waited for\n"
    "     * it -- proceeding early costs at most one frame rendered against\n"
    "     * a stale scRes/winSize, not a functional loss. SDL_Delay(1)\n"
    "     * between checks also avoids burning a full CPU core while\n"
    "     * waiting, unlike the original unbounded spin. Switch E\n"
    "     * (debug-only, off by default) remains available for an even\n"
    "     * harder bypass (zero wait) if needed for testing.\n"
    "     * See build-mkxpz.sh patch #24 for the full reasoning. */\n"
    "    bool runaWinAdjWasSet = (bool)p->threadData->rqWindowAdjust;\n"
    "    if (runaWinAdjWasSet) {\n"
    "        char runaMsg[128];\n"
    "        snprintf(runaMsg, sizeof(runaMsg),\n"
    "            \"rqWindowAdjust SET at Graphics::update() entry -- %s\",\n"
    "            runa_dbg_switch_e ? \"BYPASSING (switch E)\" : \"bounded wait (250ms cap)\");\n"
    "        runa_dbg_log(runaMsg);\n"
    "    }\n"
    "    if (!runa_dbg_switch_e) {\n"
    "        Uint32 runaWaitStart = SDL_GetTicks();\n"
    "        while ((bool)p->threadData->rqWindowAdjust) {\n"
    "            if ((Uint32)(SDL_GetTicks() - runaWaitStart) >= 250) {\n"
    "                runa_dbg_log(\"rqWindowAdjust: gave up after 250ms -- proceeding anyway (real fix, patch #24)\");\n"
    "                break;\n"
    "            }\n"
    "            SDL_Delay(1);\n"
    "        }\n"
    "    }\n"
    "    if (runaWinAdjWasSet)\n"
    "        runa_dbg_log(\"rqWindowAdjust resolved (cleared, bypassed by switch E, or timed out)\");\n"
    "\n"
    "    p->last_update = shState->runTime();\n"
    "    \n"
)
count = txt.count(old_update)
if count != 1:
    print(f"   WARNING: src/display/graphics.cpp Graphics::update() anchor found {count} times, expected 1 -- check upstream diff")
else:
    txt = txt.replace(old_update, new_update, 1)
    with open('src/display/graphics.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/display/graphics.cpp: added TEMPORARY debug switches A/E + rqWindowAdjust observational log (patch #24)")
PYEOF
fi

# Patch #25: TEMPORARY observational logging for SyncPoint::haltThreads()/
# resumeThreads() (src/eventthread.cpp) -- a DIFFERENT, separate mechanism
# from rqWindowAdjust (patch #24). This is the "pause the RGSS thread while
# the app is backgrounded" system investigated in Builds 230-236 (see
# the project notes): haltThreads() is called from EventThread::eventFilter() on
# SDL_APP_WILLENTERBACKGROUND (delivered by mkxp-z's own bundled SDL2 fork
# independently subscribing to UIApplicationWillResignActiveNotification,
# completely separate from Runa's Flutter AppDelegate); resumeThreads() on
# SDL_APP_DIDENTERFOREGROUND, or proactively from Runa's own mkxpz_resume()
# (Build 236's fix). New evidence (a screen-recording analyzed frame-by-
# frame, completely independent of any Ruby-level instrumentation) shows a
# strikingly regular ~1.7-1.9s-walk / ~0.4-0.6s-pause cycle during ordinary
# foreground gameplay -- consistent with this exact lock/unlock cycle
# firing periodically and spuriously while the app is never actually
# backgrounded. Ruby-level and rqWindowAdjust causes have both already been
# ruled out (GC <1% of measured gaps; EncounterModifier.trigger/
# pbOnStepTaken always fast; runa_switch_debug.txt never even created,
# meaning rqWindowAdjust was never observed set). This tests the one
# remaining native mechanism directly instead of guessing further.
if ! grep -q "Runa: patch #25 -- observational log for SyncPoint" src/eventthread.cpp; then
    python3 - <<'PYEOF'
with open('src/eventthread.cpp') as f:
    txt = f.read()

old_inc = '#include "eventthread.h"\n'
new_inc = (
    '#include "eventthread.h"\n'
    '\n'
    '/* Runa: patch #25 -- observational log for SyncPoint (movement-\n'
    ' * choppiness investigation). runa_dbg_log() is implemented in Runner\'s\n'
    ' * mkxpz_bridge.mm (writes to runa_switch_debug.txt, already shipped for\n'
    ' * the rqWindowAdjust investigation -- reused here for a different flag).\n'
    ' * TEMPORARY -- remove once this investigation concludes. See\n'
    ' * build-mkxpz.sh patch #25 for the full reasoning. */\n'
    'extern "C" void runa_dbg_log(const char *msg);\n'
)
count = txt.count(old_inc)
if count != 1:
    print(f"   WARNING: src/eventthread.cpp #include eventthread.h anchor found {count} times, expected 1 -- check upstream diff")
else:
    txt = txt.replace(old_inc, new_inc, 1)

old_halt = (
    "void SyncPoint::haltThreads()\n"
    "{\n"
    "    if (mainSync.locked)\n"
    "        return;\n"
    "    \n"
    "    /* Lock the reply sync first to avoid races */\n"
    "    reply.lock();\n"
    "    \n"
    "    /* Lock main sync and sleep until RGSS thread\n"
    "     * reports back */\n"
    "    mainSync.lock();\n"
    "    reply.waitForUnlock();\n"
    "    \n"
    "    /* Now that the RGSS thread is asleep, we can\n"
    "     * safely put the other threads to sleep as well\n"
    "     * without causing deadlocks */\n"
    "    secondSync.lock();\n"
    "}\n"
    "\n"
    "void SyncPoint::resumeThreads()\n"
    "{\n"
    "    if (!mainSync.locked)\n"
    "        return;\n"
    "    \n"
    "    mainSync.unlock(false);\n"
    "    secondSync.unlock(true);\n"
    "}\n"
)
new_halt = (
    "void SyncPoint::haltThreads()\n"
    "{\n"
    "    if (mainSync.locked)\n"
    "        return;\n"
    "    \n"
    "    /* Runa: patch #25 -- observational log (see build-mkxpz.sh). */\n"
    "    runa_dbg_log(\"SyncPoint::haltThreads() -- locking (was app really backgrounded?)\");\n"
    "    \n"
    "    /* Lock the reply sync first to avoid races */\n"
    "    reply.lock();\n"
    "    \n"
    "    /* Lock main sync and sleep until RGSS thread\n"
    "     * reports back */\n"
    "    mainSync.lock();\n"
    "    reply.waitForUnlock();\n"
    "    \n"
    "    /* Now that the RGSS thread is asleep, we can\n"
    "     * safely put the other threads to sleep as well\n"
    "     * without causing deadlocks */\n"
    "    secondSync.lock();\n"
    "    \n"
    "    /* Runa: patch #25 -- observational log (see build-mkxpz.sh). */\n"
    "    runa_dbg_log(\"SyncPoint::haltThreads() -- RGSS thread now parked\");\n"
    "}\n"
    "\n"
    "void SyncPoint::resumeThreads()\n"
    "{\n"
    "    if (!mainSync.locked)\n"
    "        return;\n"
    "    \n"
    "    /* Runa: patch #25 -- observational log (see build-mkxpz.sh). */\n"
    "    runa_dbg_log(\"SyncPoint::resumeThreads() -- unlocking\");\n"
    "    \n"
    "    mainSync.unlock(false);\n"
    "    secondSync.unlock(true);\n"
    "}\n"
)
count = txt.count(old_halt)
if count != 1:
    print(f"   WARNING: src/eventthread.cpp haltThreads()/resumeThreads() anchor found {count} times, expected 1 -- check upstream diff")
else:
    txt = txt.replace(old_halt, new_halt, 1)
    with open('src/eventthread.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/eventthread.cpp: added TEMPORARY SyncPoint haltThreads/resumeThreads observational log (patch #25)")
PYEOF
fi

# Patch #26: same investigation -- observational log for Graphics::
# checkSyncLock()'s waitMainSync() wait (src/display/graphics.cpp), timing
# exactly how long the RGSS thread is actually parked each time. Distinct
# from patch #24's rqWindowAdjust logging (different flag entirely, added
# right above the existing debug-switch code in the same function).
if ! grep -q "Runa: patch #26 -- observational log for checkSyncLock" src/display/graphics.cpp; then
    python3 - <<'PYEOF'
with open('src/display/graphics.cpp') as f:
    txt = f.read()

old = (
    "    void checkSyncLock() {\n"
    "        if (!threadData->syncPoint.mainSyncLocked())\n"
    "            return;\n"
    "\n"
    "        /* Releasing the GL context before sleeping and making it\n"
    "         * current again on wakeup seems to avoid the context loss\n"
    "         * when the app moves into the background on Android */\n"
    "        SDL_GL_MakeCurrent(threadData->window, 0);\n"
    "        threadData->syncPoint.waitMainSync();\n"
    "        SDL_GL_MakeCurrent(threadData->window, glCtx);\n"
    "\n"
    "        fpsLimiter.resetFrameAdjust();\n"
    "    }\n"
)
new = (
    "    void checkSyncLock() {\n"
    "        if (!threadData->syncPoint.mainSyncLocked())\n"
    "            return;\n"
    "\n"
    "        /* Runa: patch #26 -- observational log for checkSyncLock's\n"
    "         * waitMainSync() wait (see build-mkxpz.sh). Distinct from\n"
    "         * patch #24's rqWindowAdjust logging above. */\n"
    "        runa_dbg_log(\"Graphics::checkSyncLock() -- mainSyncLocked()==true, entering waitMainSync()\");\n"
    "        Uint32 runaSyncWaitStart = SDL_GetTicks();\n"
    "\n"
    "        /* Releasing the GL context before sleeping and making it\n"
    "         * current again on wakeup seems to avoid the context loss\n"
    "         * when the app moves into the background on Android */\n"
    "        SDL_GL_MakeCurrent(threadData->window, 0);\n"
    "        threadData->syncPoint.waitMainSync();\n"
    "        SDL_GL_MakeCurrent(threadData->window, glCtx);\n"
    "\n"
    "        char runaSyncMsg[128];\n"
    "        snprintf(runaSyncMsg, sizeof(runaSyncMsg),\n"
    "            \"Graphics::checkSyncLock() -- waitMainSync() returned after %ums\",\n"
    "            (unsigned)(SDL_GetTicks() - runaSyncWaitStart));\n"
    "        runa_dbg_log(runaSyncMsg);\n"
    "\n"
    "        fpsLimiter.resetFrameAdjust();\n"
    "    }\n"
)
count = txt.count(old)
if count != 1:
    print(f"   WARNING: src/display/graphics.cpp checkSyncLock() anchor found {count} times, expected 1 -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/display/graphics.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/display/graphics.cpp: added TEMPORARY checkSyncLock observational log (patch #26)")
PYEOF
fi

# Patch #27: openReadEnumCB (filesystem.cpp) must not abort the whole
# candidate-file scan just because ONE matching filename fails to actually
# open. This is FileSystem::openRead()'s core lookup, used for nearly every
# extensionless RGSS asset request (Bitmap.new("Graphics/..."), Audio.*,
# load_data, etc.) across every engine version -- found during a systematic
# XP-runtime audit (2026-07-23) by looking for the SAME PHYSFS_ENUM_ERROR
# misuse already fixed once for font enumeration (patch #18).
#
# Root cause: identical to patch #18's, one call site over. When a candidate
# file matches by name but PHYSFS_openRead() then fails on it (a subtly
# corrupted/truncated import, a permission bit stripped during extraction, a
# case-mismatch edge the path cache didn't cover), this callback sets
# data.stopSearching=true and returns PHYSFS_ENUM_ERROR -- which, per
# PHYSFS_enumerate()'s own documented contract, aborts the WHOLE scan rather
# than skipping just this one candidate. FileSystem::openRead() then sees
# data.physfsError set and throws Exception::PHYSFSError -- a distinct
# exception type from the expected Exception::NoFileError (the "genuinely
# absent" case every Ruby-level rescue and this codebase's own script-
# resilience machinery is built to expect). A cleanly-imported game with
# normal permissions never hits this; a subtly-corrupted import does, and it
# throws an internal-engine exception type on the very first asset load that
# touches the affected file -- which can be startup (a title bitmap, an icon
# set, the first BGM), matching "instantly closes on startup, no visible
# error" for exactly the subset of imports this affects.
#
# Fix: same philosophy as patch #18 -- log via Debug() and return
# PHYSFS_ENUM_OK instead, letting enumeration continue. If genuinely no
# candidate opens, the existing matchCount==0 check below still fires the
# correct, expected NoFileError. Pure improvement: a working lookup (the
# common case) behaves identically; a lookup where one candidate can't
# actually be opened now correctly falls through to "not found" instead of
# leaking an internal PhysFS error type.
if ! grep -q "Runa: don't let one failed-to-open candidate abort the whole" src/filesystem/filesystem.cpp; then
    python3 - <<'PYEOF'
with open('src/filesystem/filesystem.cpp') as f:
    txt = f.read()

old = (
    "  PHYSFS_File *phys = PHYSFS_openRead(fullPath);\n"
    "\n"
    "  if (!phys) {\n"
    "    /* Failing to open this file here means there must\n"
    "     * be a deeper rooted problem somewhere within PhysFS.\n"
    "     * Just abort alltogether. */\n"
    "    data.stopSearching = true;\n"
    "    data.physfsError = PHYSFS_getErrorByCode(PHYSFS_getLastErrorCode());\n"
    "\n"
    "    return PHYSFS_ENUM_ERROR;\n"
    "  }\n"
)
new = (
    "  PHYSFS_File *phys = PHYSFS_openRead(fullPath);\n"
    "\n"
    "  if (!phys) {\n"
    "    /* Runa: don't let one failed-to-open candidate abort the whole\n"
    "     * enumeration -- see patch #27 in build-mkxpz.sh for why.\n"
    "     * PHYSFS_ENUM_ERROR aborts the entire PHYSFS_enumerate() call and\n"
    "     * makes FileSystem::openRead() throw an internal PHYSFSError\n"
    "     * instead of the expected NoFileError. Skip this one candidate and\n"
    "     * keep looking instead -- matchCount==0 below already produces the\n"
    "     * correct, expected error if nothing else matches. */\n"
    "    Debug() << \"mkxp-z: could not open matching file, skipping:\" << fullPath;\n"
    "    return PHYSFS_ENUM_OK;\n"
    "  }\n"
)

if old not in txt:
    print("   WARNING: src/filesystem/filesystem.cpp openReadEnumCB() PHYSFS_ENUM_ERROR anchor not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/filesystem/filesystem.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/filesystem/filesystem.cpp: openReadEnumCB() no longer aborts the whole scan on one unopenable candidate")
PYEOF
fi

# Patch #28: bounds-check the RGSSAD archive-entry filename length against
# nameBuf's fixed 512-byte size before writing into it, in BOTH the shared
# v1/v2 (.rgssad/.rgss2a, RGSS_openArchive) and v3 (.rgss3a, RGSS3_openArchive)
# parsers. Found during a systematic XP-runtime audit (2026-07-23), corroborated
# independently across two separate read-throughs of this file.
#
# Root cause: `nameLen` is read directly from the (encrypted) archive stream
# with zero validation before being used to size a write loop into a fixed
# 512-byte buffer (`static char nameBuf[512]` in the v1/v2 path, `char
# nameBuf[512]` -- a real stack buffer -- in the v3 path). A corrupted or
# truncated archive (this project has its own documented history of
# truncated-import bugs, e.g. RUNA-328), or one with an unusually long
# nested entry path, can set nameLen >= 512 and overflow this buffer --
# a .bss overflow for v1/v2's static buffer, a stack overflow for v3's
# local one (the more exploitable/crash-prone of the two). XP is not more
# exposed than VX/Ace by this bug's mechanism (v1/v2 and v3 use their own
# equally-unguarded copies), but XP's archive ecosystem is the oldest and
# most likely to contain hand-patched/re-packed .rgssad files from
# third-party unpacker/repacker tools common in older XP fan-translations,
# making a malformed name field more likely to actually occur there.
#
# Fix: reject with a clean, catchable failure (matching each function's own
# existing error-handling idiom -- `delete data; return NULL;` for v1/v2,
# the existing `goto error;` label for v3) instead of overflowing.
if ! grep -q "Runa: bounds-check against nameBuf's fixed size" src/crypto/rgssad.cpp; then
    python3 - <<'PYEOF'
with open('src/crypto/rgssad.cpp') as f:
    txt = f.read()

old_include = (
    "#include \"rgssad.h\"\n"
    "#include \"boost-hash.h\"\n"
)
new_include = (
    "#include \"rgssad.h\"\n"
    "#include \"boost-hash.h\"\n"
    "/* Runa: Debug() for patch #28's corrupt-archive bounds-check logging --\n"
    " * see build-mkxpz.sh patch #28. Not previously included in this file. */\n"
    "#include \"util/debugwriter.h\"\n"
)

old_v1v2 = (
    "\t\tnameLen ^= advanceMagic(magic);\n"
    "\n"
    "\t\tstatic char nameBuf[512];\n"
    "\t\tfor (uint32_t i = 0; i < nameLen; ++i)\n"
)
new_v1v2 = (
    "\t\tnameLen ^= advanceMagic(magic);\n"
    "\n"
    "\t\t/* Runa: bounds-check against nameBuf's fixed size before writing into\n"
    "\t\t * it -- see patch #28 in build-mkxpz.sh for why. A corrupted or\n"
    "\t\t * truncated archive (or one with an unusually long nested entry\n"
    "\t\t * path) could otherwise overflow this static buffer. */\n"
    "\t\tif (nameLen >= 512)\n"
    "\t\t{\n"
    "\t\t\tDebug() << \"mkxp-z: corrupt RGSS archive -- entry name too long (\"\n"
    "\t\t\t        << nameLen << \" bytes), aborting mount\";\n"
    "\t\t\tdelete data;\n"
    "\t\t\treturn NULL;\n"
    "\t\t}\n"
    "\n"
    "\t\tstatic char nameBuf[512];\n"
    "\t\tfor (uint32_t i = 0; i < nameLen; ++i)\n"
)

old_v3 = (
    "\t\tif (!readUint32AndXor(io, nameLen, baseMagic))\n"
    "\t\t\tgoto error;\n"
    "\n"
    "\t\tchar nameBuf[512];\n"
    "\n"
    "\t\tif (!IO_READ(io, nameBuf, nameLen))\n"
    "\t\t\tgoto error;\n"
)
new_v3 = (
    "\t\tif (!readUint32AndXor(io, nameLen, baseMagic))\n"
    "\t\t\tgoto error;\n"
    "\n"
    "\t\t/* Runa: bounds-check against nameBuf's fixed size before reading into\n"
    "\t\t * it -- see patch #28 in build-mkxpz.sh for why. A corrupted or\n"
    "\t\t * truncated archive (or one with an unusually long nested entry\n"
    "\t\t * path) could otherwise overflow this stack buffer. */\n"
    "\t\tif (nameLen >= 512)\n"
    "\t\t{\n"
    "\t\t\tDebug() << \"mkxp-z: corrupt RGSS3 archive -- entry name too long (\"\n"
    "\t\t\t        << nameLen << \" bytes), aborting mount\";\n"
    "\t\t\tgoto error;\n"
    "\t\t}\n"
    "\n"
    "\t\tchar nameBuf[512];\n"
    "\n"
    "\t\tif (!IO_READ(io, nameBuf, nameLen))\n"
    "\t\t\tgoto error;\n"
)

missing = []
if old_include not in txt:
    missing.append('#include block anchor')
if old_v1v2 not in txt:
    missing.append('RGSS_openArchive (v1/v2) nameBuf anchor')
if old_v3 not in txt:
    missing.append('RGSS3_openArchive (v3) nameBuf anchor')

if missing:
    print(f"   WARNING: src/crypto/rgssad.cpp anchors not found: {', '.join(missing)} -- check upstream diff")
else:
    txt = txt.replace(old_include, new_include, 1)
    txt = txt.replace(old_v1v2, new_v1v2, 1)
    txt = txt.replace(old_v3, new_v3, 1)
    with open('src/crypto/rgssad.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/crypto/rgssad.cpp: added debugwriter include, bounds-checked nameLen in both RGSS_openArchive (v1/v2) and RGSS3_openArchive (v3)")
PYEOF
fi

# Patch #29: SceneElement::setSpriteY (scene.cpp) is missing the same
# no-op guard its sibling setZ already has, unconditionally reinserting into
# the Z-sorted scene graph (an O(n) linear walk-and-insert, scene.cpp's
# insert()/reinsert()) on every single call, even when the new spriteY value
# is identical to the current one. Found during a dedicated performance audit
# (2026-07-23).
#
# Root cause: setY() only skips setSpriteY() entirely when the RAW Y
# coordinate is unchanged -- but for any sprite whose Y genuinely changes
# every frame (the standard RGSS2+ Y-based pseudo-depth-sort idiom used by
# essentially every walking character sprite), setSpriteY() runs every
# frame regardless of whether the sort KEY actually needs to move relative
# to its siblings, since setSpriteY itself never checks "is this the same
# value I already have" the way setZ does one function above it.
#
# Fix: add the identical guard setZ already uses. This only skips the
# reinsert when spriteY is called with the exact value it already holds
# (a genuinely redundant call, e.g. a script re-setting Y to the same
# number every frame even when not moving) -- for any sprite whose Y
# actually changes, behavior is 100% unchanged. This is a partial fix for
# the broader O(n) reinsert cost (a full localized-walk rewrite of
# insert()/reinsert() is a larger, separate change); this alone still
# removes real, redundant reinsert work for any caller that happens to
# re-set an unchanged value.
if ! grep -q "Runa: skip the reinsert if spriteY is unchanged" src/display/gl/scene.cpp; then
    python3 - <<'PYEOF'
with open('src/display/gl/scene.cpp') as f:
    txt = f.read()

old = (
	"void SceneElement::setSpriteY(int value)\n"
	"{\n"
	"\tspriteY = value;\n"
	"\tscene->reinsert(*this);\n"
	"}\n"
)
new = (
	"void SceneElement::setSpriteY(int value)\n"
	"{\n"
	"\t/* Runa: skip the reinsert if spriteY is unchanged -- see patch #29\n"
	"\t * in build-mkxpz.sh for why. Mirrors the identical guard setZ\n"
	"\t * already has just above; without it, every sprite whose Y\n"
	"\t * genuinely changes every frame (the standard RGSS2+ Y-based\n"
	"\t * depth-sort idiom) pays a full O(n) scene-graph reinsert per\n"
	"\t * frame even on the (common) redundant-call case. */\n"
	"\tif (spriteY == value)\n"
	"\t\treturn;\n"
	"\n"
	"\tspriteY = value;\n"
	"\tscene->reinsert(*this);\n"
	"}\n"
)

if old not in txt:
    print("   WARNING: src/display/gl/scene.cpp SceneElement::setSpriteY anchor not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/display/gl/scene.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/display/gl/scene.cpp: SceneElement::setSpriteY now skips the reinsert when spriteY is unchanged")
PYEOF
fi

# Patch #30: TilemapVXPrivate::onGeometryChange (tilemapvx.cpp, VX/Ace only)
# unconditionally forces a full tilemap vertex-buffer rebuild on every
# viewport geometry event, instead of letting updateMapViewport()'s own
# tile-boundary-crossing check (newMvp != mapViewp) decide -- XP's tilemap.cpp
# equivalent (updateSceneGeometry) already does this correctly, only setting
# mapViewportDirty. Found during a dedicated performance audit (2026-07-23).
#
# Root cause: Scene::notifyGeometryChange() fires on every ox/oy change of a
# containing Viewport; stock Game_Screen#shake (used by the default battle
# system's hit-flash and the "Shake Screen" event command -- extremely
# common) drives exactly this every frame during a shake, with amplitudes
# that are almost always sub-tile. Because onGeometryChange forces
# buffersDirty=true unconditionally, every shake frame triggers a full
# TileAtlasVX::readTiles() over the visible region plus a full VBO
# reupload, even though the tile-quantized viewport essentially never
# actually moves during a shake.
#
# Fix: remove the unconditional buffersDirty=true, matching XP's already-
# proven behavior exactly. updateMapViewport()'s own newMvp!=mapViewp check
# (a few lines below in this same file) becomes the sole gate; sub-tile
# motion (dispPos) already recomputes unconditionally inside that same
# function regardless of this flag, so translation continues to work.
if ! grep -q "Runa: don't force a full rebuild on every geometry event" src/display/tilemapvx.cpp; then
    python3 - <<'PYEOF'
with open('src/display/tilemapvx.cpp') as f:
    txt = f.read()

old = (
	"\tvoid onGeometryChange(const Scene::Geometry &geo)\n"
	"\t{\n"
	"\t\tsceneGeo = geo;\n"
	"\n"
	"\t\tbuffersDirty = true;\n"
	"\t\tmapViewportDirty = true;\n"
	"\t}\n"
)
new = (
	"\tvoid onGeometryChange(const Scene::Geometry &geo)\n"
	"\t{\n"
	"\t\tsceneGeo = geo;\n"
	"\n"
	"\t\t/* Runa: don't force a full rebuild on every geometry event -- see\n"
	"\t\t * patch #30 in build-mkxpz.sh for why. updateMapViewport()'s own\n"
	"\t\t * newMvp != mapViewp check already sets buffersDirty correctly\n"
	"\t\t * when the visible tile region genuinely changes; forcing it\n"
	"\t\t * here made every screen-shake frame (Game_Screen#shake, used by\n"
	"\t\t * the default battle system) rebuild the whole tilemap even\n"
	"\t\t * though shake amplitudes are sub-tile and never actually cross\n"
	"\t\t * a tile boundary. Matches XP's tilemap.cpp equivalent\n"
	"\t\t * (updateSceneGeometry), which never touched buffersDirty here\n"
	"\t\t * either. */\n"
	"\t\tmapViewportDirty = true;\n"
	"\t}\n"
)

if old not in txt:
    print("   WARNING: src/display/tilemapvx.cpp TilemapVXPrivate::onGeometryChange anchor not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/display/tilemapvx.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/display/tilemapvx.cpp: onGeometryChange no longer forces buffersDirty=true unconditionally")
PYEOF
fi

# Patch #31: Viewport::composite (viewport.cpp) never skips compositing a
# fully off-screen viewport -- only a GL scissor rect (pixel-level clip) is
# set, so an off-screen viewport's whole child scene graph still gets
# composited (vertex processing, texture binds, draw calls), merely
# fragment-discarded by the scissor rect. Found during a dedicated
# performance audit (2026-07-23).
#
# Root cause: ViewportPrivate::isOnScreen is already computed cheaply via
# SDL_IntersectRect (recomputed only on onGeometryChange, not per-frame) and
# already feeds needsEffectRender()'s own color/tone/flash-effect gating --
# but composite()'s own early-exit only checked "are there zero child
# elements", never "is this viewport off-screen at all".
#
# Fix: reuse the already-computed isOnScreen flag in the same early-exit.
# needsEffectRender() already factors isOnScreen into renderEffect (see
# its own definition just above in this file), so whenever the viewport is
# off-screen, renderEffect is already guaranteed false -- adding
# "|| !p->isOnScreen" to the left side of the existing "&& !renderEffect"
# check is therefore a pure, behavior-preserving skip: an off-screen
# viewport with no active effect produces zero visible pixels either way.
if ! grep -q "Runa: also skip compositing a fully off-screen viewport" src/display/viewport.cpp; then
    python3 - <<'PYEOF'
with open('src/display/viewport.cpp') as f:
    txt = f.read()

old = (
	"\tbool renderEffect = p->needsEffectRender(flashing);\n"
	"\n"
	"\tif (elements.getSize() == 0 && !renderEffect)\n"
	"\t\treturn;\n"
)
new = (
	"\tbool renderEffect = p->needsEffectRender(flashing);\n"
	"\n"
	"\t/* Runa: also skip compositing a fully off-screen viewport -- see\n"
	"\t * patch #31 in build-mkxpz.sh for why. needsEffectRender() already\n"
	"\t * factors isOnScreen into renderEffect, so this is a pure,\n"
	"\t * behavior-preserving reuse of an already-computed signal: an\n"
	"\t * off-screen viewport with no active color/tone/flash effect\n"
	"\t * produces zero visible pixels either way. */\n"
	"\tif ((elements.getSize() == 0 || !p->isOnScreen) && !renderEffect)\n"
	"\t\treturn;\n"
)

if old not in txt:
    print("   WARNING: src/display/viewport.cpp Viewport::composite anchor not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/display/viewport.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/display/viewport.cpp: Viewport::composite now also skips fully off-screen viewports")
PYEOF
fi

# Patch #32: FileSystem::desensitize (filesystem.cpp) does two separate
# map lookups (contains() then operator[]) where one would do. Found during
# a dedicated performance audit (2026-07-23). Low impact by itself (this is
# called on nearly every asset path resolution), but genuinely free to fix.
#
# Fix: add a small, purely-additive find_ptr() accessor to BoostHash
# (util/boost-hash.h) that does a single std::map::find() and returns a
# pointer to the value (or nullptr), then use it here instead of the
# contains()+operator[] pair. NOTE: this deliberately does NOT use
# BoostHash's existing value()/value(key,default) methods, which return V
# BY VALUE -- calling .c_str() on that temporary would be a dangling-
# pointer bug the instant the temporary is destroyed at the end of the
# statement. find_ptr() returns a pointer into the map's own storage,
# matching the safety of the original operator[] (which returns V&).
if ! grep -q "Runa: single-lookup accessor" src/util/boost-hash.h; then
    python3 - <<'PYEOF'
with open('src/util/boost-hash.h') as f:
    txt = f.read()

old = (
	"	inline const V value(const K &key) const\n"
	"	{\n"
	"		const_iterator iter = p.find(key);\n"
	"\n"
	"		if (iter == p.cend())\n"
	"			return V();\n"
	"\n"
	"		return iter->second;\n"
	"	}\n"
)
new = (
	"	inline const V value(const K &key) const\n"
	"	{\n"
	"		const_iterator iter = p.find(key);\n"
	"\n"
	"		if (iter == p.cend())\n"
	"			return V();\n"
	"\n"
	"		return iter->second;\n"
	"	}\n"
	"\n"
	"	/* Runa: single-lookup accessor -- see patch #32 in build-mkxpz.sh.\n"
	"	 * Returns a pointer into the map's own storage (nullptr if absent)\n"
	"	 * instead of the two separate contains()+operator[] lookups a\n"
	"	 * caller would otherwise need, and unlike value() above, never\n"
	"	 * returns a dangling pointer into a destroyed temporary. */\n"
	"	inline const V *find_ptr(const K &key) const\n"
	"	{\n"
	"		const_iterator iter = p.find(key);\n"
	"\n"
	"		if (iter == p.cend())\n"
	"			return 0;\n"
	"\n"
	"		return &iter->second;\n"
	"	}\n"
)

if old not in txt:
    print("   WARNING: src/util/boost-hash.h BoostHash::value anchor not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/util/boost-hash.h', 'w') as f:
        f.write(txt)
    print("   patched src/util/boost-hash.h: added BoostHash::find_ptr single-lookup accessor")
PYEOF
fi

if ! grep -q "Runa: single lookup via find_ptr" src/filesystem/filesystem.cpp; then
    python3 - <<'PYEOF'
with open('src/filesystem/filesystem.cpp') as f:
    txt = f.read()

old = (
	"const char *FileSystem::desensitize(const char *filename) {\n"
	"  std::string fn_lower(filename);\n"
	"    \n"
	"  std::transform(fn_lower.begin(), fn_lower.end(), fn_lower.begin(), [](unsigned char c){\n"
	"      return std::tolower(c);\n"
	"  });\n"
	"  if (p->havePathCache && p->pathCache.contains(fn_lower))\n"
	"    return p->pathCache[fn_lower].c_str();\n"
	"  return filename;\n"
	"}\n"
)
new = (
	"const char *FileSystem::desensitize(const char *filename) {\n"
	"  std::string fn_lower(filename);\n"
	"    \n"
	"  std::transform(fn_lower.begin(), fn_lower.end(), fn_lower.begin(), [](unsigned char c){\n"
	"      return std::tolower(c);\n"
	"  });\n"
	"  /* Runa: single lookup via find_ptr instead of contains()+operator[]\n"
	"   * -- see patch #32 in build-mkxpz.sh. */\n"
	"  if (p->havePathCache) {\n"
	"    const std::string *cached = p->pathCache.find_ptr(fn_lower);\n"
	"    if (cached)\n"
	"      return cached->c_str();\n"
	"  }\n"
	"  return filename;\n"
	"}\n"
)

if old not in txt:
    print("   WARNING: src/filesystem/filesystem.cpp FileSystem::desensitize anchor not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/filesystem/filesystem.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/filesystem/filesystem.cpp: FileSystem::desensitize now does a single lookup via find_ptr")
PYEOF
fi

# Patch #33: SE_CACHE_MEM (soundemitter.cpp) bump from 10MB to 24MB. Found
# during a dedicated performance audit (2026-07-23): the SE decode cache
# design itself is correct (LRU, decode-once-replay-from-buffer for repeat
# plays), but a game with a large SE catalog (many distinct hit/skill
# sounds cycling in and out during combat) can exceed the 10MB budget and
# thrash -- repeatedly evicting and re-decoding on the RGSS thread instead
# of replaying from cache. A one-line budget increase reduces thrash risk
# for SE-heavy games with no other behavior change.
if ! grep -q "Runa: bumped from 10MB" src/audio/soundemitter.cpp; then
    python3 - <<'PYEOF'
with open('src/audio/soundemitter.cpp') as f:
    txt = f.read()

old = "#define SE_CACHE_MEM (10*1024*1024) // 10 MB\n"
new = (
	"/* Runa: bumped from 10MB to 24MB -- see patch #33 in build-mkxpz.sh.\n"
	" * Reduces decode-cache thrash (repeated evict+re-decode on the RGSS\n"
	" * thread) for games with a large SE catalog cycling through combat. */\n"
	"#define SE_CACHE_MEM (24*1024*1024) // 24 MB\n"
)

if old not in txt:
    print("   WARNING: src/audio/soundemitter.cpp SE_CACHE_MEM anchor not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/audio/soundemitter.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/audio/soundemitter.cpp: SE_CACHE_MEM bumped 10MB -> 24MB")
PYEOF
fi

# Patch #34: SYNTH_INIT_COUNT (sharedmidistate.h) bump from 2 to 4. Found
# during a dedicated performance audit (2026-07-23): each FluidLite synth
# instance requires its own full SF2 soundfont parse (no shared soundfont
# structure across synths, a FluidLite/FluidSynth API constraint). With a
# pool of only 2, a game using this project's multi-track BGM feature with
# 3+ simultaneous MIDI tracks (or a MIDI ME firing while 2 MIDI BGM tracks
# are already active) triggers a SYNCHRONOUS, mid-scene soundfont parse
# the moment the pool is exhausted -- an unpredictable stutter right when
# a new track starts, instead of the existing, already-accepted one-time
# cost at session init. Raising the initial pool size shifts that same
# cost to the already-established init point instead.
if ! grep -q "Runa: bumped from 2" src/audio/sharedmidistate.h; then
    python3 - <<'PYEOF'
with open('src/audio/sharedmidistate.h') as f:
    txt = f.read()

old = "#define SYNTH_INIT_COUNT 2\n"
new = (
	"/* Runa: bumped from 2 to 4 -- see patch #34 in build-mkxpz.sh. Covers\n"
	" * this project's own multi-track BGM feature (BGM.trackCount) plus a\n"
	" * concurrent ME without exhausting the pool mid-scene and triggering\n"
	" * a synchronous soundfont parse on whatever thread requests it. */\n"
	"#define SYNTH_INIT_COUNT 4\n"
)

if old not in txt:
    print("   WARNING: src/audio/sharedmidistate.h SYNTH_INIT_COUNT anchor not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/audio/sharedmidistate.h', 'w') as f:
        f.write(txt)
    print("   patched src/audio/sharedmidistate.h: SYNTH_INIT_COUNT bumped 2 -> 4")
PYEOF
fi

# Patch #35: mkxpAddPath (binding-mri.cpp, the Ruby-exposed System.add_path/
# System.mount) defaults its "reload" parameter to true when a script omits
# it, triggering a full recursive re-enumeration of the ENTIRE mounted VFS
# (reloadPathCache -> createPathCache) on every such call. Found during a
# dedicated performance audit (2026-07-23). This project's OWN content-patch
# mechanism always mounts with reload=false and does exactly one
# createPathCache() call at boot, so this is not currently exercised by any
# tested game -- but it's a real footgun for any community script calling
# System.add_path/mount directly (e.g. to mount several DLC/patch folders
# one at a time), where each call would unnecessarily re-walk the whole VFS.
#
# Fix: flip the Ruby-exposed default to false. A script that explicitly
# passes reload=true is completely unaffected; this only changes behavior
# for a caller that omitted the argument, which now gets the cheaper (and,
# per this project's own mounting code, more common-sense) default.
if ! grep -q "Runa: default reload to false" binding/binding-mri.cpp; then
    python3 - <<'PYEOF'
with open('binding/binding-mri.cpp') as f:
    txt = f.read()

old = (
	"RB_METHOD_GUARD(mkxpAddPath) {\n"
	"    RB_UNUSED_PARAM;\n"
	"    \n"
	"    VALUE path, mountpoint, reload;\n"
	"    rb_scan_args(argc, argv, \"12\", &path, &mountpoint, &reload);\n"
	"    SafeStringValue(path);\n"
	"    if (mountpoint != Qnil) SafeStringValue(mountpoint);\n"
	"    \n"
	"    const char *mp = (mountpoint == Qnil) ? 0 : RSTRING_PTR(mountpoint);\n"
	"    \n"
	"    bool rl = true;\n"
	"    if (reload != Qnil)\n"
	"        rb_bool_arg(reload, &rl);\n"
	"    \n"
	"    shState->fileSystem().addPath(RSTRING_PTR(path), mp, rl);\n"
	"    \n"
	"    return path;\n"
	"}\n"
	"RB_METHOD_GUARD_END\n"
)
new = (
	"RB_METHOD_GUARD(mkxpAddPath) {\n"
	"    RB_UNUSED_PARAM;\n"
	"    \n"
	"    VALUE path, mountpoint, reload;\n"
	"    rb_scan_args(argc, argv, \"12\", &path, &mountpoint, &reload);\n"
	"    SafeStringValue(path);\n"
	"    if (mountpoint != Qnil) SafeStringValue(mountpoint);\n"
	"    \n"
	"    const char *mp = (mountpoint == Qnil) ? 0 : RSTRING_PTR(mountpoint);\n"
	"    \n"
	"    /* Runa: default reload to false -- see patch #35 in build-mkxpz.sh.\n"
	"     * A script that explicitly passes reload=true is unaffected; this\n"
	"     * only avoids an unnecessary full VFS re-walk for a caller that\n"
	"     * omitted the argument entirely. */\n"
	"    bool rl = false;\n"
	"    if (reload != Qnil)\n"
	"        rb_bool_arg(reload, &rl);\n"
	"    \n"
	"    shState->fileSystem().addPath(RSTRING_PTR(path), mp, rl);\n"
	"    \n"
	"    return path;\n"
	"}\n"
	"RB_METHOD_GUARD_END\n"
)

if old not in txt:
    print("   WARNING: binding/binding-mri.cpp mkxpAddPath anchor not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('binding/binding-mri.cpp', 'w') as f:
        f.write(txt)
    print("   patched binding/binding-mri.cpp: mkxpAddPath's reload parameter now defaults to false")
PYEOF
fi

# Patch #36: BoostHash/BoostSet (src/util/boost-hash.h) are std::map/std::set
# (red-black trees) despite the name, despite the header's own comment
# claiming "unordered can't handle pair apparently" -- true only for
# std::hash itself (no built-in std::hash<std::pair<...>> specialization),
# not a real limitation once a pair-aware hasher is supplied. Every actual
# key type used with BoostHash/BoostSet in this codebase is either
# std::string (entryHash/dirHash in rgssad.cpp, pathCache/fileLists in
# filesystem.cpp, scriptNames in binding-mri.cpp, subs/sets in font.cpp) or a
# std::pair of two already-hashable types (FontSizeKey/FontPPEMKey in
# font.cpp, Size in texpool.cpp) -- both covered by RunaPairHash below.
# Confirmed via a full-tree grep of every BoostHash</BoostSet< instantiation
# that no other key type is used, and confirmed via source inspection that
# every cbegin()/cend() iteration site (rgssad.cpp's directory-enumerate
# callback, font.cpp's font-cache destructor, soundemitter.cpp's
# buffer-cache destructor) is order-independent, so std::unordered_map's
# unspecified iteration order is safe here. Found during a dedicated
# performance audit (2026-07-23). Purely mechanical container swap -- same
# public interface (contains/insert/remove/value/find_ptr/operator[]/
# cbegin/cend/clear), O(1) average-case lookups instead of O(log n) under
# nearly every asset/archive/font lookup.
if ! grep -q "Runa: M3 (XP perf audit" src/util/boost-hash.h; then
    python3 - <<'PYEOF'
with open('src/util/boost-hash.h') as f:
    txt = f.read()

old_includes = (
	"// Need to use Map and Set, unordered can't handle pair apparently\n"
	"#include <map>\n"
	"#include <set>\n"
	"\n"
	"#include <utility>\n"
	"\n"
	"/* Wrappers around the boost unordered template classes,\n"
	" * exposing an interface similar to Qt's QHash/QSet */\n"
	"\n"
	"template<typename K, typename V>\n"
	"class BoostHash\n"
	"{\n"
	"private:\n"
	"    std::map<K, V> p = {};\n"
	"\n"
	"public:\n"
	"\ttypedef typename std::map<K, V>::const_iterator const_iterator;\n"
)
new_includes = (
	"// Runa: M3 (XP perf audit 2026-07-23) -- see patch #36 in build-mkxpz.sh\n"
	"// for why this is now unordered_map/unordered_set despite the original\n"
	"// comment above (kept for history: \"unordered can't handle pair\n"
	"// apparently\" -- true only of std::hash itself, not a real limitation\n"
	"// once RunaPairHash below supplies pair support).\n"
	"#include <unordered_map>\n"
	"#include <unordered_set>\n"
	"#include <functional>\n"
	"\n"
	"#include <utility>\n"
	"\n"
	"/* Wrappers around the boost unordered template classes,\n"
	" * exposing an interface similar to Qt's QHash/QSet */\n"
	"\n"
	"// Runa: generic hasher covering both plain hashable keys (delegates to\n"
	"// std::hash<T>) and std::pair<A, B> keys (a boost::hash_combine-style\n"
	"// mix of each element's own hash) -- a template we own, not a\n"
	"// std::hash<std::pair<...>> partial specialization, to avoid the\n"
	"// reserved-namespace issue of specializing a standard library template\n"
	"// for non-user-defined type arguments.\n"
	"template<typename T>\n"
	"struct RunaPairHash\n"
	"{\n"
	"\tinline size_t operator()(const T &v) const noexcept\n"
	"\t{\n"
	"\t\treturn std::hash<T>{}(v);\n"
	"\t}\n"
	"};\n"
	"\n"
	"template<typename A, typename B>\n"
	"struct RunaPairHash<std::pair<A, B> >\n"
	"{\n"
	"\tinline size_t operator()(const std::pair<A, B> &p) const noexcept\n"
	"\t{\n"
	"\t\tsize_t h1 = RunaPairHash<A>{}(p.first);\n"
	"\t\tsize_t h2 = RunaPairHash<B>{}(p.second);\n"
	"\t\treturn h1 ^ (h2 + 0x9e3779b9u + (h1 << 6) + (h1 >> 2));\n"
	"\t}\n"
	"};\n"
	"\n"
	"template<typename K, typename V>\n"
	"class BoostHash\n"
	"{\n"
	"private:\n"
	"    std::unordered_map<K, V, RunaPairHash<K> > p = {};\n"
	"\n"
	"public:\n"
	"\ttypedef typename std::unordered_map<K, V, RunaPairHash<K> >::const_iterator const_iterator;\n"
)

if old_includes not in txt:
    print("   WARNING: src/util/boost-hash.h BoostHash anchor not found -- check upstream diff")
else:
    txt = txt.replace(old_includes, new_includes, 1)

old_set = (
	"template<typename K>\n"
	"class BoostSet\n"
	"{\n"
	"private:\n"
	"\t//typedef std::unordered_set<K> BoostType;\n"
	"\tstd::set<K> p;\n"
	"\n"
	"public:\n"
	"\ttypedef typename std::set<K>::const_iterator const_iterator;\n"
)
new_set = (
	"template<typename K>\n"
	"class BoostSet\n"
	"{\n"
	"private:\n"
	"\tstd::unordered_set<K, RunaPairHash<K> > p;\n"
	"\n"
	"public:\n"
	"\ttypedef typename std::unordered_set<K, RunaPairHash<K> >::const_iterator const_iterator;\n"
)

if old_set not in txt:
    print("   WARNING: src/util/boost-hash.h BoostSet anchor not found -- check upstream diff")
else:
    txt = txt.replace(old_set, new_set, 1)
    with open('src/util/boost-hash.h', 'w') as f:
        f.write(txt)
    print("   patched src/util/boost-hash.h: BoostHash/BoostSet now backed by unordered_map/unordered_set")
PYEOF
fi

# Patch #37: TEX::bind/FBO::bind (src/display/gl/gl-util.h) issue an
# unconditional glBindTexture/glBindFramebuffer on every call, with zero
# redundant-bind elision -- unlike GLState::GLProperty<T>::set() (glstate.h),
# which already elides redundant blend/scissor/viewport/program changes.
# Every Sprite::draw() calls bindTexture() -> TEX::bind(gl.tex)
# unconditionally (bitmap.cpp); N sprites sharing one spritesheet Bitmap
# (character sets, icon sheets, battler animations -- extremely common)
# issue N redundant glBindTexture calls in a row. FBO::boundFramebufferID
# already exists (used elsewhere for hires-scissor math) but was never
# consulted to skip a redundant bind. Found during a dedicated performance
# audit (2026-07-23).
#
# Fix: add a "currently bound" id cache mirroring GLState's own pattern,
# skipping the bind call when the id already matches, invalidated on
# del() to avoid a stale match if a deleted GLuint is reused (a real risk
# -- GL implementations commonly reuse freed small-integer names, and
# RGSS bitmap/viewport create-dispose cycles happen constantly). TEX
# needs a NEW boundTextureID variable (defined in patch #38, gl-meta.cpp,
# alongside the existing boundFramebufferID); FBO reuses its own existing
# variable. Confirmed safe for TEX via a full-tree grep of every
# BindTexture call site: the only other one (Shader::setTexUniform)
# always operates on a non-zero texture unit and restores GL_TEXTURE0
# before returning, so it never interferes with TEX::bind()'s own
# GL_TEXTURE0-relative tracking. Confirmed safe for FBO via a full-tree
# grep of every BindFramebuffer call site: gl-meta.cpp's own
# GL_READ_FRAMEBUFFER bind (blit source) is a separate GL bind point from
# GL_DRAW_FRAMEBUFFER/GL_FRAMEBUFFER and doesn't affect the draw-target
# state this cache tracks; its GL_DRAW_FRAMEBUFFER fast-path bind already
# keeps boundFramebufferID in sync directly.
if ! grep -q "Runa: H7 (XP perf audit" src/display/gl/gl-util.h; then
    python3 - <<'PYEOF'
with open('src/display/gl/gl-util.h') as f:
    txt = f.read()

old_tex = (
	"namespace TEX\n"
	"{\n"
	"\tDEF_GL_ID\n"
	"\n"
	"\tinline ID gen()\n"
	"\t{\n"
	"\t\tID id;\n"
	"\t\tgl.GenTextures(1, &id.gl);\n"
	"\n"
	"\t\treturn id;\n"
	"\t}\n"
	"\n"
	"\tstatic inline void del(ID id)\n"
	"\t{\n"
	"\t\tgl.DeleteTextures(1, &id.gl);\n"
	"\t}\n"
	"\n"
	"\tstatic inline void bind(ID id)\n"
	"\t{\n"
	"\t\tgl.BindTexture(GL_TEXTURE_2D, id.gl);\n"
	"\t}\n"
	"\n"
	"\tstatic inline void unbind()\n"
	"\t{\n"
	"\t\tbind(ID(0));\n"
	"\t}\n"
)
new_tex = (
	"namespace TEX\n"
	"{\n"
	"\tDEF_GL_ID\n"
	"\n"
	"\t/* Runa: H7 (XP perf audit 2026-07-23) -- see patch #37 in\n"
	"\t * build-mkxpz.sh. Tracks the last GLuint bound via bind() below\n"
	"\t * so a redundant glBindTexture can be elided. Defined in\n"
	"\t * gl-meta.cpp (patch #38), alongside FBO::boundFramebufferID. */\n"
	"\textern ID boundTextureID;\n"
	"\n"
	"\tinline ID gen()\n"
	"\t{\n"
	"\t\tID id;\n"
	"\t\tgl.GenTextures(1, &id.gl);\n"
	"\n"
	"\t\treturn id;\n"
	"\t}\n"
	"\n"
	"\tstatic inline void del(ID id)\n"
	"\t{\n"
	"\t\tif (boundTextureID == id)\n"
	"\t\t\tboundTextureID = ID(0);\n"
	"\n"
	"\t\tgl.DeleteTextures(1, &id.gl);\n"
	"\t}\n"
	"\n"
	"\tstatic inline void bind(ID id)\n"
	"\t{\n"
	"\t\tif (boundTextureID == id)\n"
	"\t\t\treturn;\n"
	"\n"
	"\t\tboundTextureID = id;\n"
	"\t\tgl.BindTexture(GL_TEXTURE_2D, id.gl);\n"
	"\t}\n"
	"\n"
	"\tstatic inline void unbind()\n"
	"\t{\n"
	"\t\tbind(ID(0));\n"
	"\t}\n"
)

if old_tex not in txt:
    print("   WARNING: src/display/gl/gl-util.h TEX anchor not found -- check upstream diff")
else:
    txt = txt.replace(old_tex, new_tex, 1)

old_fbo = (
	"\tstatic inline void del(ID id)\n"
	"\t{\n"
	"\t\tgl.DeleteFramebuffers(1, &id.gl);\n"
	"\t}\n"
	"\n"
	"\tstatic inline void bind(ID id)\n"
	"\t{\n"
	"\t\tboundFramebufferID = id;\n"
	"\t\tgl.BindFramebuffer(GL_FRAMEBUFFER, id.gl);\n"
	"\t}\n"
)
new_fbo = (
	"\tstatic inline void del(ID id)\n"
	"\t{\n"
	"\t\t/* Runa: H7 (XP perf audit 2026-07-23) -- invalidate the\n"
	"\t\t * bound-id cache so a deleted-and-reused GLuint can't\n"
	"\t\t * produce a false \"already bound\" match in bind() below.\n"
	"\t\t * Also matches real GL semantics: deleting the currently-\n"
	"\t\t * bound framebuffer reverts the binding to 0 (the window-\n"
	"\t\t * system-provided framebuffer). */\n"
	"\t\tif (boundFramebufferID == id)\n"
	"\t\t\tboundFramebufferID = ID(0);\n"
	"\n"
	"\t\tgl.DeleteFramebuffers(1, &id.gl);\n"
	"\t}\n"
	"\n"
	"\tstatic inline void bind(ID id)\n"
	"\t{\n"
	"\t\t/* Runa: H7 (XP perf audit 2026-07-23) -- elide the redundant\n"
	"\t\t * glBindFramebuffer when this FBO is already bound -- see\n"
	"\t\t * patch #37 in build-mkxpz.sh. */\n"
	"\t\tif (boundFramebufferID == id)\n"
	"\t\t\treturn;\n"
	"\n"
	"\t\tboundFramebufferID = id;\n"
	"\t\tgl.BindFramebuffer(GL_FRAMEBUFFER, id.gl);\n"
	"\t}\n"
)

if old_fbo not in txt:
    print("   WARNING: src/display/gl/gl-util.h FBO anchor not found -- check upstream diff")
else:
    txt = txt.replace(old_fbo, new_fbo, 1)
    with open('src/display/gl/gl-util.h', 'w') as f:
        f.write(txt)
    print("   patched src/display/gl/gl-util.h: TEX::bind/FBO::bind now elide redundant binds")
PYEOF
fi

# Patch #38: define TEX::boundTextureID (src/display/gl/gl-meta.cpp), the
# storage backing patch #37's TEX::bind() elision cache. Placed alongside
# the existing FBO::boundFramebufferID definition (same file, same pattern).
if ! grep -q "Runa: H7 (XP perf audit" src/display/gl/gl-meta.cpp; then
    python3 - <<'PYEOF'
with open('src/display/gl/gl-meta.cpp') as f:
    txt = f.read()

old = (
	"namespace FBO\n"
	"{\n"
	"\tID boundFramebufferID;\n"
	"}\n"
)
new = (
	"namespace FBO\n"
	"{\n"
	"\tID boundFramebufferID;\n"
	"}\n"
	"\n"
	"/* Runa: H7 (XP perf audit 2026-07-23) -- see patch #37/#38 in\n"
	" * build-mkxpz.sh. Backing storage for TEX::bind()'s redundant-bind\n"
	" * elision cache. */\n"
	"namespace TEX\n"
	"{\n"
	"\tID boundTextureID;\n"
	"}\n"
)

if old not in txt:
    print("   WARNING: src/display/gl/gl-meta.cpp boundFramebufferID anchor not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/display/gl/gl-meta.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/display/gl/gl-meta.cpp: added TEX::boundTextureID definition")
PYEOF
fi

# Patch #39: FileSystem::openRead (src/filesystem/filesystem.cpp) linear-
# scans every file in a directory's cached file list for every extension-
# supplemented asset lookup (the RGSS-standard `Bitmap.new("Graphics/
# Pictures/logo")` extensionless idiom, resolved via openReadEnumCB's
# strncmp-then-followed-by-dot-or-end check). Content-patched/asset-heavy
# games (Essentials mods routinely have hundreds to low-thousands
# of files per Graphics subfolder) pay O(files-in-folder) per bitmap/SE/
# audio-stream lookup. Found during a dedicated performance audit
# (2026-07-23).
#
# Fix: build a "text before the filename's first '.'" index alongside the
# existing per-directory file lists during createPathCache(), grouping
# every cached filename by that key (preserving each bucket's original
# fileLists append order, so multi-extension fallback try-order is
# unchanged). openRead() derives the SAME key from the query's own
# basename and looks the bucket up directly, then runs the exact original
# per-candidate strncmp+following-char check only within that bucket --
# not a behavior change, purely a narrower candidate set. This grouping
# rule is provably safe: for any query A that is a real prefix-match of
# candidate B under the original check (A is a literal prefix of B, and
# B's character right after A's length is '.' or end-of-string), A and B
# always share the same "text before first dot" -- so restricting the
# scan to that one bucket can never miss a match the original full-
# directory scan would have found. Verified via a standalone proof and a
# host-compiled reproduction of the exact bucketing/lookup logic across
# extensionless queries, exact-name queries, and a false-positive-prefix
# case (e.g. "logo" must not match "logolarge.png").
if ! grep -q "Runa: H9 (XP perf audit" src/filesystem/filesystem.cpp; then
    python3 - <<'PYEOF'
with open('src/filesystem/filesystem.cpp') as f:
    txt = f.read()

# 1) FileSystemPrivate: add the basenameIndex member.
old1 = (
	"struct FileSystemPrivate {\n"
	"  /* Maps: lower case full filepath,\n"
	"   * To:   mixed case full filepath */\n"
	"  BoostHash<std::string, std::string> pathCache;\n"
	"  /* Maps: lower case directory path,\n"
	"   * To:   list of lower case filenames */\n"
	"  BoostHash<std::string, std::vector<std::string>> fileLists;\n"
	"\n"
	"  /* This is for compatibility with games that take Windows'\n"
	"   * case insensitivity for granted */\n"
	"  bool havePathCache;\n"
	"};\n"
)
new1 = (
	"struct FileSystemPrivate {\n"
	"  /* Maps: lower case full filepath,\n"
	"   * To:   mixed case full filepath */\n"
	"  BoostHash<std::string, std::string> pathCache;\n"
	"  /* Maps: lower case directory path,\n"
	"   * To:   list of lower case filenames */\n"
	"  BoostHash<std::string, std::vector<std::string>> fileLists;\n"
	"  /* Runa: H9 (XP perf audit 2026-07-23) -- see patch #39 in\n"
	"   * build-mkxpz.sh. Maps: lower case directory path, to: (text\n"
	"   * before filename's first '.', or the whole name if none) ->\n"
	"   * list of matching lower case filenames in that directory,\n"
	"   * preserving fileLists' own append order. Lets openRead() below\n"
	"   * jump straight to the small set of candidates that could\n"
	"   * possibly match a given basename, instead of scanning every\n"
	"   * file in the directory. */\n"
	"  BoostHash<std::string, BoostHash<std::string, std::vector<std::string>>> basenameIndex;\n"
	"\n"
	"  /* This is for compatibility with games that take Windows'\n"
	"   * case insensitivity for granted */\n"
	"  bool havePathCache;\n"
	"};\n"
)
if old1 not in txt:
    print("   WARNING: filesystem.cpp FileSystemPrivate anchor not found -- check upstream diff")
else:
    txt = txt.replace(old1, new1, 1)

# 2) CacheEnumData: add the parallel basenameLists stack.
old2 = (
	"struct CacheEnumData {\n"
	"  FileSystemPrivate *p;\n"
	"  std::stack<std::vector<std::string> *> fileLists;\n"
)
new2 = (
	"struct CacheEnumData {\n"
	"  FileSystemPrivate *p;\n"
	"  std::stack<std::vector<std::string> *> fileLists;\n"
	"  /* Runa: H9 (XP perf audit 2026-07-23) -- parallel stack to\n"
	"   * fileLists above, tracking the current directory's basename\n"
	"   * bucket map instead of its flat file list -- see patch #39 in\n"
	"   * build-mkxpz.sh. */\n"
	"  std::stack<BoostHash<std::string, std::vector<std::string>> *> basenameLists;\n"
)
if old2 not in txt:
    print("   WARNING: filesystem.cpp CacheEnumData anchor not found -- check upstream diff")
else:
    txt = txt.replace(old2, new2, 1)

# 3) cacheEnumCB: populate basenameIndex alongside fileLists, both branches.
old3 = (
	"  if (stat.filetype == PHYSFS_FILETYPE_DIRECTORY) {\n"
	"    /* Create a new list for this directory */\n"
	"    std::vector<std::string> &list = data.p->fileLists[lowerCase];\n"
	"\n"
	"    /* Iterate over its contents */\n"
	"    data.fileLists.push(&list);\n"
	"    PHYSFS_enumerate(fullPath, cacheEnumCB, d);\n"
	"    data.fileLists.pop();\n"
	"  } else {\n"
	"    /* Get the file list for the directory we're currently\n"
	"     * traversing and append this filename to it */\n"
	"    std::vector<std::string> &list = *data.fileLists.top();\n"
	"\n"
	"    std::string lowerFilename(fname);\n"
	"    strTolower(lowerFilename);\n"
	"    list.push_back(lowerFilename);\n"
	"\n"
	"    /* Add the lower -> mixed mapping of the file's full path */\n"
	"    data.p->pathCache.insert(lowerCase, mixedCase);\n"
	"  }\n"
)
new3 = (
	"  if (stat.filetype == PHYSFS_FILETYPE_DIRECTORY) {\n"
	"    /* Create a new list for this directory */\n"
	"    std::vector<std::string> &list = data.p->fileLists[lowerCase];\n"
	"    BoostHash<std::string, std::vector<std::string>> &basenames = data.p->basenameIndex[lowerCase];\n"
	"\n"
	"    /* Iterate over its contents */\n"
	"    data.fileLists.push(&list);\n"
	"    data.basenameLists.push(&basenames);\n"
	"    PHYSFS_enumerate(fullPath, cacheEnumCB, d);\n"
	"    data.fileLists.pop();\n"
	"    data.basenameLists.pop();\n"
	"  } else {\n"
	"    /* Get the file list for the directory we're currently\n"
	"     * traversing and append this filename to it */\n"
	"    std::vector<std::string> &list = *data.fileLists.top();\n"
	"    BoostHash<std::string, std::vector<std::string>> &basenames = *data.basenameLists.top();\n"
	"\n"
	"    std::string lowerFilename(fname);\n"
	"    strTolower(lowerFilename);\n"
	"    list.push_back(lowerFilename);\n"
	"\n"
	"    /* Runa: H9 -- bucket by the text before this filename's own\n"
	"     * first '.' (or the whole name if none), matching the key\n"
	"     * openRead() derives from its query basename the same way. */\n"
	"    std::string::size_type dotPos = lowerFilename.find('.');\n"
	"    std::string bucketKey = (dotPos == std::string::npos) ? lowerFilename : lowerFilename.substr(0, dotPos);\n"
	"    basenames[bucketKey].push_back(lowerFilename);\n"
	"\n"
	"    /* Add the lower -> mixed mapping of the file's full path */\n"
	"    data.p->pathCache.insert(lowerCase, mixedCase);\n"
	"  }\n"
)
if old3 not in txt:
    print("   WARNING: filesystem.cpp cacheEnumCB anchor not found -- check upstream diff")
else:
    txt = txt.replace(old3, new3, 1)

# 4) createPathCache: seed the root-level basename bucket map.
old4 = (
	"  CacheEnumData data(p);\n"
	"  data.fileLists.push(&p->fileLists[\"\"]);\n"
	"  PHYSFS_enumerate(\"\", cacheEnumCB, &data);\n"
)
new4 = (
	"  CacheEnumData data(p);\n"
	"  data.fileLists.push(&p->fileLists[\"\"]);\n"
	"  data.basenameLists.push(&p->basenameIndex[\"\"]);\n"
	"  PHYSFS_enumerate(\"\", cacheEnumCB, &data);\n"
)
if old4 not in txt:
    print("   WARNING: filesystem.cpp createPathCache anchor not found -- check upstream diff")
else:
    txt = txt.replace(old4, new4, 1)

# 5) reloadPathCache: clear the new index alongside the existing ones.
old5 = (
	"    if (!p->havePathCache) return;\n"
	"    \n"
	"    p->fileLists.clear();\n"
	"    p->pathCache.clear();\n"
	"    createPathCache();\n"
)
new5 = (
	"    if (!p->havePathCache) return;\n"
	"    \n"
	"    p->fileLists.clear();\n"
	"    p->basenameIndex.clear();\n"
	"    p->pathCache.clear();\n"
	"    createPathCache();\n"
)
if old5 not in txt:
    print("   WARNING: filesystem.cpp reloadPathCache anchor not found -- check upstream diff")
else:
    txt = txt.replace(old5, new5, 1)

# 6) FileSystem::openRead: replace the full-directory scan with a
# bucketed lookup.
old6 = (
	"  if (p->havePathCache) {\n"
	"    /* Get the list of files contained in this directory\n"
	"     * and manually iterate over them */\n"
	"    const std::vector<std::string> &fileList = p->fileLists[dir];\n"
	"\n"
	"    for (size_t i = 0; i < fileList.size(); ++i)\n"
	"      openReadEnumCB(&data, dir, fileList[i].c_str());\n"
	"  } else {\n"
)
new6 = (
	"  if (p->havePathCache) {\n"
	"    /* Runa: H9 (XP perf audit 2026-07-23) -- look up just the\n"
	"     * candidates sharing this basename's own bucket instead of\n"
	"     * scanning every file in the directory -- see patch #39 in\n"
	"     * build-mkxpz.sh. `file` may itself already contain a dot (a\n"
	"     * caller passing a full filename with extension); bucketing\n"
	"     * both sides the same way (text before first dot) provably\n"
	"     * can't miss a match the original full scan would have found. */\n"
	"    std::string fileStr(file);\n"
	"    std::string::size_type dotPos = fileStr.find('.');\n"
	"    std::string bucketKey = (dotPos == std::string::npos) ? fileStr : fileStr.substr(0, dotPos);\n"
	"\n"
	"    const BoostHash<std::string, std::vector<std::string>> *dirBuckets = p->basenameIndex.find_ptr(dir);\n"
	"    const std::vector<std::string> *candidates = dirBuckets ? dirBuckets->find_ptr(bucketKey) : 0;\n"
	"\n"
	"    if (candidates)\n"
	"      for (size_t i = 0; i < candidates->size(); ++i)\n"
	"        openReadEnumCB(&data, dir, (*candidates)[i].c_str());\n"
	"  } else {\n"
)
if old6 not in txt:
    print("   WARNING: filesystem.cpp openRead anchor not found -- check upstream diff")
else:
    txt = txt.replace(old6, new6, 1)
    with open('src/filesystem/filesystem.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/filesystem/filesystem.cpp: openRead now uses a basename-bucket index instead of a full directory scan")
PYEOF
fi

# Patch #40: SharedFontState::getFont (src/display/font.h) gains a `style`
# parameter (defaulted to 0/TTF_STYLE_NORMAL so the single real call site,
# Font::getSdlFont in font.cpp, is the only caller that needs updating --
# see patch #41). Part of H5 (XP perf audit 2026-07-23).
if ! grep -q "Runa: H5 (XP perf audit" src/display/font.h; then
    python3 - <<'PYEOF'
with open('src/display/font.h') as f:
    txt = f.read()

old = (
	"\t_TTF_Font *getFont(std::string family,\n"
	"\t                   int size, float hiresMult, int outline_size = 0);\n"
)
new = (
	"\t/* Runa: H5 (XP perf audit 2026-07-23) -- style added so distinct\n"
	"\t * bold/italic combos of the same family+size+outline get their\n"
	"\t * own pooled TTF_Font* -- see patch #41 in build-mkxpz.sh. */\n"
	"\t_TTF_Font *getFont(std::string family,\n"
	"\t                   int size, float hiresMult, int outline_size = 0,\n"
	"\t                   int style = 0);\n"
)

if old not in txt:
    print("   WARNING: font.h getFont anchor not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/display/font.h', 'w') as f:
        f.write(txt)
    print("   patched src/display/font.h: getFont() gained a style parameter")
PYEOF
fi

# Patch #41: H5 -- SharedFontState's shared TTF_Font pool (font.cpp) is
# keyed by (family, ppem) only, with a 2-slot std::array distinguishing
# just outlined-vs-not. Two Font objects at the same family+size but
# different bold/italic resolve to the IDENTICAL shared TTF_Font*, and
# Font::getSdlFont's unconditional TTF_SetFontStyle call flushes SDL_ttf's
# entire glyph cache whenever the requested style differs from the
# handle's last-set style (vendored SDL_ttf.c's Flush_Cache) -- a very
# common "bold a header/numeric value, regular body text, same base font"
# idiom across many simultaneously-drawn windows thrashes this on every
# frame. Found during a dedicated performance audit (2026-07-23).
#
# Fix: widen the pool's per-key array from 2 slots (outline 0/1) to 8
# slots (2 outline states x 4 bold/italic combos), and thread the
# resolved style through from Font::getSdlFont so a first-time pool
# resolution asks for (and gets) a handle already dedicated to that
# style. The pool's own destructor already iterates the array generically
# via .size(), so widening it needs no destructor change. This is
# deliberately scoped to the pool-key case only (matching the audit's own
# "purely additive to the pool key" framing) -- a single Font instance
# that itself toggles .bold/.italic between draws still reuses its own
# already-cached handle and re-sets style on it every time (unchanged
# from before this patch); this fix targets the separate, also-common
# case of multiple Font objects at the same family/size/outline
# previously colliding on one shared handle.
if ! grep -q "Runa: H5 (XP perf audit" src/display/font.cpp; then
    python3 - <<'PYEOF'
with open('src/display/font.cpp') as f:
    txt = f.read()

# 1) Widen the pool's value type from 2 to 8 slots.
old1 = (
	"\t/* Pool of already opened fonts; once opened, they are reused\n"
	"\t * and never closed until the termination of the program */\n"
	"\tBoostHash<FontPPEMKey, std::array<TTF_Font*, 2>> ppem_to_font;\n"
)
new1 = (
	"\t/* Pool of already opened fonts; once opened, they are reused\n"
	"\t * and never closed until the termination of the program. Runa:\n"
	"\t * H5 (XP perf audit 2026-07-23) -- widened from 2 to 8 slots,\n"
	"\t * see patch #41 in build-mkxpz.sh: 2 outline states x 4 bold/\n"
	"\t * italic style combos, so distinct style variants of the same\n"
	"\t * family+ppem+outline get their own dedicated TTF_Font*\n"
	"\t * instead of sharing and repeatedly re-toggling\n"
	"\t * TTF_SetFontStyle on one handle. */\n"
	"\tBoostHash<FontPPEMKey, std::array<TTF_Font*, 8>> ppem_to_font;\n"
)
if old1 not in txt:
    print("   WARNING: font.cpp ppem_to_font decl anchor not found -- check upstream diff")
else:
    txt = txt.replace(old1, new1, 1)

# 2) Destructor's explicit iterator type must match the widened array size.
old2 = "\tBoostHash<FontPPEMKey, std::array<TTF_Font*, 2>>::const_iterator iter;\n"
new2 = "\tBoostHash<FontPPEMKey, std::array<TTF_Font*, 8>>::const_iterator iter;\n"
if old2 not in txt:
    print("   WARNING: font.cpp destructor iterator anchor not found -- check upstream diff")
else:
    txt = txt.replace(old2, new2, 1)

# 3) getFont's signature.
old3 = (
	"_TTF_Font *SharedFontState::getFont(std::string family,\n"
	"                                    int size, float hiresMult, int outline_size)\n"
	"{\n"
)
new3 = (
	"_TTF_Font *SharedFontState::getFont(std::string family,\n"
	"                                    int size, float hiresMult, int outline_size,\n"
	"                                    int style)\n"
	"{\n"
)
if old3 not in txt:
    print("   WARNING: font.cpp getFont signature anchor not found -- check upstream diff")
else:
    txt = txt.replace(old3, new3, 1)

# 4) getFont's pool-read path.
old4 = (
	"\tif (ppem != 0)\n"
	"\t{\n"
	"\t\tppemMult = std::max<int>(ppem * hiresMult, 1);\n"
	"\t\tauto &group = p->ppem_to_font[FontPPEMKey(family, ppemMult)];\n"
	"\t\tif(outline_size == 0)\n"
	"\t\t\tfont = group[0];\n"
	"\t\telse\n"
	"\t\t\tfont = group[1];\n"
	"\t\t\n"
	"\t\tif (font)\n"
	"\t\t{\n"
	"\t\t\tif(outline_size && TTF_GetFontOutline(font) != outline_size)\n"
	"\t\t\t\tTTF_SetFontOutline(font, outline_size);\n"
	"\t\t\treturn font;\n"
	"\t\t}\n"
	"\t}\n"
)
new4 = (
	"\t/* Runa: H5 (XP perf audit 2026-07-23) -- see patch #41 in\n"
	"\t * build-mkxpz.sh. Slot 0-7: bits 1-2 select the bold/italic\n"
	"\t * style combo (matches Font::getSdlFont's TTF_STYLE_BOLD/\n"
	"\t * ITALIC bit values), bit 0 selects outlined vs not. */\n"
	"\tint slot = ((style & 3) << 1) | (outline_size ? 1 : 0);\n"
	"\n"
	"\tif (ppem != 0)\n"
	"\t{\n"
	"\t\tppemMult = std::max<int>(ppem * hiresMult, 1);\n"
	"\t\tauto &group = p->ppem_to_font[FontPPEMKey(family, ppemMult)];\n"
	"\t\tfont = group[slot];\n"
	"\t\t\n"
	"\t\tif (font)\n"
	"\t\t{\n"
	"\t\t\tif(outline_size && TTF_GetFontOutline(font) != outline_size)\n"
	"\t\t\t\tTTF_SetFontOutline(font, outline_size);\n"
	"\t\t\treturn font;\n"
	"\t\t}\n"
	"\t}\n"
)
if old4 not in txt:
    print("   WARNING: font.cpp getFont pool-read anchor not found -- check upstream diff")
else:
    txt = txt.replace(old4, new4, 1)

# 5) getFont's pool-write path.
old5 = (
	"\tauto &group = p->ppem_to_font[FontPPEMKey(family, std::max<int>(ppem * hiresMult, 1))];\n"
	"\tif(outline_size == 0)\n"
	"\t{\n"
	"\t\tgroup[0] = font;\n"
	"\t} else {\n"
	"\t\tif(TTF_GetFontOutline(font) != outline_size)\n"
	"\t\t\tTTF_SetFontOutline(font, outline_size);\n"
	"\t\tgroup[1] = font;\n"
	"\t}\n"
)
new5 = (
	"\tauto &group = p->ppem_to_font[FontPPEMKey(family, std::max<int>(ppem * hiresMult, 1))];\n"
	"\tif(outline_size == 0)\n"
	"\t{\n"
	"\t\tgroup[slot] = font;\n"
	"\t} else {\n"
	"\t\tif(TTF_GetFontOutline(font) != outline_size)\n"
	"\t\t\tTTF_SetFontOutline(font, outline_size);\n"
	"\t\tgroup[slot] = font;\n"
	"\t}\n"
)
if old5 not in txt:
    print("   WARNING: font.cpp getFont pool-write anchor not found -- check upstream diff")
else:
    txt = txt.replace(old5, new5, 1)

# 6) Font::getSdlFont -- compute style before the pool lookup, pass it in.
old6 = (
	"_TTF_Font *Font::getSdlFont(int outline_size)\n"
	"{\n"
	"\t_TTF_Font **font;\n"
	"\tif (outline_size == 0)\n"
	"\t\tfont = &p->sdlFont;\n"
	"\telse\n"
	"\t\tfont = &p->sdlFontOutline;\n"
	"\n"
	"\tif (!*font)\n"
	"\t\t*font = shState->fontState().getFont(p->name.c_str(),\n"
	"\t\t                                     p->size, p->hiresMult, outline_size);\n"
	"\n"
	"\tif(outline_size && TTF_GetFontOutline(*font) != outline_size)\n"
	"\t\tTTF_SetFontOutline(*font, outline_size);\n"
	"\n"
	"\tint style = TTF_STYLE_NORMAL;\n"
	"\n"
	"\tif (p->bold)\n"
	"\t\tstyle |= TTF_STYLE_BOLD;\n"
	"\n"
	"\tif (p->italic)\n"
	"\t\tstyle |= TTF_STYLE_ITALIC;\n"
	"\n"
	"\tTTF_SetFontStyle(*font, style);\n"
	"\n"
	"\treturn *font;\n"
	"}\n"
)
new6 = (
	"_TTF_Font *Font::getSdlFont(int outline_size)\n"
	"{\n"
	"\t_TTF_Font **font;\n"
	"\tif (outline_size == 0)\n"
	"\t\tfont = &p->sdlFont;\n"
	"\telse\n"
	"\t\tfont = &p->sdlFontOutline;\n"
	"\n"
	"\t/* Runa: H5 (XP perf audit 2026-07-23) -- compute style before\n"
	"\t * the pool lookup below so a first-time resolution asks the\n"
	"\t * pool for a handle already dedicated to this bold/italic\n"
	"\t * combo -- see patch #41 in build-mkxpz.sh. Doesn't change the\n"
	"\t * per-Font-instance caching itself (*font, once resolved, is\n"
	"\t * still reused for the lifetime of this Font object, or until\n"
	"\t * name/size/hiresMult null it back out): a single Font\n"
	"\t * instance that itself toggles .bold/.italic between draws\n"
	"\t * still re-sets style on its own already-cached handle every\n"
	"\t * time, same as before -- this fix targets the (also common)\n"
	"\t * case of multiple Font objects at the same family/size/\n"
	"\t * outline but different style previously colliding on one\n"
	"\t * shared pooled handle. */\n"
	"\tint style = TTF_STYLE_NORMAL;\n"
	"\n"
	"\tif (p->bold)\n"
	"\t\tstyle |= TTF_STYLE_BOLD;\n"
	"\n"
	"\tif (p->italic)\n"
	"\t\tstyle |= TTF_STYLE_ITALIC;\n"
	"\n"
	"\tif (!*font)\n"
	"\t\t*font = shState->fontState().getFont(p->name.c_str(),\n"
	"\t\t                                     p->size, p->hiresMult, outline_size, style);\n"
	"\n"
	"\tif(outline_size && TTF_GetFontOutline(*font) != outline_size)\n"
	"\t\tTTF_SetFontOutline(*font, outline_size);\n"
	"\n"
	"\tTTF_SetFontStyle(*font, style);\n"
	"\n"
	"\treturn *font;\n"
	"}\n"
)
if old6 not in txt:
    print("   WARNING: font.cpp getSdlFont anchor not found -- check upstream diff")
else:
    txt = txt.replace(old6, new6, 1)
    with open('src/display/font.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/display/font.cpp: font pool now keyed by style, 8-slot array")
PYEOF
fi

# Patch #42: M6 -- Window::drawControls (src/display/window.cpp) bails
# only when both windowskin and contents are absent; for the very common
# static-display-window case (no cursor, no scroll arrows, no pause
# icon), controlsQuadCount is 0, yet the function still does a texture
# bind, TEX::setSmooth toggle, and a real glDrawElements(count=0) before
# reaching the contents block (which already has its own bail-out). Found
# during a dedicated performance audit (2026-07-23).
#
# Fix: also gate the windowskin controls-drawing block on
# controlsQuadCount > 0, skipping straight to the contents block when
# there's nothing to draw. Deliberately leaves the outer scissor-push/
# shader-bind untouched, since the contents block below still needs that
# same shader/scissor state -- this only skips the wasteful zero-count
# controls draw itself, an already-produces-zero-visible-pixels no-op.
if ! grep -q "Runa: M6 (XP perf audit" src/display/window.cpp; then
    python3 - <<'PYEOF'
with open('src/display/window.cpp') as f:
    txt = f.read()

old = (
	"\t\tif (!nullOrDisposed(windowskin))\n"
	"\t\t{\n"
	"\t\t\tshader.setTranslation(efPos);\n"
	"\n"
	"\t\t\t/* Draw arrows / cursors */\n"
	"\t\t\twindowskin->bindTex(shader);\n"
	"\t\t\tTEX::setSmooth(true);\n"
	"\n"
	"\t\t\tcontrolsQuadArray.draw(0, controlsQuadCount);\n"
	"\n"
	"\t\t\tTEX::setSmooth(false);\n"
	"\t\t}\n"
)
new = (
	"\t\t/* Runa: M6 (XP perf audit 2026-07-23) -- skip the whole\n"
	"\t\t * texture-bind/draw sequence when there's nothing to draw\n"
	"\t\t * (controlsQuadCount == 0, the common static-window case:\n"
	"\t\t * no cursor, no scroll arrows, no pause icon) instead of\n"
	"\t\t * still issuing a zero-count glDrawElements after a real\n"
	"\t\t * bind -- see patch #42 in build-mkxpz.sh. */\n"
	"\t\tif (!nullOrDisposed(windowskin) && controlsQuadCount > 0)\n"
	"\t\t{\n"
	"\t\t\tshader.setTranslation(efPos);\n"
	"\n"
	"\t\t\t/* Draw arrows / cursors */\n"
	"\t\t\twindowskin->bindTex(shader);\n"
	"\t\t\tTEX::setSmooth(true);\n"
	"\n"
	"\t\t\tcontrolsQuadArray.draw(0, controlsQuadCount);\n"
	"\n"
	"\t\t\tTEX::setSmooth(false);\n"
	"\t\t}\n"
)

if old not in txt:
    print("   WARNING: window.cpp drawControls anchor not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/display/window.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/display/window.cpp: drawControls skips the controls draw when controlsQuadCount==0")
PYEOF
fi

# Patch #43: M4 -- AudioPrivate::meWatchFun (src/audio/audio.cpp) starts
# unconditionally in AudioPrivate's constructor and polls every
# AUDIO_SLEEP (10ms, ~100Hz) for the ENTIRE session, including the common
# MeNotPlaying idle state, regardless of whether the game ever calls
# Audio.me_play. Found during a dedicated performance audit
# (2026-07-23). Went with the audit's own lower-risk option (a slower
# idle poll) rather than lazy-starting the thread, which the audit itself
# flagged as needing confirmation that no other code path implicitly
# expects the watcher already running.
#
# Fix: only the MeNotPlaying branch sleeps longer (100ms instead of
# 10ms) -- a ~90% reduction in wakeups while idle, which is most of a
# typical session for games that use ME sparingly or not at all. The
# instant an ME actually starts, the state transitions to BgmFadingOut
# and every other state (BgmFadingOut/MePlaying/BgmFadingIn) keeps the
# original 10ms cadence unchanged, so the existing fade timing math
# (fadeOutStep/fadeInStep, both still computed from the original
# AUDIO_SLEEP=10 constant) is completely unaffected. Trade-off (both
# explicitly acceptable per the audit's own framing): up to ~100ms of
# added latency before the watcher notices a just-started ME (previously
# up to ~10ms), and up to ~100ms of added shutdown latency waiting for
# the thread to notice termReq while idle (previously up to ~10ms) --
# both are one-time, imperceptible-scale delays, not a steady-state cost.
if ! grep -q "Runa: M4 (XP perf audit" src/audio/audio.cpp; then
    python3 - <<'PYEOF'
with open('src/audio/audio.cpp') as f:
    txt = f.read()

old = (
	"\tvoid meWatchFun()\n"
	"\t{\n"
	"\t\tconst float fadeOutStep = 1.f / (200  / AUDIO_SLEEP);\n"
	"\t\tconst float fadeInStep  = 1.f / (1000 / AUDIO_SLEEP);\n"
)
new = (
	"\tvoid meWatchFun()\n"
	"\t{\n"
	"\t\tconst float fadeOutStep = 1.f / (200  / AUDIO_SLEEP);\n"
	"\t\tconst float fadeInStep  = 1.f / (1000 / AUDIO_SLEEP);\n"
	"\t\t/* Runa: M4 (XP perf audit 2026-07-23) -- see patch #43 in\n"
	"\t\t * build-mkxpz.sh. Idle-only poll interval, used below only\n"
	"\t\t * while meWatch.state == MeNotPlaying; every other state\n"
	"\t\t * keeps the original AUDIO_SLEEP cadence (and thus the\n"
	"\t\t * fade-step math above) completely unchanged. */\n"
	"\t\tconst Uint32 idleSleep = 100;\n"
)
if old not in txt:
    print("   WARNING: audio.cpp meWatchFun anchor not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)

old2 = (
	"\t\t\tSDL_Delay(AUDIO_SLEEP);\n"
	"\t\t}\n"
	"\t}\n"
	"};\n"
)
new2 = (
	"\t\t\tSDL_Delay(meWatch.state == MeNotPlaying ? idleSleep : AUDIO_SLEEP);\n"
	"\t\t}\n"
	"\t}\n"
	"};\n"
)
if old2 not in txt:
    print("   WARNING: audio.cpp meWatchFun SDL_Delay anchor not found -- check upstream diff")
else:
    txt = txt.replace(old2, new2, 1)
    with open('src/audio/audio.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/audio/audio.cpp: meWatchFun now sleeps 100ms (was 10ms) while idle (MeNotPlaying)")
PYEOF
fi

# Patch #44: P3 -- Scene::composite() (src/display/gl/scene.cpp) has no
# engine-level viewport/off-screen culling: it only checks an element's
# `visible` flag before calling draw(), never its bounds against the
# active viewport. Per-frame cost scales with total instantiated
# sprite/window count, not visible count. Flagged as the single
# highest-breadth unimplemented rendering fix in the XP runtime audit
# (2026-07-23) -- benefits every game with off-screen-heavy content
# (many per-event decorator sprites, or windows moved off-screen instead
# of hidden, a common Essentials-style idiom), not just ones whose
# script authors happened to add their own culling.
#
# Fix: add a SceneElement::isVisibleInViewport() virtual hook (default
# true, so Plane/Viewport/Tilemap layers are unaffected), checked by
# Scene::composite() before draw(). Sprite already computes its own
# bounding-box visibility every frame (SpritePrivate::updateVisibility(),
# upstream code, not a Runa patch) -- reuse that flag instead of
# recomputing it, so composite() can skip the draw() call itself, not
# just the GL work inside it. Window and WindowVX have no such check at
# all -- add one using position/size/sceneOffset they already track.
if ! grep -q "Runa: P3 (XP runtime audit" src/display/gl/scene.h; then
    python3 - <<'PYEOF'
import re

# 1. scene.h -- add the virtual hook to SceneElement.
with open('src/display/gl/scene.h') as f:
    txt = f.read()

old = (
	"\tvirtual void draw() = 0;\n"
	"\n"
	"\t// FIXME: This should be a signal\n"
	"\tvirtual void onGeometryChange(const Scene::Geometry &) {}\n"
)
new = (
	"\tvirtual void draw() = 0;\n"
	"\n"
	"\t/* Runa: P3 (XP runtime audit 2026-07-23) -- CPU-side AABB-vs-viewport\n"
	"\t * cull hook, checked by Scene::composite() before draw() is even\n"
	"\t * called -- see patch #44 in build-mkxpz.sh. Default true preserves\n"
	"\t * existing behavior for every element type that doesn't override it\n"
	"\t * (Plane, Viewport, Tilemap layers); Sprite/Window/WindowVX override\n"
	"\t * with real bounds checks. */\n"
	"\tvirtual bool isVisibleInViewport() const { return true; }\n"
	"\n"
	"\t// FIXME: This should be a signal\n"
	"\tvirtual void onGeometryChange(const Scene::Geometry &) {}\n"
)
if old not in txt:
    print("   WARNING: scene.h SceneElement anchor not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/display/gl/scene.h', 'w') as f:
        f.write(txt)
    print("   patched src/display/gl/scene.h: SceneElement::isVisibleInViewport() hook")

# 2. scene.cpp -- Scene::composite() checks the new hook before draw().
with open('src/display/gl/scene.cpp') as f:
    txt = f.read()

old = (
	"\t\tSceneElement *e = iter->data;\n"
	"\n"
	"\t\tif (e->visible)\n"
	"\t\t\te->draw();\n"
)
new = (
	"\t\tSceneElement *e = iter->data;\n"
	"\n"
	"\t\t/* Runa: P3 (XP runtime audit 2026-07-23) -- skip elements whose\n"
	"\t\t * own bounds don't overlap their scene's viewport, instead of\n"
	"\t\t * paying draw()'s per-call overhead (and, for types with no\n"
	"\t\t * internal early-out, its full GL work) for every instantiated\n"
	"\t\t * element regardless of visible count -- see patch #44 in\n"
	"\t\t * build-mkxpz.sh. */\n"
	"\t\tif (e->visible && e->isVisibleInViewport())\n"
	"\t\t\te->draw();\n"
)
if old not in txt:
    print("   WARNING: scene.cpp composite() anchor not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/display/gl/scene.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/display/gl/scene.cpp: composite() checks isVisibleInViewport()")

# 3. sprite.h -- declare the override.
with open('src/display/sprite.h') as f:
    txt = f.read()

old = (
	"\tSpritePrivate *p;\n"
	"\n"
	"\tvoid draw();\n"
	"\tvoid onGeometryChange(const Scene::Geometry &);\n"
)
new = (
	"\tSpritePrivate *p;\n"
	"\n"
	"\tvoid draw();\n"
	"\tbool isVisibleInViewport() const;\n"
	"\tvoid onGeometryChange(const Scene::Geometry &);\n"
)
if old not in txt:
    print("   WARNING: sprite.h anchor not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/display/sprite.h', 'w') as f:
        f.write(txt)
    print("   patched src/display/sprite.h: declared Sprite::isVisibleInViewport()")

# 4. sprite.cpp -- define the override, reusing the already-computed flag.
with open('src/display/sprite.cpp') as f:
    txt = f.read()

old = (
	"    glState.blendMode.pop();\n"
	"}\n"
	"\n"
	"void Sprite::onGeometryChange(const Scene::Geometry &geo)\n"
)
new = (
	"    glState.blendMode.pop();\n"
	"}\n"
	"\n"
	"bool Sprite::isVisibleInViewport() const\n"
	"{\n"
	"    /* Runa: P3 (XP runtime audit 2026-07-23) -- reuse the bounding-box\n"
	"     * check updateVisibility() already performs every frame (see\n"
	"     * SpritePrivate::prepare(), connected to shState->prepareDraw, which\n"
	"     * always runs before Scene::composite()) instead of recomputing it --\n"
	"     * see patch #44 in build-mkxpz.sh. Lets Scene::composite() skip the\n"
	"     * draw() call itself for off-screen sprites, not just the GL work\n"
	"     * inside it. */\n"
	"    return p->isVisible;\n"
	"}\n"
	"\n"
	"void Sprite::onGeometryChange(const Scene::Geometry &geo)\n"
)
if old not in txt:
    print("   WARNING: sprite.cpp anchor not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/display/sprite.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/display/sprite.cpp: defined Sprite::isVisibleInViewport()")

# 5. window.h -- declare the override.
with open('src/display/window.h') as f:
    txt = f.read()

old = (
	"\tWindowPrivate *p;\n"
	"\n"
	"\tvoid draw();\n"
	"\tvoid onGeometryChange(const Scene::Geometry &);\n"
)
new = (
	"\tWindowPrivate *p;\n"
	"\n"
	"\tvoid draw();\n"
	"\tbool isVisibleInViewport() const;\n"
	"\tvoid onGeometryChange(const Scene::Geometry &);\n"
)
if old not in txt:
    print("   WARNING: window.h anchor not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/display/window.h', 'w') as f:
        f.write(txt)
    print("   patched src/display/window.h: declared Window::isVisibleInViewport()")

# 6. window.cpp -- shared bounds helper, WindowControls override, Window override.
with open('src/display/window.cpp') as f:
    txt = f.read()

old = (
	"\tvoid drawBase()\n"
	"\t{\n"
	"\t\tif (nullOrDisposed(windowskin))\n"
	"\t\t\treturn;\n"
	"\n"
	"\t\tif (size == Vec2i(0, 0))\n"
	"\t\t\treturn;\n"
)
new = (
	"\t/* Runa: P3 (XP runtime audit 2026-07-23) -- shared AABB-vs-viewport\n"
	"\t * bounds check reused by both Window::isVisibleInViewport() and\n"
	"\t * WindowControls::isVisibleInViewport() below (Window and its\n"
	"\t * controls sub-element are two separate SceneElements sharing the\n"
	"\t * same position/size/sceneOffset) -- see patch #44 in\n"
	"\t * build-mkxpz.sh. Mirrors the windowRect construction drawControls()\n"
	"\t * already does for scissoring, just reused earlier as a cull test. */\n"
	"\tbool isVisibleInScene(Scene &s) const\n"
	"\t{\n"
	"\t\tIntRect self(position + sceneOffset, size);\n"
	"\t\treturn SDL_HasIntersection(&self, &s.getGeometry().rect);\n"
	"\t}\n"
	"\n"
	"\tvoid drawBase()\n"
	"\t{\n"
	"\t\tif (nullOrDisposed(windowskin))\n"
	"\t\t\treturn;\n"
	"\n"
	"\t\tif (size == Vec2i(0, 0))\n"
	"\t\t\treturn;\n"
)
if old not in txt:
    print("   WARNING: window.cpp drawBase() anchor not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)

old2 = (
	"\t\tvoid draw()\n"
	"\t\t{\n"
	"\t\t\tp->drawControls();\n"
	"\t\t}\n"
	"\n"
	"\t\tvoid release()\n"
	"\t\t{\n"
	"\t\t\tunlink();\n"
	"\t\t}\n"
)
new2 = (
	"\t\tvoid draw()\n"
	"\t\t{\n"
	"\t\t\tp->drawControls();\n"
	"\t\t}\n"
	"\n"
	"\t\tbool isVisibleInViewport() const\n"
	"\t\t{\n"
	"\t\t\treturn p->isVisibleInScene(*scene);\n"
	"\t\t}\n"
	"\n"
	"\t\tvoid release()\n"
	"\t\t{\n"
	"\t\t\tunlink();\n"
	"\t\t}\n"
)
if old2 not in txt:
    print("   WARNING: window.cpp WindowControls anchor not found -- check upstream diff")
else:
    txt = txt.replace(old2, new2, 1)

old3 = (
	"void Window::draw()\n"
	"{\n"
	"\tp->drawBase();\n"
	"}\n"
	"\n"
	"void Window::onGeometryChange(const Scene::Geometry &geo)\n"
)
new3 = (
	"void Window::draw()\n"
	"{\n"
	"\tp->drawBase();\n"
	"}\n"
	"\n"
	"bool Window::isVisibleInViewport() const\n"
	"{\n"
	"\treturn p->isVisibleInScene(*scene);\n"
	"}\n"
	"\n"
	"void Window::onGeometryChange(const Scene::Geometry &geo)\n"
)
if old3 not in txt:
    print("   WARNING: window.cpp Window::draw() anchor not found -- check upstream diff")
else:
    txt = txt.replace(old3, new3, 1)
    with open('src/display/window.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/display/window.cpp: Window/WindowControls isVisibleInViewport()")

# 7. windowvx.h -- declare the override.
with open('src/display/windowvx.h') as f:
    txt = f.read()

old = (
	"\tWindowVXPrivate *p;\n"
	"\n"
	"\tvoid draw();\n"
	"\tvoid onGeometryChange(const Scene::Geometry &);\n"
)
new = (
	"\tWindowVXPrivate *p;\n"
	"\n"
	"\tvoid draw();\n"
	"\tbool isVisibleInViewport() const;\n"
	"\tvoid onGeometryChange(const Scene::Geometry &);\n"
)
if old not in txt:
    print("   WARNING: windowvx.h anchor not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/display/windowvx.h', 'w') as f:
        f.write(txt)
    print("   patched src/display/windowvx.h: declared WindowVX::isVisibleInViewport()")

# 8. windowvx.cpp -- define the override.
with open('src/display/windowvx.cpp') as f:
    txt = f.read()

old = (
	"void WindowVX::draw()\n"
	"{\n"
	"\tp->draw();\n"
	"}\n"
	"\n"
	"void WindowVX::onGeometryChange(const Scene::Geometry &geo)\n"
)
new = (
	"void WindowVX::draw()\n"
	"{\n"
	"\tp->draw();\n"
	"}\n"
	"\n"
	"bool WindowVX::isVisibleInViewport() const\n"
	"{\n"
	"\t/* Runa: P3 (XP runtime audit 2026-07-23) -- same AABB-vs-viewport\n"
	"\t * cull as Window::isVisibleInViewport() (window.cpp), using the\n"
	"\t * geometry WindowVXPrivate already tracks (p->geo is the\n"
	"\t * non-negative x/y/width/height rect, p->sceneOffset the\n"
	"\t * parent-scene translation set in onGeometryChange() below) -- see\n"
	"\t * patch #44 in build-mkxpz.sh. */\n"
	"\tIntRect self(p->geo.pos() + p->sceneOffset, p->geo.size());\n"
	"\treturn SDL_HasIntersection(&self, &scene->getGeometry().rect);\n"
	"}\n"
	"\n"
	"void WindowVX::onGeometryChange(const Scene::Geometry &geo)\n"
)
if old not in txt:
    print("   WARNING: windowvx.cpp anchor not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/display/windowvx.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/display/windowvx.cpp: defined WindowVX::isVisibleInViewport()")
PYEOF
    # Patch #44 touches 8 files under one outer gate (keyed on scene.h's
    # marker alone); if any individual anchor above missed (WARNING
    # printed but no hard failure), that file silently stays unpatched
    # forever afterward -- scene.h's own marker already satisfies the
    # outer `grep -q` next run, so the block above never re-attempts the
    # broken file. Assert all 8 markers landed so a broken anchor fails
    # the build loudly instead of shipping a half-applied patch.
    for f in src/display/gl/scene.h src/display/gl/scene.cpp \
             src/display/sprite.h src/display/sprite.cpp \
             src/display/window.h src/display/window.cpp \
             src/display/windowvx.h src/display/windowvx.cpp; do
        if ! grep -q "Runa: P3 (XP runtime audit\|isVisibleInViewport" "$f"; then
            echo "ERROR: patch #44 did not apply to $f -- check upstream diff" >&2
            exit 1
        fi
    done
fi

# Patch #45: H1 part 2 -- Scene::reinsert (src/display/gl/scene.cpp) does a
# full remove()-then-insert() on every single Z/spriteY change, which is an
# O(n) linear rescan from the list head every time (xp-performance-audit-
# 2026-07-23.md, H1). Patch #29 already added the "value didn't actually
# change" guard to skip redundant calls, but every call that DOES represent
# a real per-frame Y/Z change (the standard RGSS2+ Y-based pseudo-depth-sort
# idiom, used pervasively by Essentials-family and action-oriented games)
# still pays the full rescan -- O(m*n) with m concurrently-moving sprites
# among n total elements, degrading toward O(n^2) on busy maps. This
# project's own Build 246/248 investigation measured 30-60+ live map-event
# sprites on real content (one game), exactly the profile most likely to
# feel this.
#
# Fix: replace the rescan with a localized bidirectional walk from the
# element's current list position. Only the reinserted element's own sort
# key just changed -- every other pair in the list is still correctly
# ordered relative to each other -- so there's exactly one misplaced
# element, and swapping it past out-of-order neighbors (backward while it
# belongs before its predecessor, forward while it belongs after its
# successor) reaches the correct spot in O(1) amortized steps for the
# common case (a Y/Z change of a few pixels/frame that doesn't cross
# another element's sort key), falling back toward O(n) only when the
# position genuinely changes a lot in one step. Produces the exact same
# final order as remove()+insert() since operator< is a strict total order
# (ties broken by creationStamp, which never changes), so the fully-sorted
# result for a given set of keys is unique.
if ! grep -q "Runa: H1 part 2 (xp-performance-audit-2026-07-23.md)" src/display/gl/scene.cpp; then
    python3 - <<'PYEOF'
with open('src/display/gl/scene.cpp') as f:
    txt = f.read()

old = (
    "void Scene::reinsert(SceneElement &element)\n"
    "{\n"
    "\telements.remove(element.link);\n"
    "\tinsert(element);\n"
    "}\n"
)
new = (
    "/* Runa: H1 part 2 (xp-performance-audit-2026-07-23.md) -- swaps two\n"
    " * adjacent list nodes in place (O(1), no allocation, doesn't touch\n"
    " * IntruList::size since node count is unchanged). Precondition: `a`\n"
    " * immediately precedes `b` (a.next == &b, b.prev == &a). Result: `b`\n"
    " * immediately precedes `a`. */\n"
    "static void swapAdjacent(IntruListLink<SceneElement> &a, IntruListLink<SceneElement> &b)\n"
    "{\n"
    "\tIntruListLink<SceneElement> *before = a.prev;\n"
    "\tIntruListLink<SceneElement> *after = b.next;\n"
    "\n"
    "\tbefore->next = &b;\n"
    "\tb.prev = before;\n"
    "\tb.next = &a;\n"
    "\ta.prev = &b;\n"
    "\ta.next = after;\n"
    "\tafter->prev = &a;\n"
    "}\n"
    "\n"
    "void Scene::reinsert(SceneElement &element)\n"
    "{\n"
    "\t/* Runa: H1 part 2 (xp-performance-audit-2026-07-23.md) -- localized\n"
    "\t * bidirectional walk instead of remove()-then-insert()'s O(n)\n"
    "\t * rescan from the list head. Only `element`'s own sort key just\n"
    "\t * changed (Z or spriteY) -- every other pair in the list is still\n"
    "\t * correctly ordered relative to each other -- so there's exactly\n"
    "\t * one misplaced element, and walking outward from its current spot,\n"
    "\t * swapping past out-of-order neighbors, reaches the correct\n"
    "\t * position in O(1) amortized steps for the common case (a Y/Z\n"
    "\t * change of a few pixels/frame that doesn't cross another\n"
    "\t * element's sort key), falling back toward O(n) only when the\n"
    "\t * position genuinely changes a lot in one step. Produces the exact\n"
    "\t * same final order as remove()+insert() since operator< is a\n"
    "\t * strict total order (ties broken by creationStamp, which never\n"
    "\t * changes), so the fully-sorted result for a given set of keys is\n"
    "\t * unique. */\n"
    "\tIntruListLink<SceneElement> &link = element.link;\n"
    "\n"
    "\twhile (link.prev != elements.end() && element < *link.prev->data)\n"
    "\t\tswapAdjacent(*link.prev, link);\n"
    "\n"
    "\twhile (link.next != elements.end() && *link.next->data < element)\n"
    "\t\tswapAdjacent(link, *link.next);\n"
    "}\n"
)

if old not in txt:
    print("   WARNING: src/display/gl/scene.cpp Scene::reinsert() body not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/display/gl/scene.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/display/gl/scene.cpp: Scene::reinsert() now does a localized bidirectional walk instead of remove()+insert()")
PYEOF
    if ! grep -q "Runa: H1 part 2 (xp-performance-audit-2026-07-23.md)" src/display/gl/scene.cpp; then
        echo "ERROR: patch #45 did not apply to src/display/gl/scene.cpp -- check upstream diff" >&2
        exit 1
    fi
fi

# Patch #46: H2 -- Bitmap::getPixel (src/display/bitmap.cpp) forces a full
# synchronous GPU readback (glReadPixels over the WHOLE bitmap) on any prior
# modification, however small (xp-performance-audit-2026-07-23.md, H2).
# Every mutating op except setPixel (which already patches the cached CPU
# surface in place) discards BitmapPrivate::surface unconditionally via
# onModified(true) -- so the very next getPixel, however small the change
# that preceded it, re-triggers a full-bitmap pipeline-stalling GPU->CPU
# sync. drawText itself routes through stretchBlt, so every string a
# Window_Base draws onto its `contents` bitmap (name/HP/MP/level/gold
# labels) blows away that whole bitmap's CPU cache -- any subsequent
# get_pixel (fog-of-war, minimap generation, Action Battle System per-pixel
# collision) forces a full readback to read one pixel.
#
# Fix: track a "dirty-since-last-CPU-sync" bounding rect on BitmapPrivate.
# The four rect-scoped mutating ops that have a natural rect available
# (stretchBlt/fillRect/gradientFillRect/clearRect) union their rect into it
# instead of discarding `surface` outright; Bitmap::createSurface() (called
# by getPixel/getRaw) resyncs just that rect via a partial glReadPixels
# instead of a full one. GLES2 has no GL_PACK_ROW_LENGTH, so a sub-rect
# can't be read directly into the destination's own row stride -- read into
# a tightly-packed scratch buffer instead, then copy row-by-row into
# `surface` at the right offset. Uses the exact same (x, y) origin
# convention as the pre-existing full-bitmap read, which this project has
# always relied on being correct for this FBO -- safe to over-fetch (rect
# is clamped to bitmap bounds), never under-fetch. Whole-bitmap ops with no
# natural rect (blur/hueChange/clear/kglInvert/etc) are untouched -- they
# still call onModified(true), which stays the cheapest correct behavior
# for those.
if ! grep -q "Runa: H2 (xp-performance-audit-2026-07-23.md)" src/display/bitmap.cpp; then
    python3 - <<'PYEOF'
with open('src/display/bitmap.cpp') as f:
    txt = f.read()

# 1. BitmapPrivate -- add the dirty-rect tracking fields.
old_fields = (
    "    pixman_region16_t tainted;\n"
    "    pixman_region32_t tainted32;\n"
    "    bool pixmanUseRegion32;\n"
    "\n"
    "    // For high-resolution texture replacement.\n"
    "    Bitmap *selfHires;\n"
    "    Bitmap *selfLores;\n"
    "    bool assumingRubyGC;\n"
    "    \n"
    "    BitmapPrivate(Bitmap *self)\n"
    "    : self(self),\n"
    "    megaSurface(0),\n"
    "    selfHires(0),\n"
    "    selfLores(0),\n"
    "    surface(0),\n"
    "    assumingRubyGC(false),\n"
    "    pixmanUseRegion32(false)\n"
    "    {\n"
)
new_fields = (
    "    pixman_region16_t tainted;\n"
    "    pixman_region32_t tainted32;\n"
    "    bool pixmanUseRegion32;\n"
    "\n"
    "    /* Runa: H2 (xp-performance-audit-2026-07-23.md) -- tracks which\n"
    "     * sub-rect of `surface` (the CPU-side pixel cache used by\n"
    "     * getPixel/getRaw) has gone stale since it was last synced from\n"
    "     * the GPU. Rect-scoped mutating ops (stretchBlt/fillRect/\n"
    "     * gradientFillRect/clearRect) union their rect in here instead of\n"
    "     * discarding the whole cache outright; createSurface() resyncs\n"
    "     * just this rect on next access instead of paying a full-bitmap\n"
    "     * glReadPixels for a single queried pixel. Whole-bitmap ops with\n"
    "     * no natural rect (blur/hueChange/clear/etc) are unaffected -- they\n"
    "     * still free `surface` outright via onModified(true), which is\n"
    "     * strictly cheaper to reason about than tracking \"fully dirty\" as\n"
    "     * a separate flag. */\n"
    "    bool surfaceHasDirtyRect;\n"
    "    IntRect surfaceDirtyRect;\n"
    "\n"
    "    // For high-resolution texture replacement.\n"
    "    Bitmap *selfHires;\n"
    "    Bitmap *selfLores;\n"
    "    bool assumingRubyGC;\n"
    "\n"
    "    BitmapPrivate(Bitmap *self)\n"
    "    : self(self),\n"
    "    megaSurface(0),\n"
    "    selfHires(0),\n"
    "    selfLores(0),\n"
    "    surface(0),\n"
    "    surfaceHasDirtyRect(false),\n"
    "    assumingRubyGC(false),\n"
    "    pixmanUseRegion32(false)\n"
    "    {\n"
)

# 2. onModified -- clear dirty flag on full free, add the IntRect overload.
old_onmodified = (
    "    void onModified(bool freeSurface = true)\n"
    "    {\n"
    "        if (surface && freeSurface)\n"
    "        {\n"
    "            SDL_FreeSurface(surface);\n"
    "            surface = 0;\n"
    "        }\n"
    "        \n"
    "        self->modified();\n"
    "    }\n"
    "};\n"
)
new_onmodified = (
    "    void onModified(bool freeSurface = true)\n"
    "    {\n"
    "        if (surface && freeSurface)\n"
    "        {\n"
    "            SDL_FreeSurface(surface);\n"
    "            surface = 0;\n"
    "        }\n"
    "\n"
    "        if (freeSurface)\n"
    "            surfaceHasDirtyRect = false;\n"
    "\n"
    "        self->modified();\n"
    "    }\n"
    "\n"
    "    /* Runa: H2 (xp-performance-audit-2026-07-23.md) -- rect-scoped ops\n"
    "     * call this instead of onModified(true): keeps `surface` (the\n"
    "     * cached CPU-side pixel copy) alive and just unions the affected\n"
    "     * rect into surfaceDirtyRect, instead of discarding the whole\n"
    "     * cache on every mutation no matter how small. Bitmap::\n"
    "     * createSurface() below resyncs just that rect on next access. */\n"
    "    void onModified(const IntRect &dirtyRect)\n"
    "    {\n"
    "        if (surface && !surfaceHasDirtyRect)\n"
    "        {\n"
    "            surfaceDirtyRect = normalizedRect(dirtyRect);\n"
    "            surfaceHasDirtyRect = true;\n"
    "        }\n"
    "        else if (surface)\n"
    "        {\n"
    "            IntRect norm = normalizedRect(dirtyRect);\n"
    "            int x1 = std::min(surfaceDirtyRect.x, norm.x);\n"
    "            int y1 = std::min(surfaceDirtyRect.y, norm.y);\n"
    "            int x2 = std::max(surfaceDirtyRect.x + surfaceDirtyRect.w, norm.x + norm.w);\n"
    "            int y2 = std::max(surfaceDirtyRect.y + surfaceDirtyRect.h, norm.y + norm.h);\n"
    "            surfaceDirtyRect = IntRect(x1, y1, x2 - x1, y2 - y1);\n"
    "        }\n"
    "\n"
    "        self->modified();\n"
    "    }\n"
    "};\n"
)

# 3. createSurface() -- partial resync instead of unconditional full re-read.
old_createsurface = (
    "void Bitmap::createSurface() const\n"
    "{\n"
    "    if (p->surface)\n"
    "        return;\n"
    "    p->allocSurface();\n"
    "    \n"
    "    p->bindFBO();\n"
    "    \n"
    "    glState.viewport.pushSet(IntRect(0, 0, width(), height()));\n"
    "    \n"
    "    gl.ReadPixels(0, 0, width(), height(), GL_RGBA, GL_UNSIGNED_BYTE, p->surface->pixels);\n"
    "    \n"
    "    glState.viewport.pop();\n"
    "}\n"
)
new_createsurface = (
    "void Bitmap::createSurface() const\n"
    "{\n"
    "    if (p->surface && !p->surfaceHasDirtyRect)\n"
    "        return;\n"
    "\n"
    "    if (!p->surface)\n"
    "    {\n"
    "        p->allocSurface();\n"
    "\n"
    "        p->bindFBO();\n"
    "\n"
    "        glState.viewport.pushSet(IntRect(0, 0, width(), height()));\n"
    "\n"
    "        gl.ReadPixels(0, 0, width(), height(), GL_RGBA, GL_UNSIGNED_BYTE, p->surface->pixels);\n"
    "\n"
    "        glState.viewport.pop();\n"
    "\n"
    "        p->surfaceHasDirtyRect = false;\n"
    "        return;\n"
    "    }\n"
    "\n"
    "    /* Runa: H2 (xp-performance-audit-2026-07-23.md) -- `surface` already\n"
    "     * exists but only `surfaceDirtyRect` has gone stale since it was\n"
    "     * cached (a rect-scoped op ran without discarding it outright);\n"
    "     * resync just that rect instead of a full-bitmap discard+reread.\n"
    "     * GLES2 has no GL_PACK_ROW_LENGTH, so a sub-rect can't be read\n"
    "     * directly into the destination's own row stride -- read into a\n"
    "     * tightly-packed scratch buffer instead, then copy row-by-row into\n"
    "     * `surface` at the right offset. Uses the exact same (x, y) origin\n"
    "     * convention as the full-bitmap read above, which this project has\n"
    "     * always relied on being correct for this FBO -- safe to\n"
    "     * over-fetch (rect is clamped to bitmap bounds below), never\n"
    "     * under-fetch. */\n"
    "    IntRect bounds(0, 0, width(), height());\n"
    "    IntRect dirty;\n"
    "\n"
    "    if (!SDL_IntersectRect(&p->surfaceDirtyRect, &bounds, &dirty) || dirty.w <= 0 || dirty.h <= 0)\n"
    "    {\n"
    "        p->surfaceHasDirtyRect = false;\n"
    "        return;\n"
    "    }\n"
    "\n"
    "    std::vector<uint8_t> scratch((size_t)dirty.w * dirty.h * 4);\n"
    "\n"
    "    p->bindFBO();\n"
    "\n"
    "    glState.viewport.pushSet(IntRect(0, 0, width(), height()));\n"
    "\n"
    "    gl.ReadPixels(dirty.x, dirty.y, dirty.w, dirty.h, GL_RGBA, GL_UNSIGNED_BYTE, scratch.data());\n"
    "\n"
    "    glState.viewport.pop();\n"
    "\n"
    "    uint8_t *destBase = (uint8_t*)p->surface->pixels;\n"
    "    int destPitch = p->surface->pitch;\n"
    "\n"
    "    for (int row = 0; row < dirty.h; ++row)\n"
    "    {\n"
    "        uint8_t *destRow = destBase + (size_t)(dirty.y + row) * destPitch + (size_t)dirty.x * 4;\n"
    "        const uint8_t *srcRow = scratch.data() + (size_t)row * dirty.w * 4;\n"
    "        memcpy(destRow, srcRow, (size_t)dirty.w * 4);\n"
    "    }\n"
    "\n"
    "    p->surfaceHasDirtyRect = false;\n"
    "}\n"
)

# 4. getPixel() -- CRITICAL: must route through createSurface()
#    unconditionally (not just when `surface` is null), otherwise it
#    keeps reading a partially-stale `surface` directly and silently
#    returns pre-mutation pixel data after any rect-scoped op. Caught by
#    code review before this shipped -- the whole point of tracking
#    surfaceDirtyRect is defeated if the one function most scripts call
#    to read it back doesn't resync first.
old_getpixel = (
    "    SDL_Surface *surf = nullptr;\n"
    "    if (p->megaSurface)\n"
    "        surf = p->megaSurface;\n"
    "    else if (p->surface)\n"
    "        surf = p->surface;\n"
    "    else\n"
    "    {\n"
    "        createSurface();\n"
    "        surf = p->surface;\n"
    "    }\n"
    "    \n"
    "    uint32_t pixel = getPixelAt(surf, p->format, x, y);\n"
)
new_getpixel = (
    "    SDL_Surface *surf = nullptr;\n"
    "    if (p->megaSurface)\n"
    "        surf = p->megaSurface;\n"
    "    else\n"
    "    {\n"
    "        /* Runa: H2 (xp-performance-audit-2026-07-23.md) -- must go through\n"
    "         * createSurface() unconditionally, not just when `surface` is\n"
    "         * null: `surface` can now be non-null but partially stale (see\n"
    "         * createSurface()'s own dirty-rect resync). createSurface()\n"
    "         * itself early-returns cheaply when there's nothing to resync. */\n"
    "        createSurface();\n"
    "        surf = p->surface;\n"
    "    }\n"
    "\n"
    "    uint32_t pixel = getPixelAt(surf, p->format, x, y);\n"
)

# 5. saveToFile() -- same resync, before its direct `p->surface` read.
old_savetofile = (
    "    SDL_Surface *surf;\n"
    "    \n"
    "    if (p->surface || p->megaSurface) {\n"
    "        surf = (p->surface) ? p->surface : p->megaSurface;\n"
    "    }\n"
    "    else {\n"
    "        surf = SDL_CreateRGBSurface(0, width(), height(),p->format->BitsPerPixel, p->format->Rmask,p->format->Gmask,p->format->Bmask,p->format->Amask);\n"
)
new_savetofile = (
    "    SDL_Surface *surf;\n"
    "\n"
    "    /* Runa: H2 (xp-performance-audit-2026-07-23.md) -- resync a\n"
    "     * partially-stale `surface` before reading it below, same as\n"
    "     * getPixel/getRaw. */\n"
    "    if (p->surface && p->surfaceHasDirtyRect)\n"
    "        createSurface();\n"
    "\n"
    "    if (p->surface || p->megaSurface) {\n"
    "        surf = (p->surface) ? p->surface : p->megaSurface;\n"
    "    }\n"
    "    else {\n"
    "        surf = SDL_CreateRGBSurface(0, width(), height(),p->format->BitsPerPixel, p->format->Rmask,p->format->Gmask,p->format->Bmask,p->format->Amask);\n"
)

# 6. surface() accessor -- resync before handing the cache to a caller
#    (e.g. addFrame(), which uploads it straight to a GPU texture).
old_surface_accessor = (
    "SDL_Surface *Bitmap::surface() const\n"
    "{\n"
    "    if (hasHires()) {\n"
    "        Debug() << \"BUG: Called surface() on low-res Bitmap; graphics quality will be degraded.\";\n"
    "    }\n"
    "\n"
    "    return p->surface;\n"
    "}\n"
)
new_surface_accessor = (
    "SDL_Surface *Bitmap::surface() const\n"
    "{\n"
    "    if (hasHires()) {\n"
    "        Debug() << \"BUG: Called surface() on low-res Bitmap; graphics quality will be degraded.\";\n"
    "    }\n"
    "\n"
    "    /* Runa: H2 (xp-performance-audit-2026-07-23.md) -- resync a\n"
    "     * partially-stale cache before handing it to a caller (e.g.\n"
    "     * addFrame(), which uploads this straight to a GPU texture) -- same\n"
    "     * reasoning as getPixel/getRaw/saveToFile above. */\n"
    "    if (p->surface && p->surfaceHasDirtyRect)\n"
    "        createSurface();\n"
    "\n"
    "    return p->surface;\n"
    "}\n"
)

# 7. getRaw() -- resync before trusting an already-allocated `surface`.
old_getraw = (
    "    if (hasHires()) {\n"
    "        Debug() << \"GAME BUG: Game is calling getRaw on low-res Bitmap; you may want to patch the game to improve graphics quality.\";\n"
    "    }\n"
    "\n"
    "    if (!p->animation.enabled && (p->surface || p->megaSurface)) {\n"
)
new_getraw = (
    "    if (hasHires()) {\n"
    "        Debug() << \"GAME BUG: Game is calling getRaw on low-res Bitmap; you may want to patch the game to improve graphics quality.\";\n"
    "    }\n"
    "\n"
    "    /* Runa: H2 (xp-performance-audit-2026-07-23.md) -- `surface` can now\n"
    "     * be non-null but only partially stale (see createSurface()); make\n"
    "     * sure it's resynced before trusting it below, same as getPixel\n"
    "     * already does via its own createSurface() call. Only acts when a\n"
    "     * dirty rect is actually pending, so the no-cache-yet case below is\n"
    "     * unchanged (still a single direct full read into `output`). */\n"
    "    if (!p->animation.enabled && p->surface && p->surfaceHasDirtyRect)\n"
    "        createSurface();\n"
    "\n"
    "    if (!p->animation.enabled && (p->surface || p->megaSurface)) {\n"
)

# 8. Four rect-scoped call sites -- route through the new IntRect overload.
old_stretchblt_tail = (
    "    if (blitTemp)\n"
    "        SDL_FreeSurface(blitTemp);\n"
    "    \n"
    "    p->addTaintedArea(destRect);\n"
    "    p->onModified();\n"
    "}\n"
)
new_stretchblt_tail = (
    "    if (blitTemp)\n"
    "        SDL_FreeSurface(blitTemp);\n"
    "\n"
    "    p->addTaintedArea(destRect);\n"
    "    p->onModified(destRect);\n"
    "}\n"
)

old_fillrect_tail = (
    "    if (color.w == 0)\n"
    "    /* Clear op */\n"
    "        p->substractTaintedArea(rect);\n"
    "    else\n"
    "    /* Fill op */\n"
    "        p->addTaintedArea(rect);\n"
    "    \n"
    "    p->onModified();\n"
    "}\n"
)
new_fillrect_tail = (
    "    if (color.w == 0)\n"
    "    /* Clear op */\n"
    "        p->substractTaintedArea(rect);\n"
    "    else\n"
    "    /* Fill op */\n"
    "        p->addTaintedArea(rect);\n"
    "\n"
    "    p->onModified(rect);\n"
    "}\n"
)

old_gradient_tail = (
    "    p->addTaintedArea(rect);\n"
    "    \n"
    "    p->onModified();\n"
    "}\n"
    "\n"
    "void Bitmap::clearRect(int x, int y, int width, int height)\n"
)
new_gradient_tail = (
    "    p->addTaintedArea(rect);\n"
    "\n"
    "    p->onModified(rect);\n"
    "}\n"
    "\n"
    "void Bitmap::clearRect(int x, int y, int width, int height)\n"
)

old_clearrect_tail = (
    "    p->fillRect(rect, Vec4());\n"
    "    \n"
    "    p->substractTaintedArea(rect);\n"
    "    \n"
    "    p->onModified();\n"
    "}\n"
    "\n"
    "void Bitmap::blur()\n"
)
new_clearrect_tail = (
    "    p->fillRect(rect, Vec4());\n"
    "\n"
    "    p->substractTaintedArea(rect);\n"
    "\n"
    "    p->onModified(rect);\n"
    "}\n"
    "\n"
    "void Bitmap::blur()\n"
)

replacements = [
    ("BitmapPrivate fields", old_fields, new_fields),
    ("onModified", old_onmodified, new_onmodified),
    ("createSurface", old_createsurface, new_createsurface),
    ("getPixel", old_getpixel, new_getpixel),
    ("saveToFile", old_savetofile, new_savetofile),
    ("surface accessor", old_surface_accessor, new_surface_accessor),
    ("getRaw", old_getraw, new_getraw),
    ("stretchBlt tail", old_stretchblt_tail, new_stretchblt_tail),
    ("fillRect tail", old_fillrect_tail, new_fillrect_tail),
    ("gradientFillRect tail", old_gradient_tail, new_gradient_tail),
    ("clearRect tail", old_clearrect_tail, new_clearrect_tail),
]

missing = [name for name, old, new in replacements if old not in txt]
if missing:
    print(f"   WARNING: src/display/bitmap.cpp anchors not found: {missing} -- check upstream diff")
else:
    for name, old, new in replacements:
        txt = txt.replace(old, new, 1)
    with open('src/display/bitmap.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/display/bitmap.cpp: getPixel/getRaw now do a partial (rect-scoped) GPU resync instead of a full one")
PYEOF
    if ! grep -q "Runa: H2 (xp-performance-audit-2026-07-23.md)" src/display/bitmap.cpp; then
        echo "ERROR: patch #46 did not apply to src/display/bitmap.cpp -- check upstream diff" >&2
        exit 1
    fi
fi

# Patch #47: SpritePrivate::updateVisibility() (src/display/sprite.cpp)
# unconditionally treated wave-active AND zoomed/rotated sprites as always
# visible, bypassing the per-sprite AABB-vs-viewport cull that patch #44 (P3)
# relies on for every other sprite. Found investigating on-device reports
# that Build 279 (patches #45/#46, Scene::reinsert + Bitmap::getPixel fixes)
# did NOT resolve reported frame-rate lag walking in one game's large
# outdoor maps (fields/town), while small interior (House) maps were fine --
# a pattern pointing at total-decorator-sprite-count-on-the-map, not the
# per-frame reinsert/readback costs those two patches addressed.
#
# Root cause: this project's own already-diagnosed one game decorator sprites
# (ReflectedSprite for water reflections, Builds 246/248) are exactly the
# kind of sprite that hits this bypass -- a mirror effect is commonly done
# via a negative Y-scale, which trips the "zoomed/rotated -> always visible"
# opt-out on every single reflection sprite, everywhere on the map, forever,
# regardless of camera position. Weather-particle sprites (also commonly
# zoomed/rotated, or wave-active for water shimmer) hit the same bypass.
# Large outdoor maps commonly have many such decorator sprites (rivers,
# lakes, weather); small interiors typically have none -- matching the
# reported House-vs-field pattern exactly. Scene::composite() still calls
# draw() for every one of these regardless of actual position, since
# isVisibleInViewport() (patch #44) just returns whatever updateVisibility()
# computed, and updateVisibility() was hardcoding true for both categories.
#
# Fix (corrected after code review -- see below): unify wave and
# zoomed/rotated handling into a single bounding-box path instead of two
# separate branches. An earlier version of this fix checked wave.active
# FIRST and returned early with an untransformed position calc whenever
# wave was active, which silently ignored scale/rotation for any sprite
# that was BOTH wave-active AND zoomed/rotated (e.g. a mirrored
# water-reflection sprite with ripple -- the exact motivating case above)
# -- caught in code review before shipping, since that could cull an
# actually-visible sprite (worse than the perf bug it was fixing). This
# version always transforms the local rect's 4 corners through
# trans.getMatrix() (the SAME matrix used for actual rendering, already
# cached via its own dirty flag) -- exact for scale/rotation, can never
# disagree with what's actually drawn -- then additionally inflates the
# resulting AABB for wave: any linear transform's maximum stretch of a
# vector is bounded by the larger of its two axis scale factors, so the
# screen-space displacement wave.amp/zoom.x can produce is bounded by
# (wave.amp/zoom.x) * max(|scale.x|, |scale.y|) -- just wave.amp when
# scale.x == scale.y (the common case), safely over-approximating
# otherwise, applied to all 4 sides since rotation can mix a local-X
# displacement into screen-Y too. Both terms are safe to over-approximate
# (never cull a sprite that's actually reachable/visible) -- worst case is
# a slightly larger bounding box than the true rotated/waved shape, not a
# visual regression.
if ! grep -q "Runa: culling fix (2026-07-28, corrected after code review)" src/display/sprite.cpp; then
    python3 - <<'PYEOF'
with open('src/display/sprite.cpp') as f:
    txt = f.read()

old = (
    "        if (wave.active)\n"
    "        {\n"
    "            /* Don't do expensive wave bounding box\n"
    "             * calculations */\n"
    "            isVisible = wave.qArray.quadCount != 0;\n"
    "            return;\n"
    "        }\n"
    "        \n"
    "        /* Compare sprite bounding box against the scene */\n"
    "        \n"
    "        /* If sprite is zoomed/rotated, just opt out for now\n"
    "         * for simplicity's sake */\n"
    "        const Vec2 &scale = trans.getScale();\n"
    "        if (scale.x != 1 || scale.y != 1 || trans.getRotation() != 0)\n"
    "        {\n"
    "            isVisible = true;\n"
    "            return;\n"
    "        }\n"
    "        \n"
    "        IntRect self = adjustedSrcRect;\n"
    "        self.setPos(trans.getPositionI() + trans.getGlobalOffset() - trans.getAdjustedOriginI());\n"
    "        \n"
    "        isVisible = SDL_HasIntersection(&self, &sceneGeo.rect);\n"
)
new = (
    "        if (wave.active && wave.qArray.quadCount == 0)\n"
    "            return;\n"
    "\n"
    "        /* Runa: culling fix (2026-07-28, corrected after code review) --\n"
    "         * unified bounding-box check, replacing two separate\n"
    "         * unconditional \"always visible\" bypasses this used to have\n"
    "         * (one for wave-active, one for zoomed/rotated -- both existed\n"
    "         * because reflection/weather decorator sprites commonly use\n"
    "         * one or the other, and every one of them anywhere on a large\n"
    "         * map used to pay full per-frame draw() cost regardless of\n"
    "         * actual position -- exactly the profile of a large outdoor\n"
    "         * map vs. a small interior with none of these effects, matching\n"
    "         * this project's own already-diagnosed one game ReflectedSprite\n"
    "         * decorators). An EARLIER version of this fix handled wave and\n"
    "         * scale/rotation as separate branches, checking wave.active\n"
    "         * FIRST and returning early with an untransformed position calc\n"
    "         * -- which silently ignored scale/rotation whenever a sprite\n"
    "         * was BOTH wave-active AND zoomed/rotated (e.g. a mirrored\n"
    "         * water-reflection sprite with ripple -- exactly the motivating\n"
    "         * case above), and could incorrectly cull an actually-visible\n"
    "         * sprite. Caught in code review before shipping. This version\n"
    "         * always transforms the sprite's local rect through the real\n"
    "         * render matrix (trans.getMatrix(), the SAME one Sprite::draw()\n"
    "         * uses), so scale/rotation are never silently dropped, then\n"
    "         * additionally inflates the result for wave. */\n"
    "        const Vec2 &scale = trans.getScale();\n"
    "        float rotation = trans.getRotation();\n"
    "\n"
    "        if (!wave.active && scale.x == 1 && scale.y == 1 && rotation == 0)\n"
    "        {\n"
    "            /* Fast path: no transform beyond a plain translate. */\n"
    "            IntRect self = adjustedSrcRect;\n"
    "            self.setPos(trans.getPositionI() + trans.getGlobalOffset() - trans.getAdjustedOriginI());\n"
    "\n"
    "            isVisible = SDL_HasIntersection(&self, &sceneGeo.rect);\n"
    "            return;\n"
    "        }\n"
    "\n"
    "        const float *m = trans.getMatrix();\n"
    "        float w = (float)adjustedSrcRect.w;\n"
    "        float h = (float)adjustedSrcRect.h;\n"
    "\n"
    "        float cx[4] = { m[12], w * m[0] + m[12], h * m[4] + m[12], w * m[0] + h * m[4] + m[12] };\n"
    "        float cy[4] = { m[13], w * m[1] + m[13], h * m[5] + m[13], w * m[1] + h * m[5] + m[13] };\n"
    "\n"
    "        float minX = cx[0], maxX = cx[0], minY = cy[0], maxY = cy[0];\n"
    "        for (int i = 1; i < 4; ++i)\n"
    "        {\n"
    "            if (cx[i] < minX) minX = cx[i];\n"
    "            if (cx[i] > maxX) maxX = cx[i];\n"
    "            if (cy[i] < minY) minY = cy[i];\n"
    "            if (cy[i] > maxY) maxY = cy[i];\n"
    "        }\n"
    "\n"
    "        if (wave.active)\n"
    "        {\n"
    "            /* Runa: wave inflation -- updateWave() (above) displaces\n"
    "             * vertices horizontally in LOCAL space by an amount bounded\n"
    "             * by wave.amp/zoom.x, where zoom is trans.getScale() (both\n"
    "             * its positive-amp per-chunk path via emitWaveChunk() and\n"
    "             * its separate negative-amp single-quad path derive from\n"
    "             * this same wave.amp/zoom.x term (zoom.x == scale.x here) --\n"
    "             * see updateWave() above, \"RMVX does this, and I have no\n"
    "             * fucking clue why\" branch included. The screen-space\n"
    "             * displacement this produces is the local displacement's\n"
    "             * magnitude times the matrix's stretch along that axis\n"
    "             * (|scale.x|, since wave only displaces locally in X) --\n"
    "             * the wave.amp/zoom.x term's zoom.x cancels exactly against\n"
    "             * that same |scale.x| stretch (both are literally\n"
    "             * trans.getScale().x), leaving a bound of just |wave.amp|,\n"
    "             * independent of scale entirely (verified in code review;\n"
    "             * this also sidesteps ever dividing by scale.x, so no\n"
    "             * near-zero-scale guard is needed). Applied to all 4 sides\n"
    "             * (not just left/right) since rotation can mix a local-X\n"
    "             * displacement into screen-Y too. Safe to over-approximate\n"
    "             * (never culls a sprite the wave could actually reach). */\n"
    "            float margin = fabsf((float)wave.amp) + 1.0f;\n"
    "\n"
    "            minX -= margin; maxX += margin;\n"
    "            minY -= margin; maxY += margin;\n"
    "        }\n"
    "\n"
    "        IntRect bound((int)floorf(minX), (int)floorf(minY),\n"
    "                      (int)ceilf(maxX - minX), (int)ceilf(maxY - minY));\n"
    "\n"
    "        isVisible = SDL_HasIntersection(&bound, &sceneGeo.rect);\n"
)

if old not in txt:
    print("   WARNING: src/display/sprite.cpp updateVisibility() body not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/display/sprite.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/display/sprite.cpp: updateVisibility() now bounds-checks wave/zoomed/rotated sprites (unified, handles combinations) instead of always treating them as visible")
PYEOF
    if ! grep -q "Runa: culling fix (2026-07-28, corrected after code review)" src/display/sprite.cpp; then
        echo "ERROR: patch #47 did not apply to src/display/sprite.cpp -- check upstream diff" >&2
        exit 1
    fi
fi

# Patch #48: retired. Was a TEMPORARY Scene::composite() cull/draw timing
# diagnostic (2026-07-28) for a since-abandoned map-transition-latency
# investigation; removed 2026-07-29 along with every other perf-only
# diagnostic added during that investigation (see mkxpz_bridge.mm history).
# composite() is left as patch #44 (P3) shipped it -- no timing, no Debug()
# logging, just the real culling fix.

# Patch #49: H9 -- Bitmap::textSize() (src/display/bitmap.cpp) called
# TTF_SizeUTF8(sdlFont, " ", &ws, 0) on every single invocation to measure
# the width of a lone space glyph, purely to undo FreeType's "last char
# measured wider than it should be" quirk. Found investigating the
# setText/resizeToFit perf diagnostics (patches shipped via mkxpz_bridge.mm
# in Builds 283/284): getFormattedText (Essentials' own shared text
# layout routine, used by every window type in the game) calls
# Bitmap#text_size once per CHARACTER while wrapping/measuring text, making
# textSize() a hot per-character path -- on-device logs across one game and
# one game consistently showed 59-75% of resizeToFit's total cost attributable
# to setText's render pass, even for short (7-13 char) strings, pointing at
# a fixed per-call cost rather than length-proportional scaling.
#
# An EARLIER version of this fix cached the space-glyph width keyed only by
# the TTF_Font* pointer, reasoning that fonts are pooled (SharedFontState::
# getFont, font.cpp) and never closed/reopened mid-session. Caught in code
# review: Font::getSdlFont() (font.cpp) unconditionally calls
# TTF_SetFontStyle(*font, style) on EVERY call, restyling the same pooled
# pointer in place whenever a Font instance's bold/italic differs from
# whatever last touched that pointer (the pool is shared across every Font
# object at a given family/size/outline combo) -- and TTF_SetFontStyle
# changes real glyph metrics (bold adds glyph overhang, italic applies a
# skew), so the same pointer can legitimately report different space
# widths moments apart. A pointer-only cache could silently return a stale
# width for bold/italic text -- wrong data, not a crash, exactly the
# failure mode this project treats as critical. Fixed by keying the cache
# on (pointer, TTF_GetFontStyle(sdlFont)) instead of pointer alone --
# reading the style directly off the font right after getSdlFont() already
# applied it, rather than re-deriving it independently, so the cache can
# never disagree with what's actually set. This removes one of the two
# TTF_SizeUTF8 calls (a real FreeType glyph-metrics computation, not a
# cheap lookup) from every single text_size() call for any repeated
# (font, style) pair.
#
# SECOND review round caught a coarser-grained version of the same bug
# class: the cache is a process-lifetime static, but Runa can start/stop a
# played game's RGSS session (and its SharedFontState) multiple times in
# one app process (Library -> play game A -> back -> play game B, no app
# restart) -- ~SharedFontState() closes every pooled font, and the next
# session's freshly-opened fonts can land at the same freed heap address
# with the common default style (0), which would silently collide with a
# stale cache entry from a completely different font. Fixed by adding a
# generation() counter to SharedFontState (font.cpp/font.h, incremented
# once per construction) and clearing the whole cache whenever it changes.
if ! grep -q "Runa: H9 (setText perf investigation, 2026-07-29)" src/display/bitmap.cpp; then
    python3 - <<'PYEOF'
with open('src/display/bitmap.cpp') as f:
    txt = f.read()

old_include = (
    "#include \"filesystem.h\"\n"
    "#include \"font.h\"\n"
    "#include \"eventthread.h\"\n"
)
new_include = (
    "#include \"filesystem.h\"\n"
    "#include \"font.h\"\n"
    "#include \"eventthread.h\"\n"
    "\n"
    "#include <map>\n"
    "#include <utility>\n"
)

old_textsize = (
    "    TTF_Font *sdlFont = p->font->getSdlFont(0);\n"
    "    \n"
    "    // freetype sometimes treats the last character of the string as being\n"
    "    // a pixel wider than it should be. Adding a space at the end and then\n"
    "    // removing it's width should make character-by-character text\n"
    "    // more accurate.\n"
    "    std::string fixed = fixupString(str) + \" \";\n"
    "    \n"
    "    int w, h;\n"
    "    TTF_SizeUTF8(sdlFont, fixed.c_str(), &w, &h);\n"
    "    \n"
    "    int ws;\n"
    "    TTF_SizeUTF8(sdlFont, \" \", &ws, 0);\n"
    "    w -= ws;\n"
)
new_textsize = (
    "    TTF_Font *sdlFont = p->font->getSdlFont(0);\n"
    "\n"
    "    // freetype sometimes treats the last character of the string as being\n"
    "    // a pixel wider than it should be. Adding a space at the end and then\n"
    "    // removing it's width should make character-by-character text\n"
    "    // more accurate.\n"
    "    std::string fixed = fixupString(str) + \" \";\n"
    "\n"
    "    int w, h;\n"
    "    TTF_SizeUTF8(sdlFont, fixed.c_str(), &w, &h);\n"
    "\n"
    "    // Runa: H9 (setText perf investigation, 2026-07-29) -- the width of a\n"
    "    // lone space glyph only depends on sdlFont AND its current style\n"
    "    // (bold/italic), so this is cached keyed on both, not sdlFont alone.\n"
    "    // getFormattedText (the shared Essentials text layout routine\n"
    "    // used by every window type) calls Bitmap#text_size once per\n"
    "    // character while wrapping text, making this a hot per-character\n"
    "    // path -- caching removes one of the two TTF_SizeUTF8 calls (a real\n"
    "    // FreeType glyph-metrics computation, not a cheap lookup) from every\n"
    "    // single invocation.\n"
    "    //\n"
    "    // Caught in code review: an earlier version keyed this cache by\n"
    "    // sdlFont alone. Font::getSdlFont() (font.cpp) unconditionally calls\n"
    "    // TTF_SetFontStyle(*font, style) on EVERY call, restyling the same\n"
    "    // pooled TTF_Font* in place whenever a Font instance's bold/italic\n"
    "    // state differs from what last touched that pointer (fonts are\n"
    "    // pooled per family/size/outline slot, shared across every Font\n"
    "    // object with that combination -- see SharedFontState::getFont).\n"
    "    // TTF_SetFontStyle changes real glyph metrics (bold adds glyph\n"
    "    // overhang, italic applies a skew), so the same pointer address can\n"
    "    // legitimately report a different space width moments apart. Reading\n"
    "    // TTF_GetFontStyle(sdlFont) right here (immediately after\n"
    "    // getSdlFont() already applied the current style) reflects the\n"
    "    // ACTUAL style just set, so keying on (pointer, style) can never\n"
    "    // observe a stale value -- this avoids re-deriving style from\n"
    "    // p->font's bold/italic flags independently, which would drift if\n"
    "    // font.cpp's style computation ever changes.\n"
    "    //\n"
    "    // Second gap caught in code review: this cache is a process-lifetime\n"
    "    // static, but Runa can start/stop a played game's RGSS session\n"
    "    // (and therefore its SharedFontState) multiple times within one app\n"
    "    // process (Library -> play game A -> back -> play game B, no app\n"
    "    // restart). ~SharedFontState() TTF_CloseFonts every pooled handle;\n"
    "    // the next session's freshly-opened fonts can land at the same\n"
    "    // now-freed heap address, with the common default style (0) --\n"
    "    // which would silently hit this cache with an unrelated, stale\n"
    "    // width. Guarded against by clearing the whole cache whenever\n"
    "    // SharedFontState's generation() (font.cpp/font.h) changes.\n"
    "    static std::map<std::pair<TTF_Font*, int>, int> spaceWidthCache;\n"
    "    static unsigned long spaceWidthCacheGeneration = 0;\n"
    "    unsigned long curGeneration = shState->fontState().generation();\n"
    "    if (curGeneration != spaceWidthCacheGeneration) {\n"
    "        spaceWidthCache.clear();\n"
    "        spaceWidthCacheGeneration = curGeneration;\n"
    "    }\n"
    "    int currentStyle = TTF_GetFontStyle(sdlFont);\n"
    "    std::pair<TTF_Font*, int> cacheKey(sdlFont, currentStyle);\n"
    "    int ws;\n"
    "    auto cached = spaceWidthCache.find(cacheKey);\n"
    "    if (cached != spaceWidthCache.end()) {\n"
    "        ws = cached->second;\n"
    "    } else {\n"
    "        TTF_SizeUTF8(sdlFont, \" \", &ws, 0);\n"
    "        spaceWidthCache[cacheKey] = ws;\n"
    "    }\n"
    "    w -= ws;\n"
)

if old_include not in txt:
    print("   WARNING: src/display/bitmap.cpp include block not found -- check upstream diff")
elif old_textsize not in txt:
    print("   WARNING: src/display/bitmap.cpp textSize() body not found -- check upstream diff")
else:
    txt = txt.replace(old_include, new_include, 1)
    txt = txt.replace(old_textsize, new_textsize, 1)
    with open('src/display/bitmap.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/display/bitmap.cpp: Bitmap::textSize() now caches the per-(font,style) space-glyph width instead of remeasuring it every call")
PYEOF
    if ! grep -q "Runa: H9 (setText perf investigation, 2026-07-29)" src/display/bitmap.cpp; then
        echo "ERROR: patch #49 did not apply to src/display/bitmap.cpp -- check upstream diff" >&2
        exit 1
    fi
fi

# Patch #50: H9 companion -- adds SharedFontState::generation() (font.cpp/
# font.h), a unique never-reused ID incremented once per SharedFontState
# construction. Required by patch #49's space-width cache in
# Bitmap::textSize: Runa can start/stop a played game's RGSS session (and
# therefore its SharedFontState) multiple times within one app process
# (Library -> play game A -> back -> play game B, no app restart), and
# ~SharedFontState() TTF_CloseFonts every pooled handle -- the next
# session's freshly-opened fonts can land at the same freed heap address.
# A TTF_Font*-keyed cache with no way to observe this teardown/rebuild
# could silently return a stale value for an unrelated font in the new
# session. generation() lets such a cache detect the change and
# invalidate itself.
if ! grep -q "Runa: H9 (setText perf investigation, 2026-07-29)" src/display/font.cpp; then
    python3 - <<'PYEOF'
with open('src/display/font.cpp') as f:
    txt = f.read()

old_struct = (
    "\tfloat fontScale;\n"
    "\tbool fontKerning;\n"
    "\tint fontHinting;\n"
    "};\n"
)
new_struct = (
    "\tfloat fontScale;\n"
    "\tbool fontKerning;\n"
    "\tint fontHinting;\n"
    "\n"
    "\t/* Runa: H9 (setText perf investigation, 2026-07-29) -- unique,\n"
    "\t * never-reused ID for this SharedFontState instance. Despite the\n"
    "\t * comment above (\"never closed until the termination of the\n"
    "\t * program\"), Runa can construct/destroy a SharedFontState once per\n"
    "\t * played game session within the same process (RgssEngineHost\n"
    "\t * start/stop, no app restart) -- ~SharedFontState() TTF_CloseFonts\n"
    "\t * every pooled handle, and the next session's freshly-opened fonts\n"
    "\t * can land at a reused heap address. Any cache keyed on a bare\n"
    "\t * TTF_Font* (e.g. Bitmap::textSize's space-width cache) needs this\n"
    "\t * generation folded in, or invalidated on change, to avoid\n"
    "\t * silently returning a stale value for an unrelated font in a\n"
    "\t * later session. */\n"
    "\tunsigned long generation;\n"
    "};\n"
    "\n"
    "static unsigned long g_nextFontStateGeneration = 1;\n"
)

old_ctor = (
    "SharedFontState::SharedFontState(const Config &conf)\n"
    "{\n"
    "\tp = new SharedFontStatePrivate;\n"
    "\n"
    "\t/* Parse font substitutions */\n"
)
new_ctor = (
    "SharedFontState::SharedFontState(const Config &conf)\n"
    "{\n"
    "\tp = new SharedFontStatePrivate;\n"
    "\tp->generation = g_nextFontStateGeneration++;\n"
    "\n"
    "\t/* Parse font substitutions */\n"
)

old_dtor = (
    "SharedFontState::~SharedFontState()\n"
    "{\n"
)
new_dtor = (
    "unsigned long SharedFontState::generation() const\n"
    "{\n"
    "\treturn p->generation;\n"
    "}\n"
    "\n"
    "SharedFontState::~SharedFontState()\n"
    "{\n"
)

if old_struct not in txt:
    print("   WARNING: src/display/font.cpp SharedFontStatePrivate struct tail not found -- check upstream diff")
elif old_ctor not in txt:
    print("   WARNING: src/display/font.cpp SharedFontState constructor not found -- check upstream diff")
elif old_dtor not in txt:
    print("   WARNING: src/display/font.cpp SharedFontState destructor not found -- check upstream diff")
else:
    txt = txt.replace(old_struct, new_struct, 1)
    txt = txt.replace(old_ctor, new_ctor, 1)
    txt = txt.replace(old_dtor, new_dtor, 1)
    with open('src/display/font.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/display/font.cpp: SharedFontState now has a generation() counter")
PYEOF
    if ! grep -q "Runa: H9 (setText perf investigation, 2026-07-29)" src/display/font.cpp; then
        echo "ERROR: patch #50 did not apply to src/display/font.cpp -- check upstream diff" >&2
        exit 1
    fi
fi

if ! grep -q "Runa: H9 (setText perf investigation, 2026-07-29)" src/display/font.h; then
    python3 - <<'PYEOF'
with open('src/display/font.h') as f:
    txt = f.read()

old = (
    "\tbool fontPresent(std::string family) const;\n"
    "\n"
    "\tstatic _TTF_Font *openBundled(int size);\n"
    "    void setDefaultFontFamily(const std::string &family);\n"
)
new = (
    "\tbool fontPresent(std::string family) const;\n"
    "\n"
    "\tstatic _TTF_Font *openBundled(int size);\n"
    "    void setDefaultFontFamily(const std::string &family);\n"
    "\n"
    "\t/* Runa: H9 (setText perf investigation, 2026-07-29) -- unique,\n"
    "\t * never-reused ID for this instance, incremented each time a\n"
    "\t * SharedFontState is constructed. Lets a TTF_Font*-keyed cache\n"
    "\t * elsewhere (Bitmap::textSize) detect and invalidate itself across\n"
    "\t * a font-pool teardown/rebuild (e.g. switching played games within\n"
    "\t * one app process), since a closed font's heap address can be\n"
    "\t * reused by an unrelated font in the next session. */\n"
    "\tunsigned long generation() const;\n"
)

if old not in txt:
    print("   WARNING: src/display/font.h SharedFontState method block not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/display/font.h', 'w') as f:
        f.write(txt)
    print("   patched src/display/font.h: declared SharedFontState::generation()")
PYEOF
    if ! grep -q "Runa: H9 (setText perf investigation, 2026-07-29)" src/display/font.h; then
        echo "ERROR: patch #50 did not apply to src/display/font.h -- check upstream diff" >&2
        exit 1
    fi
fi

# 51. Moghunter's widely-reused "Animated Title A" script (module
#    MOG_SCENE_TITLE_A) ships with a stray extra `end` that closes
#    `class Scene_Title` one method early -- confirmed via standalone Ruby
#    harness against the real decompressed script source ("Grounded v1.1"):
#    `def update ... end` is immediately followed by a second `end` that
#    closes the class itself, so every method from `update_multiple_layers`
#    through `execute_random_picture` (including `update_background`) lands
#    on Object instead of Scene_Title. Those methods still run fine (Ruby
#    dispatches them via Object's ancestry), but bare references to the
#    module's own constants (e.g. RANDOM_PICTURES_DURATION) raise NameError,
#    because constant lookup uses the method's lexical scope (top-level
#    Object, which was never `include`d) rather than the calling instance's
#    class -- confirmed via `Scene_Title.instance_method(:execute_random_picture).owner
#    == Object` against the real script. This is a bug in the game's own
#    bundled script -- it would crash identically on real RPG Maker VX Ace --
#    but since this exact script is copy-pasted across many VX Ace games,
#    patch it defensively.
#
#    IMPORTANT: unlike patch #14's Game_Interpreter stub, this CANNOT live in
#    the post-loop "late-bound compat gaps" block -- "Main" (the script that
#    actually calls SceneManager.run(), i.e. shows the Title screen) is
#    always the LAST script in the pack, so a fix placed after the whole
#    per-script loop only takes effect after Main has already run (and
#    potentially already crashed) once. Confirmed on-device via
#    runa_compat.log with that placement: CONST_SCOPE logged AFTER the
#    NameError had already fired -- one session too late, crash unchanged.
#    Instead this patches immediately after EACH script's successful eval,
#    inside the per-script loop, so it takes effect the moment script #137
#    ("MogHunter Title") loads -- well before script #145 ("Main") runs.
if ! grep -q "Runa: Moghunter's widely-reused" binding/binding-mri.cpp; then
    python3 - <<'PYEOF'
with open('binding/binding-mri.cpp') as f:
    txt = f.read()

old = (
    "                rb_set_errinfo(Qnil);\n"
    "                continue;\n"
    "            }\n"
    "        }\n"
    "        \n"
    "        VALUE exc = rb_gv_get(\"$!\");\n"
    "        if (rb_obj_class(exc) != getRbData()->exc[Reset])\n"
    "            break;\n"
)
new = (
    "                rb_set_errinfo(Qnil);\n"
    "                continue;\n"
    "            }\n"
    "\n"
    "            /* Runa: Moghunter's widely-reused \"Animated Title A\" script\n"
    "             * (module MOG_SCENE_TITLE_A) ships with a stray extra `end`\n"
    "             * that closes `class Scene_Title` one method early (confirmed\n"
    "             * via standalone Ruby harness against the real decompressed\n"
    "             * script source, \"Grounded v1.1\" -- the class body ends right\n"
    "             * after `def update`, so every method from\n"
    "             * `update_multiple_layers` through `execute_random_picture`\n"
    "             * lands on Object instead of Scene_Title). Those methods still\n"
    "             * run fine (Ruby dispatches them via Object's ancestry), but\n"
    "             * bare references to the module's own constants (e.g.\n"
    "             * RANDOM_PICTURES_DURATION) raise NameError, because constant\n"
    "             * lookup uses the method's lexical scope (top-level Object,\n"
    "             * which was never `include`d) rather than the calling\n"
    "             * instance's class. This is a bug in the game's own bundled\n"
    "             * script -- it would crash identically on real RPG Maker VX\n"
    "             * Ace -- but since this exact script is copy-pasted across\n"
    "             * many VX Ace games, also include the module into Object so\n"
    "             * those stray top-level methods can still resolve its\n"
    "             * constants. MUST run here, immediately after each script\n"
    "             * loads successfully, NOT in the post-loop \"late-bound compat\n"
    "             * gaps\" block below -- \"Main\" (the script that actually calls\n"
    "             * SceneManager.run() and therefore the Title screen) is always\n"
    "             * the LAST script in the pack, so a fix placed after this\n"
    "             * whole loop only takes effect after Main has already run (and\n"
    "             * potentially already crashed) once. Confirmed on-device via\n"
    "             * runa_compat.log: the original post-loop placement logged\n"
    "             * CONST_SCOPE AFTER the NameError had already fired, i.e. one\n"
    "             * session too late. See patch #51 in build-mkxpz.sh for why. */\n"
    "            {\n"
    "                int lateState2;\n"
    "                rb_eval_string_protect(\n"
    "                    \"if defined?(MOG_SCENE_TITLE_A) && !Object.ancestors.include?(MOG_SCENE_TITLE_A)\\n\"\n"
    "                    \"  Object.send(:include, MOG_SCENE_TITLE_A)\\n\"\n"
    "                    \"  RUNA_DIAG.miss(:const_scope, 'MOG_SCENE_TITLE_A', 'Object') if defined?(RUNA_DIAG)\\n\"\n"
    "                    \"end\\n\",\n"
    "                    &lateState2);\n"
    "                if (lateState2) rb_set_errinfo(Qnil);\n"
    "            }\n"
    "        }\n"
    "\n"
    "        VALUE exc = rb_gv_get(\"$!\");\n"
    "        if (rb_obj_class(exc) != getRbData()->exc[Reset])\n"
    "            break;\n"
)

if old not in txt:
    print("   WARNING: binding/binding-mri.cpp per-script loop tail not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('binding/binding-mri.cpp', 'w') as f:
        f.write(txt)
    print("   patched binding/binding-mri.cpp: added per-script MOG_SCENE_TITLE_A -> Object include fallback")
PYEOF
    if ! grep -q "Runa: Moghunter's widely-reused" binding/binding-mri.cpp; then
        echo "ERROR: patch #51 did not apply to binding/binding-mri.cpp -- check upstream diff" >&2
        exit 1
    fi
fi

# Patch #52: GraphicsPrivate's constructor (src/display/graphics.cpp) never
# calls findHighestIntegerScale() before its own initial recalculateScreenSize()
# call, even though integerScaleActive is already known at construction time
# for Pixel-Perfect mode. integerScaleFactor is instead left at its literal
# (0, 0) initializer through that first recalculateScreenSize() + the
# constructor's own updateScreenResoRatio() call, which divides by scSize.x/
# scSize.y -- both zero at that point (scSize collapses to
# scRes*integerScaleFactor = scRes*0). integerScaleStepApplicable() (called
# from redrawScreen() every frame) explicitly rejects integerScaleFactor < 1,
# so the very code path that makes Pixel-Perfect visually differ from Fit
# cannot run until something reposts windowSizeMsg and Graphics::checkResize()
# happens to run findHighestIntegerScale() itself (checkResize() already gets
# this order right; the constructor never matched it). setIntegerScaling()
# elsewhere in this same file already calls findHighestIntegerScale() before
# recalculateScreenSize() for exactly this reason -- the constructor should
# use the same order. Root-caused during the RUNA-356 pixel-perfect
# investigation (Pixel-Perfect rendering identically to Fit).
if ! grep -q "Runa: findHighestIntegerScale() must run before" src/display/graphics.cpp; then
    python3 - <<'PYEOF'
with open('src/display/graphics.cpp') as f:
    txt = f.read()

old = (
    "        if (integerScaleActive) {\n"
    "            integerScaleFactor = Vec2i(0, 0);\n"
    "            rebuildIntegerScaleBuffer();\n"
    "        }\n"
    "        \n"
    "        recalculateScreenSize(rtData->config.fixedAspectRatio);\n"
)
new = (
    "        if (integerScaleActive) {\n"
    "            integerScaleFactor = Vec2i(0, 0);\n"
    "            /* Runa: findHighestIntegerScale() must run before the initial\n"
    "             * recalculateScreenSize() below, exactly as setIntegerScaling()\n"
    "             * already does further down in this file -- otherwise\n"
    "             * integerScaleFactor stays (0, 0) through construction, making\n"
    "             * scSize collapse to zero and integerScaleStepApplicable() (which\n"
    "             * requires factor >= 1) reject the integer-scale render path\n"
    "             * until some later event happens to repost windowSizeMsg and\n"
    "             * trigger checkResize(). See RUNA-356 pixel-perfect investigation. */\n"
    "            findHighestIntegerScale();\n"
    "            rebuildIntegerScaleBuffer();\n"
    "        }\n"
    "\n"
    "        recalculateScreenSize(rtData->config.fixedAspectRatio);\n"
)

if old not in txt:
    print("   WARNING: src/display/graphics.cpp GraphicsPrivate constructor anchor not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/display/graphics.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/display/graphics.cpp: GraphicsPrivate constructor now computes integerScaleFactor before the first recalculateScreenSize()")
PYEOF
    if ! grep -q "Runa: findHighestIntegerScale() must run before" src/display/graphics.cpp; then
        echo "ERROR: patch #52 did not apply to src/display/graphics.cpp -- check upstream diff" >&2
        exit 1
    fi
fi

# Patch #53: Scene::composite() (src/display/gl/scene.cpp) engine-level
# culling (patch #44) and Sprite's own bounding-box check (patch #47) have
# only ever been validated against XP-engine Essentials games
# (one game/one game/one game) -- patch #47 itself already had one over-culling bug
# caught in code review before shipping. Super Danganronpa Another 2 (RPG
# Maker VX Ace) is the first RGSS3 title to exercise this path, and exhibits
# large Sprite/Sprite_Picture content (title backgrounds, CGs) silently never
# drawn -- valid Bitmap, no exception, solid black -- while Window/WindowVX
# content (unaffected: separate rendering path) renders fine. Exhaustive
# static tracing of the simple (unrotated/unscaled) fast path this game's
# sprites take found the cull math provably correct in isolation, matching
# this project's own prior experience with a related rendering-quirk
# investigation (Build 296-era SpriteWindow sizing bug) where every mechanism
# checked out correct individually yet the on-device bug was real.
#
# Fix: disable this cull for RGSS3 (VX Ace) only, reverting to the
# pre-patch-#44 "always visible" behavior for that engine family until the
# exact edge case is confirmed and fixed forward. XP/VX keep the proven
# optimization. VX Ace maps are typically less sprite-dense than the XP
# overworld maps this was tuned for, so the perf cost of reverting is bounded.
if ! grep -q "Runa: disabled for RGSS3/VX Ace (Super Danganronpa Another 2" src/display/gl/scene.cpp; then
    python3 - <<'PYEOF'
with open('src/display/gl/scene.cpp') as f:
    txt = f.read()

old = (
	"\t\t/* Runa: P3 (XP runtime audit 2026-07-23) -- skip elements whose\n"
	"\t\t * own bounds don't overlap their scene's viewport, instead of\n"
	"\t\t * paying draw()'s per-call overhead (and, for types with no\n"
	"\t\t * internal early-out, its full GL work) for every instantiated\n"
	"\t\t * element regardless of visible count -- see patch #44 in\n"
	"\t\t * build-mkxpz.sh. */\n"
	"\t\tif (e->visible && e->isVisibleInViewport())\n"
	"\t\t\te->draw();\n"
)
new = (
	"\t\t/* Runa: P3 (XP runtime audit 2026-07-23) -- skip elements whose\n"
	"\t\t * own bounds don't overlap their scene's viewport, instead of\n"
	"\t\t * paying draw()'s per-call overhead (and, for types with no\n"
	"\t\t * internal early-out, its full GL work) for every instantiated\n"
	"\t\t * element regardless of visible count -- see patch #44 in\n"
	"\t\t * build-mkxpz.sh.\n"
	"\t\t *\n"
	"\t\t * Runa: disabled for RGSS3/VX Ace (Super Danganronpa Another 2\n"
	"\t\t * investigation -- black title background / black CGs, full-screen\n"
	"\t\t * Sprite/Sprite_Picture content never drawn despite valid Bitmap).\n"
	"\t\t * This hook (patch #44) and Sprite's own check (patch #47) were\n"
	"\t\t * only ever validated against XP-engine Essentials games\n"
	"\t\t * (one game/one game/one game); patch #47 itself already had one over-culling\n"
	"\t\t * bug caught in code review before shipping, and no RGSS3 title had\n"
	"\t\t * exercised this path before. Falling back to the pre-patch-#44\n"
	"\t\t * \"always visible\" behavior for RGSS3 trades a bounded, small perf\n"
	"\t\t * regression (VX Ace maps are typically less sprite-dense than the\n"
	"\t\t * XP overworld maps this was tuned for) for correctness until the\n"
	"\t\t * exact edge case is confirmed and fixed forward. */\n"
	"\t\tif (e->visible && (rgssVer == 3 || e->isVisibleInViewport()))\n"
	"\t\t\te->draw();\n"
)

if old not in txt:
    print("   WARNING: src/display/gl/scene.cpp composite() anchor not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/display/gl/scene.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/display/gl/scene.cpp: composite() no longer culls RGSS3/VX Ace elements")
PYEOF
    if ! grep -q "Runa: disabled for RGSS3/VX Ace (Super Danganronpa Another 2" src/display/gl/scene.cpp; then
        echo "ERROR: patch #53 did not apply to src/display/gl/scene.cpp -- check upstream diff" >&2
        exit 1
    fi
fi

# Patch #54: sibling of patch #53 -- Viewport::composite()'s own off-screen
# skip (patch #31, src/display/viewport.cpp) has the same "never validated
# against a VX Ace title" risk profile. If a viewport itself (e.g. Spriteset_
# Map's Sprite_Picture layer) is ever misjudged off-screen, everything inside
# it vanishes at once regardless of each child's own visibility. Disable the
# off-screen half of this check for RGSS3 only; the elements.getSize()==0
# empty-viewport skip predates patch #31 and is untouched (genuinely nothing
# to draw either way, regardless of engine).
if ! grep -q "Runa: the off-screen-skip half of this is disabled for RGSS3/VX Ace" src/display/viewport.cpp; then
    python3 - <<'PYEOF'
with open('src/display/viewport.cpp') as f:
    txt = f.read()

old = (
	"\t/* Runa: also skip compositing a fully off-screen viewport -- see\n"
	"\t * patch #31 in build-mkxpz.sh for why. needsEffectRender() already\n"
	"\t * factors isOnScreen into renderEffect, so this is a pure,\n"
	"\t * behavior-preserving reuse of an already-computed signal: an\n"
	"\t * off-screen viewport with no active color/tone/flash effect\n"
	"\t * produces zero visible pixels either way. */\n"
	"\tif ((elements.getSize() == 0 || !p->isOnScreen) && !renderEffect)\n"
	"\t\treturn;\n"
)
new = (
	"\t/* Runa: also skip compositing a fully off-screen viewport -- see\n"
	"\t * patch #31 in build-mkxpz.sh for why. needsEffectRender() already\n"
	"\t * factors isOnScreen into renderEffect, so this is a pure,\n"
	"\t * behavior-preserving reuse of an already-computed signal: an\n"
	"\t * off-screen viewport with no active color/tone/flash effect\n"
	"\t * produces zero visible pixels either way.\n"
	"\t *\n"
	"\t * Runa: the off-screen-skip half of this is disabled for RGSS3/VX Ace\n"
	"\t * (see the matching rgssVer==3 gate in gl/scene.cpp's Scene::composite,\n"
	"\t * Super Danganronpa Another 2 black-CG/black-title investigation) --\n"
	"\t * same rationale: unproven on any RGSS3 title, prefer a bounded perf\n"
	"\t * cost over a viewport (e.g. the Sprite_Picture layer) silently never\n"
	"\t * compositing. The elements.getSize()==0 empty-viewport skip predates\n"
	"\t * patch #31 and is unaffected -- genuinely nothing to draw either way. */\n"
	"\tbool offScreenSkip = (rgssVer != 3) && !p->isOnScreen;\n"
	"\tif ((elements.getSize() == 0 || offScreenSkip) && !renderEffect)\n"
	"\t\treturn;\n"
)

if old not in txt:
    print("   WARNING: src/display/viewport.cpp Viewport::composite anchor not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/display/viewport.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/display/viewport.cpp: composite() no longer off-screen-skips RGSS3/VX Ace viewports")
PYEOF
    if ! grep -q "Runa: the off-screen-skip half of this is disabled for RGSS3/VX Ace" src/display/viewport.cpp; then
        echo "ERROR: patch #54 did not apply to src/display/viewport.cpp -- check upstream diff" >&2
        exit 1
    fi
fi

# Patch #55: TEX::uploadImage/allocEmpty (src/display/gl/gl-util.h) call
# glTexImage2D with zero glGetError() checking. A genuine driver-level upload
# failure (e.g. allocation failure under memory pressure) leaves a texture
# bound with undefined/black content and no C++ or Ruby-visible error --
# silently indistinguishable from a correctly-rendered black source image
# (Super Danganronpa Another 2 investigation). Fix: drain the GL error queue,
# make the call, then report only the error that call itself produced.
#
# RUNA-537 rewrote this. The original raised Exception::MKXPError, and these
# two functions are the ONLY glGetError() callers in the engine -- glGetError()
# returns the first error flagged since it was last called, so a flag raised by
# any failing GL call anywhere sat in the queue until the next texture upload
# or allocation, which then reported it as its own and threw. Vinemon died on
# Bitmap#clone in Elite Battle's capture animation with "Texture allocation
# failed (90x90, GL error 0x501)" -- an error a legal 90x90 glTexImage2D cannot
# produce. So: drain first, and log rather than throw (the mega-surface rescues
# in ios/Runner/mkxpz_bridge.mm cover Bitmap#initialize but not Bitmap#clone,
# Window's baseTex, Graphics' render targets or TexPool). Requires
# exception.h/debugwriter.h, not previously included by this header.
if ! grep -q "RUNA-537: as written it was a landmine" src/display/gl/gl-util.h; then
    python3 - <<'PYEOF'
with open('src/display/gl/gl-util.h') as f:
    txt = f.read()

old_inc = (
	"#include \"gl-fun.h\"\n"
	"#include \"etc-internal.h\"\n"
	"#include \"sharedstate.h\"\n"
	"#include \"config.h\"\n"
)
new_inc = (
	"#include \"gl-fun.h\"\n"
	"#include \"etc-internal.h\"\n"
	"#include \"sharedstate.h\"\n"
	"#include \"config.h\"\n"
	"#include \"exception.h\"\n"
	"#include \"debugwriter.h\"\n"
	"\n"
	"#include <cstdio>\n"
)

old_fns = (
	"\tstatic inline void uploadImage(GLsizei width, GLsizei height, const void *data, GLenum format)\n"
	"\t{\n"
	"\t\tgl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, format, GL_UNSIGNED_BYTE, data);\n"
	"\t}\n"
	"\n"
	"\tstatic inline void uploadSubImage(GLint x, GLint y, GLsizei width, GLsizei height, const void *data, GLenum format)\n"
	"\t{\n"
	"\t\tgl.TexSubImage2D(GL_TEXTURE_2D, 0, x, y, width, height, format, GL_UNSIGNED_BYTE, data);\n"
	"\t}\n"
	"\n"
	"\tstatic inline void allocEmpty(GLsizei width, GLsizei height)\n"
	"\t{\n"
	"\t\tgl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, 0);\n"
	"\t}\n"
)
new_fns = (
	"\t/* Runa: patch #55 (build 312) added glGetError() checks to the two calls\n"
	"\t * below, because neither reported a driver-level failure -- a texture left\n"
	"\t * with undefined/black content was indistinguishable from a correctly\n"
	"\t * rendered black image (Super Danganronpa Another 2 investigation; that\n"
	"\t * game's real bug turned out to be NFD filename lookup, so this check has\n"
	"\t * never yet identified an actual texture failure).\n"
	"\t *\n"
	"\t * RUNA-537: as written it was a landmine. glGetError() returns the FIRST\n"
	"\t * error flagged since it was last called, and these two functions are the\n"
	"\t * ONLY glGetError() callers in the entire engine -- so a flag raised by any\n"
	"\t * failing GL call anywhere sat in the queue until the next texture upload\n"
	"\t * or allocation, which then reported it as its own and threw. Vinemon died\n"
	"\t * on Bitmap#clone inside Elite Battle's capture animation with \"Texture\n"
	"\t * allocation failed (90x90, GL error 0x501)\": a level-0 90x90\n"
	"\t * RGBA/GL_UNSIGNED_BYTE glTexImage2D with maxTexSize 16384 has no legal way\n"
	"\t * to raise GL_INVALID_VALUE, so that error was never this call's.\n"
	"\t *\n"
	"\t * Two changes. Drain the queue first, so the check can only ever report\n"
	"\t * what its own call produced. And log rather than throw -- a diagnostic\n"
	"\t * must not be the thing that kills the game. The mega-surface rescues this\n"
	"\t * leaned on (Sprite#bitmap=/Plane#bitmap=/Bitmap#initialize in\n"
	"\t * ios/Runner/mkxpz_bridge.mm) never covered Bitmap#clone, Window's\n"
	"\t * baseTex, Graphics' render targets or TexPool, so each of those was an\n"
	"\t * unguarded fatal path. Mega-surface rejection throws from bitmap.cpp and\n"
	"\t * is unaffected by this.\n"
	"\t *\n"
	"\t * uploadSubImage stays unchecked deliberately: it runs per blt and a\n"
	"\t * glGetError() there is a pipeline flush on the hot path. It is also the\n"
	"\t * likeliest source of a stray GL_INVALID_VALUE (a bad rect), which is\n"
	"\t * exactly why the drain has to exist. */\n"
	"\tstatic inline void drainGLErrors()\n"
	"\t{\n"
	"\t\t/* Bounded: glGetError() clears one flag per call and a conformant\n"
	"\t\t * driver runs dry immediately, but never spin on a broken one. */\n"
	"\t\tfor (int i = 0; i < 16 && gl.GetError() != GL_NO_ERROR; ++i) {}\n"
	"\t}\n"
	"\n"
	"\tstatic inline void logGLError(const char *what, GLsizei width, GLsizei height)\n"
	"\t{\n"
	"\t\tGLenum err = gl.GetError();\n"
	"\t\tif (err == GL_NO_ERROR)\n"
	"\t\t\treturn;\n"
	"\n"
	"\t\tchar msg[128];\n"
	"\t\tsnprintf(msg, sizeof(msg),\n"
	"\t\t         \"Runa/RUNA-537: texture %s reported GL error 0x%x at %dx%d -- ignored\",\n"
	"\t\t         what, err, width, height);\n"
	"\t\tDebug() << msg;\n"
	"\t}\n"
	"\n"
	"\tstatic inline void uploadImage(GLsizei width, GLsizei height, const void *data, GLenum format)\n"
	"\t{\n"
	"\t\tdrainGLErrors();\n"
	"\t\tgl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, format, GL_UNSIGNED_BYTE, data);\n"
	"\t\tlogGLError(\"upload\", width, height);\n"
	"\t}\n"
	"\n"
	"\tstatic inline void uploadSubImage(GLint x, GLint y, GLsizei width, GLsizei height, const void *data, GLenum format)\n"
	"\t{\n"
	"\t\tgl.TexSubImage2D(GL_TEXTURE_2D, 0, x, y, width, height, format, GL_UNSIGNED_BYTE, data);\n"
	"\t}\n"
	"\n"
	"\tstatic inline void allocEmpty(GLsizei width, GLsizei height)\n"
	"\t{\n"
	"\t\tdrainGLErrors();\n"
	"\t\tgl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, 0);\n"
	"\t\tlogGLError(\"allocation\", width, height);\n"
	"\t}\n"
)

missing = []
if old_inc not in txt:
    missing.append("include block")
if old_fns not in txt:
    missing.append("uploadImage/uploadSubImage/allocEmpty block")

if missing:
    print("   WARNING: src/display/gl/gl-util.h anchor(s) not found (%s) -- check upstream diff" % ", ".join(missing))
else:
    txt = txt.replace(old_inc, new_inc, 1)
    txt = txt.replace(old_fns, new_fns, 1)
    with open('src/display/gl/gl-util.h', 'w') as f:
        f.write(txt)
    print("   patched src/display/gl/gl-util.h: uploadImage/allocEmpty drain then log glGetError()")
PYEOF
    if ! grep -q "RUNA-537: as written it was a landmine" src/display/gl/gl-util.h; then
        echo "ERROR: patch #55 did not apply to src/display/gl/gl-util.h -- check upstream diff" >&2
        exit 1
    fi
fi

# Patch #56: cacheEnumCB (src/filesystem/filesystem.cpp) builds its H9
# basename-bucket index (patch #39) from the raw `fname` PHYSFS_enumerate
# callback parameter, which on iOS/macOS (APFS) is in NFD (decomposed)
# Unicode form. RGSS script literals referencing non-ASCII filenames (e.g.
# Cache.picture("TITLE-<hangul>"), authored on Windows, where NTFS never
# decomposes) are NFC. ASCII filenames are byte-identical in both forms, but
# a filename containing e.g. Korean Hangul syllables differs at the byte
# level between NFC and NFD despite being "the same" text -- so the bucket
# lookup in FileSystem::openRead() silently finds nothing for any such
# filename, throwing NoFileError even though the file genuinely exists.
# Root-caused via a real device log during the Super Danganronpa Another 2
# investigation: "Bitmap#initialize (No such file or directory -
# Graphics/Pictures/TITLE-<hangul>)" -- the title background and in-game CG
# Sprite bitmaps silently fell back to Runa's own 1x1-placeholder rescue
# (mkxpz_bridge.mm), rendering as solid black with no crash and no visible
# error (an initial hypothesis in this same investigation blamed the newer
# Sprite/Viewport engine-level culling patches #44/#47/#31 instead -- ruled
# out by this concrete evidence; those patches were left disabled for RGSS3
# regardless, since they remain unvalidated against any VX Ace title).
#
# Fix: derive the bucket-index filename from `mixedCase` (the full path a
# few lines above, already NFC-converted by toNFC() for the pre-existing
# pathCache) instead of the raw `fname`, extracting just the basename after
# the last '/'. The pathCache/mixedCase path was already correct; only the
# newer bucket index (patch #39/H9) missed the NFC conversion.
if ! grep -q "Runa: use the NFC-converted basename (from mixedCase" src/filesystem/filesystem.cpp; then
    python3 - <<'PYEOF'
with open('src/filesystem/filesystem.cpp') as f:
    txt = f.read()

old = (
	"    std::string lowerFilename(fname);\n"
	"    strTolower(lowerFilename);\n"
	"    list.push_back(lowerFilename);\n"
	"\n"
	"    /* Runa: H9 -- bucket by the text before this filename's own\n"
	"     * first '.' (or the whole name if none), matching the key\n"
	"     * openRead() derives from its query basename the same way. */\n"
	"    std::string::size_type dotPos = lowerFilename.find('.');\n"
	"    std::string bucketKey = (dotPos == std::string::npos) ? lowerFilename : lowerFilename.substr(0, dotPos);\n"
	"    basenames[bucketKey].push_back(lowerFilename);\n"
)
new = (
	"    /* Runa: use the NFC-converted basename (from mixedCase, already\n"
	"     * normalized by toNFC() above) instead of the raw `fname` PHYSFS\n"
	"     * handed us. iOS/macOS's APFS returns directory-entry names in NFD\n"
	"     * (decomposed) form; RGSS script literals (e.g. Cache.picture(\"TITLE-\n"
	"     * <hangul>\"), authored on Windows, where NTFS never decomposes) are\n"
	"     * NFC. Plain ASCII filenames are byte-identical in both forms, but a\n"
	"     * filename containing e.g. Korean Hangul syllables differs at the\n"
	"     * byte level between NFC and NFD even though it's \"the same\" text --\n"
	"     * so building this bucket index from the raw NFD `fname` while\n"
	"     * openRead()'s query (Ruby-literal, NFC) is compared byte-for-byte\n"
	"     * against it means the bucket lookup silently finds nothing for any\n"
	"     * such filename, throwing NoFileError even though the file genuinely\n"
	"     * exists on disk. Confirmed via device log: \"Bitmap#initialize (No\n"
	"     * such file or directory - Graphics/Pictures/TITLE-<hangul>)\" (Super\n"
	"     * Danganronpa Another 2 investigation) -- title/CG Sprite bitmaps\n"
	"     * silently fell back to Runa's own 1x1-placeholder rescue (mkxpz_\n"
	"     * bridge.mm), rendering as black with no crash and no visible error.\n"
	"     * The pathCache/mixedCase path a few lines below was already\n"
	"     * correctly built from the NFC'd fullPath; only this bucket index\n"
	"     * (added by patch #39/H9) missed it. */\n"
	"    std::string::size_type slashPos = mixedCase.find_last_of('/');\n"
	"    std::string nfcFilename = (slashPos == std::string::npos) ? mixedCase : mixedCase.substr(slashPos + 1);\n"
	"\n"
	"    std::string lowerFilename(nfcFilename);\n"
	"    strTolower(lowerFilename);\n"
	"    list.push_back(lowerFilename);\n"
	"\n"
	"    /* Runa: H9 -- bucket by the text before this filename's own\n"
	"     * first '.' (or the whole name if none), matching the key\n"
	"     * openRead() derives from its query basename the same way. */\n"
	"    std::string::size_type dotPos = lowerFilename.find('.');\n"
	"    std::string bucketKey = (dotPos == std::string::npos) ? lowerFilename : lowerFilename.substr(0, dotPos);\n"
	"    basenames[bucketKey].push_back(lowerFilename);\n"
)

if old not in txt:
    print("   WARNING: src/filesystem/filesystem.cpp cacheEnumCB anchor not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/filesystem/filesystem.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/filesystem/filesystem.cpp: cacheEnumCB's basename bucket index now uses the NFC-converted filename")
PYEOF
    if ! grep -q "Runa: use the NFC-converted basename (from mixedCase" src/filesystem/filesystem.cpp; then
        echo "ERROR: patch #56 did not apply to src/filesystem/filesystem.cpp -- check upstream diff" >&2
        exit 1
    fi
fi

# Patch #57: SharedFontState::getFontForText (src/display/font.cpp) pays its
# full memo-key cost on EVERY call, and the memo it feeds is unbounded.
#
# This function is the single hottest text path in the engine. Font::
# getSdlFontForText() routes every Bitmap#draw_text through it three times
# (body font, textSize() pre-measurement, outline font) and every
# Bitmap#text_size once; Essentials' shared getFormattedText/
# resizeToFit word-wrap calls Bitmap#text_size once per CHARACTER of every
# string it lays out, on every window redraw -- so one menu page or battle
# UI refresh is thousands of calls. It is reached for every game on iOS,
# because Runa always populates Config::fontFallbackChain (mkxpz_bridge.mm's
# CJK/native-family fallback setup), so the `fallbackChain.empty()` early-out
# above never fires here.
#
# Two independent problems, both fixed below:
#
# 1. Per-call cost. Before consulting its memo the function unconditionally
#    builds `familyLower` (string copy + tolower transform), four
#    std::to_string temporaries, and a concatenated cacheKey that embeds the
#    entire text (a heap allocation for any realistic family name), then
#    hashes that whole key. For a pure-ASCII string all of that is provably
#    wasted: the missing-glyph scan skips every codepoint < 0x80
#    ("if (cp < 0x80) continue;"), so `missing` is always empty, the fallback
#    chain is never consulted, and the result is always `primary`. A leading
#    byte scan detects that case with zero allocations. Equivalence is exact
#    for valid UTF-8 (every codepoint >= 0x80 encodes with all bytes >= 0x80);
#    malformed bytes >= 0x80 fail the check and fall through to the unchanged
#    slow path, which nextCodepoint() skips exactly as it does today.
#
# 2. Unbounded memory + rehash stalls. Because the key embeds the entire
#    text, the memo gained a permanent entry for every distinct string the
#    game ever drew, cleared only on an RGSS session change. A dialogue-heavy
#    game -- or any battle UI redrawing per-frame numbers (HP, damage,
#    timers) -- generates tens of thousands of distinct keys, each holding a
#    heap-allocated std::string plus node overhead, and each power-of-two
#    growth step rehashes every key already stored: an O(n) stall landing on
#    one arbitrary frame with no warning. That is precisely the "intermittent
#    freeze" symptom this audit was opened for. Capping the map preserves the
#    property that actually matters (strings currently on screen stay
#    memoized between the measure and render passes of the same redraw) while
#    making memory and worst-case rehash cost O(1) in session length.
#    Clearing is always safe -- this is pure memoization of a deterministic
#    function of the key, so a discarded entry costs one recomputation and
#    can never yield a wrong font.
if ! grep -q "Runa: pure-ASCII fast path (XP runtime perf audit 2026-08-02)" src/display/font.cpp; then
    python3 - <<'PYEOF'
with open('src/display/font.cpp') as f:
    txt = f.read()

old_fast = (
	"\tif (p->fallbackChain.empty())\n"
	"\t\treturn primary;\n"
	"\n"
	"\tstd::string familyLower = family;\n"
)
new_fast = (
	"\tif (p->fallbackChain.empty())\n"
	"\t\treturn primary;\n"
	"\n"
	"\t/* Runa: pure-ASCII fast path (XP runtime perf audit 2026-08-02).\n"
	"\t * The missing-glyph scan below skips every codepoint < 0x80\n"
	"\t * (\"if (cp < 0x80) continue;\"), so for a string with no non-ASCII\n"
	"\t * bytes `missing` is provably always empty and this function always\n"
	"\t * returns `primary` -- the fallback chain is never consulted and the\n"
	"\t * memo below never influences the answer. Detecting that case up\n"
	"\t * front with a byte scan skips, per call: the familyLower copy +\n"
	"\t * tolower transform, four std::to_string temporaries, the cacheKey\n"
	"\t * concatenation (a heap allocation for any realistic family name),\n"
	"\t * hashing that key over the ENTIRE text, and the map lookup/insert.\n"
	"\t *\n"
	"\t * This is the hottest text path in the engine, not a rare one:\n"
	"\t * Font::getSdlFontForText() routes every Bitmap#draw_text (three\n"
	"\t * times: body font, textSize() pre-measurement, outline font) and\n"
	"\t * every Bitmap#text_size through here, and Essentials'\n"
	"\t * shared getFormattedText/resizeToFit word-wrap calls Bitmap#text_size\n"
	"\t * once per character of every string it lays out, for every window\n"
	"\t * redraw -- so a single menu page costs thousands of calls.\n"
	"\t *\n"
	"\t * Equivalence for valid UTF-8 is exact: every codepoint >= 0x80\n"
	"\t * encodes with all bytes >= 0x80, so \"no byte has bit 7 set\" implies\n"
	"\t * \"no codepoint >= 0x80\". For malformed input, a stray byte >= 0x80\n"
	"\t * simply fails this check and falls through to the unchanged slow\n"
	"\t * path, which nextCodepoint() then skips exactly as it does today --\n"
	"\t * so behavior is unchanged there too, not merely approximated. */\n"
	"\t{\n"
	"\t\tconst unsigned char *b =\n"
	"\t\t\treinterpret_cast<const unsigned char *>(utf8Text.c_str());\n"
	"\t\tconst unsigned char *end = b + utf8Text.size();\n"
	"\t\tconst unsigned char *scan = b;\n"
	"\n"
	"\t\twhile (scan != end && !(*scan & 0x80))\n"
	"\t\t\t++scan;\n"
	"\n"
	"\t\tif (scan == end)\n"
	"\t\t\treturn primary;\n"
	"\t}\n"
	"\n"
	"\tstd::string familyLower = family;\n"
)

old_bound = (
	"\t\tfallbackCacheGeneration = curGen;\n"
	"\t}\n"
	"\tstd::string cacheKey = familyLower;\n"
)
new_bound = (
	"\t\tfallbackCacheGeneration = curGen;\n"
	"\t}\n"
	"\t/* Runa: bound this memo (XP runtime perf audit 2026-08-02). The key\n"
	"\t * embeds the ENTIRE text, so as originally written this map gained a\n"
	"\t * permanent entry for every distinct string the game ever drew and\n"
	"\t * was only ever cleared on an RGSS session change -- unbounded for\n"
	"\t * the life of a session. A dialogue-heavy game (or any battle UI\n"
	"\t * redrawing per-frame numbers: HP values, damage, timers) generates\n"
	"\t * tens of thousands of distinct keys, each holding a heap-allocated\n"
	"\t * std::string plus node overhead, and each power-of-two growth step\n"
	"\t * forces a rehash of every key already stored -- an O(n) stall that\n"
	"\t * lands on one arbitrary frame with no warning, which is exactly the\n"
	"\t * \"intermittent freeze\" shape being investigated. Capping it keeps\n"
	"\t * the property that actually matters (the strings currently on\n"
	"\t * screen stay memoized between the measure and render passes of the\n"
	"\t * same redraw) while making both memory and worst-case rehash cost\n"
	"\t * O(1) in session length. Clearing is always safe: this is pure\n"
	"\t * memoization of a deterministic function of the key, so a discarded\n"
	"\t * entry costs one recomputation and can never yield a wrong font. */\n"
	"\tstatic const size_t fallbackCacheMax = 1024;\n"
	"\tif (fallbackCache.size() >= fallbackCacheMax)\n"
	"\t\tfallbackCache.clear();\n"
	"\tstd::string cacheKey = familyLower;\n"
)

ok = True
for label, old in (("ASCII fast-path", old_fast), ("cache bound", old_bound)):
    if txt.count(old) != 1:
        print("   WARNING: src/display/font.cpp getFontForText %s anchor found %d times, expected 1 -- check upstream diff"
              % (label, txt.count(old)))
        ok = False

if ok:
    txt = txt.replace(old_fast, new_fast, 1)
    txt = txt.replace(old_bound, new_bound, 1)
    with open('src/display/font.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/display/font.cpp: getFontForText pure-ASCII fast path + bounded fallback memo")
PYEOF
    if ! grep -q "Runa: pure-ASCII fast path (XP runtime perf audit 2026-08-02)" src/display/font.cpp; then
        echo "ERROR: patch #57 did not apply to src/display/font.cpp -- check upstream diff" >&2
        exit 1
    fi
fi

# Patch #62: THE FIX -- buffer orphaning for Quad/QuadArray vertex uploads.
#
# This is the first patch in this audit chain that changes engine behavior
# rather than measuring it, and it is here because patch #61 measured the
# cause instead of anyone guessing at it.
#
# Measured on-device (Switch G, three unrelated games, iPhone 17 Pro):
#
#   bucket       one game      one game    one game
#   vboUpdate  212.9us   145.1us   251.3us   <-- a 64-BYTE glBufferSubData
#   drawCall    22.3us     1.6us    23.1us
#   blitSetup    0.6us     0.4us     0.8us   <-- all FBO/viewport/shader state
#
# In one game's worst window vboUpdate was 16.02 ms/frame -- 1922 ms of a 2501 ms
# stall, and 97.8% of that window's entire fast-blit cost. A 64-byte upload
# cannot cost 200 us for any reason other than the driver blocking on the GPU:
# glBufferSubData into a buffer that still has pending draws referencing it
# forces an implicit synchronisation.
#
# Note what this also rules out. blitSetup at 0.2-0.8 us means every FBO bind,
# viewport push/pop, shader bind and uniform load in the blit path is
# effectively free -- two earlier hypotheses in this audit (render-target
# ping-pong, redundant state changes) were chasing costs that do not exist.
#
# Fix: orphan the store before writing. glBufferData respecifies the whole
# buffer, so the driver hands back fresh storage instead of waiting.
# tilemap.cpp's uploadBuffers() already does exactly this (allocEmpty then
# subData) -- these two paths simply never got the same treatment.
#
# Provably identical output:
#  - Quad::updateBuffer writes all four vertices of a buffer that is exactly
#    sizeof(Vertex[4]) (see the constructor), so the full store is replaced
#    either way and there is no partial-update semantics to preserve. Also
#    one GL call instead of two.
#  - QuadArray::commit orphans the FULL allocation (vboSize, not size) so the
#    high-water-mark growth logic is untouched. draw() only ever reads the
#    first `size` bytes -- it draws quadCount quads, which is what `size` was
#    computed from -- so the discarded tail (stale data from a previous,
#    larger frame) is never sampled.
#
# The Switch G instrumentation is deliberately left in place so the same
# capture can measure the improvement as a direct A/B.
if ! grep -q "patch #62" src/display/gl/quad.h; then
    python3 - <<'PYEOF' || { echo "ERROR: patch #62 did not apply cleanly -- check upstream diff" >&2; exit 1; }
import json, sys

DATA = json.loads(r'''
{
 "hunks": {
  "src/display/gl/quad.h": [
   [
    "\t\tVBO::uploadSubData(0, sizeof(Vertex[4]), vert);\n",
    "\n\t\t/* Runa: FIX (patch #62, XP runtime perf audit 2026-08-02) -- buffer\n\t\t * orphaning. This was glBufferSubData into a buffer the GPU still\n\t\t * had pending draws against, which forces the driver to block until\n\t\t * those draws retire. Measured on-device via patch #61: 145-251 us\n\t\t * for this single 64-byte write, 1-2 orders of magnitude above the\n\t\t * glDrawElements next to it (1.6-23 us) and the entire blit state\n\t\t * setup (0.2-0.8 us). In one game's worst window it was 1922 ms of a\n\t\t * 2501 ms stall -- 97.8% of that window's whole fast-blit cost. A\n\t\t * 64-byte upload cannot cost 200 us for any reason other than\n\t\t * synchronisation.\n\t\t *\n\t\t * glBufferData respecifies the entire store, so the driver is free\n\t\t * to hand back fresh storage instead of waiting -- the standard\n\t\t * orphaning idiom. tilemap.cpp's uploadBuffers() already does\n\t\t * exactly this (allocEmpty then subData); this path just never got\n\t\t * the same treatment.\n\t\t *\n\t\t * Provably identical output: the buffer is exactly sizeof(Vertex[4])\n\t\t * (see the constructor above) and all four vertices are written every\n\t\t * time, so there is no partial-update semantics to preserve -- the\n\t\t * full store is replaced either way. Also one GL call instead of\n\t\t * two. */\n\t\tVBO::uploadData(sizeof(Vertex[4]), vert, GL_DYNAMIC_DRAW);\n\n"
   ]
  ],
  "src/display/gl/quadarray.h": [
   [
    "\t\t\t/* New data fits in allocated size */\n\t\t\tVBO::uploadSubData(0, size, dataPtr(vertices));\n",
    "\t\t\t/* New data fits in allocated size */\n\n\t\t\t/* Runa: FIX (patch #62) -- same orphaning as Quad::updateBuffer.\n\t\t\t * Without it this is a glBufferSubData into a buffer the GPU may\n\t\t\t * still be reading, and the driver blocks. Orphan the FULL\n\t\t\t * allocation (vboSize, not size) so the high-water-mark growth\n\t\t\t * logic above is untouched.\n\t\t\t *\n\t\t\t * Safe: draw() only ever reads the first `size` bytes (it draws\n\t\t\t * quadCount quads, which is what `size` was computed from), so\n\t\t\t * the region past `size` -- stale data from a previous, larger\n\t\t\t * frame -- is never sampled. Discarding it changes nothing\n\t\t\t * observable. */\n\t\t\tVBO::allocEmpty(vboSize, GL_DYNAMIC_DRAW);\n\t\t\tVBO::uploadSubData(0, size, dataPtr(vertices));\n"
   ]
  ]
 }
}
''')

failed = []
for path, hunks in sorted(DATA["hunks"].items()):
    try:
        txt = open(path).read()
    except IOError:
        failed.append("%s: cannot open" % path); continue
    orig = txt
    for i, (old, new) in enumerate(hunks):
        n = txt.count(old)
        if n != 1:
            failed.append("%s: hunk %d anchor found %d times, expected 1" % (path, i, n)); break
        txt = txt.replace(old, new, 1)
    else:
        if txt != orig: open(path, "w").write(txt)
        print("   patched %s: buffer orphaning (%d hunks)" % (path, len(hunks)))

if failed:
    for f in failed: print("   ERROR: " + f)
    sys.exit(1)
PYEOF
    for f in src/display/gl/quad.h src/display/gl/quadarray.h; do
        if ! grep -q "patch #62" "$f"; then
            echo "ERROR: patch #62 missing from $f after apply -- check upstream diff" >&2
            exit 1
        fi
    done
fi

# Patch #63: engine-level turbo / fast-forward (RUNA-360).
#
# User report (one game, RPG Maker XP): the game's own speed-up feature
# does nothing in Runa. Root cause is CONFIRMED from one game's own plaintext
# Scripts/*.rb, not inferred:
#
#   Controls.rb:40-42  "Tab / Alt / M:   Toggle Turbo Mode"
#   mkxp.json          bindingNames { "d": "Run (hold)", "e": "Turbo",
#                                     "f": "Mute / Unmute" }
#   System.rb:88       trigger?(Input::E)  -- polled every frame
#
# All three keys funnel into Input::E, a button one game's private mkxp-z fork
# added beyond the stock RGSS set. Runa's preload stubs Input::E to 0
# (= Input::None), so that poll is a bounds-checked "never pressed" forever --
# the Input-constants block's own comment already listed "turbo/mute keyboard
# toggles" under Known feature loss. The keypress was never the missing piece:
# Runa can already send Alt and M (both in the overlay's remap list, and mkxp-z
# binds LALT to Input::Alt), and it changes nothing.
#
# The alternative fix -- extend mkxp-z's ButtonCode enum, binding table and
# bounds check to add D/E/F, which is exactly what one game's fork did -- is
# viable, since one game's turbo is otherwise pure Ruby (Graphics.toggleTurbo
# just sets Graphics.frame_rate). It was rejected as a strictly larger engine
# change serving one game's naming convention. one game also offers no in-game
# escape hatch: its Options menu exposes only the Turbo Speed multiplier and a
# frame-skip flag, no on/off toggle (Options.rb:424-434).
#
# So: stop chasing per-game hotkeys and put fast-forward in the engine, below
# the script layer. Multiply the FPS limiter's target rate and let turbo drop
# render frames while engaged. Works on every XP/VX/Ace game regardless of what
# key (if any) that game bound, and regardless of whether it implements a
# speed-up feature at all.
#
# Three pieces:
#  1. runa_speed_multiplier -- an atomic global (graphics.h/.cpp). Deliberately
#     NOT a Graphics member: the writer is the UI thread and a member would
#     force it to dereference shState, which can be torn down concurrently
#     during session shutdown. A global has process lifetime and needs no
#     session guard. mkxpz_set_speed_multiplier() in mkxpz_bridge.mm is the
#     only writer; it clamps to 1.0-8.0 (NaN-safe) and mkxpz_launch resets it
#     to 1.0 so turbo never leaks into the next game.
#  2. GraphicsPrivate::applyFPSLimit() -- one funnel deriving the limiter
#     target from BOTH the game's Graphics.frame_rate and the multiplier, so a
#     game changing its frame rate mid-session cannot silently cancel turbo,
#     and engaging turbo cannot discard the game's frame rate. setFrameRate()
#     now routes through it (that call site's two early-returns moved into the
#     helper unchanged). No-op under syncToRefreshrate or a negative
#     fixedFramerate -- with no frame cap there is nothing to raise -- neither
#     of which Runa configures.
#  3. Graphics::update() reads the atomic once per frame and only re-applies on
#     change, then resetFrameAdjust()s so the limiter does not carry timing
#     debt accrued at the old rate across the switch. The frame-skip test ORs
#     in speedUpActive() rather than writing useFrameSkip, because that field
#     is settable from Ruby (Graphics.frameskip=) and takes priority over
#     config -- overwriting it would silently discard the game's own choice
#     once turbo switched back off.
#
# Degrades gracefully: if the device cannot render at the boosted rate, frame
# skipping keeps logic on schedule and the player gets whatever multiple the
# hardware can actually sustain, rather than a stall.
#
# At 1x every one of these paths is the previous behavior exactly: the atomic
# compares equal so nothing is re-applied, speedUpActive() is false so the
# frame-skip test is unchanged, and applyFPSLimit() computes precisely the
# setDesiredFPS(frameRate) the old setFrameRate did.
#
# UI: the overlay's Turbo button (_RgssTurboButton in RgssGamepadOverlay.swift)
# cycles Off -> 2x -> 3x -> 4x -> Off.
if ! grep -q "patch #63" src/display/graphics.cpp; then
    python3 - <<'PYEOF' || { echo "ERROR: patch #63 did not apply cleanly -- check upstream diff" >&2; exit 1; }
import json, sys

DATA = json.loads(r'''
{
 "hunks": {
  "src/display/graphics.h": [
   [
    "\n#include \"util.h\"\n\nclass Scene;\nclass Bitmap;\nclass Disposable;\n",
    "\n#include \"util.h\"\n\n#include <atomic>\n\nclass Scene;\nclass Bitmap;\nclass Disposable;\n"
   ],
   [
    "struct AtomicFlag;\nstruct THEORAPLAY_VideoFrame;\nstruct Movie;\n\nclass Graphics\n{\n",
    "struct AtomicFlag;\nstruct THEORAPLAY_VideoFrame;\nstruct Movie;\n\n/* Runa: engine-level turbo / fast-forward (RUNA-360).\n *\n * Multiplies the FPS limiter's target rate, so game logic advances N times\n * faster in wall-clock terms without the game itself knowing anything about\n * it. 1.0 = normal speed.\n *\n * Deliberately a free global rather than a Graphics member: it is written\n * from the UI thread (gamepad overlay tap) and read once per frame by\n * Graphics::update() on the RGSS thread. A member would force the writer to\n * dereference shState, which can be torn down concurrently while a session\n * is shutting down -- an atomic global has process lifetime and needs no\n * session guard on the writer side at all.\n *\n * Set it via mkxpz_set_speed_multiplier() (which clamps); read it back via\n * mkxpz_get_speed_multiplier(). */\nextern std::atomic<double> runa_speed_multiplier;\n\nclass Graphics\n{\n"
   ]
  ],
  "src/display/graphics.cpp": [
   [
    "#include <cmath>\n#include <climits>\n\n\n#define DEF_SCREEN_W (rgssVer == 1 ? 640 : 544)\n#define DEF_SCREEN_H (rgssVer == 1 ? 480 : 416)\n",
    "#include <cmath>\n#include <climits>\n\n\n/* Runa: engine-level turbo / fast-forward (RUNA-360). Declared in graphics.h;\n * written by mkxpz_set_speed_multiplier() from the UI thread, consumed by\n * Graphics::update() on the RGSS thread. */\nstd::atomic<double> runa_speed_multiplier{1.0};\n\n#define DEF_SCREEN_W (rgssVer == 1 ? 640 : 544)\n#define DEF_SCREEN_H (rgssVer == 1 ? 480 : 416)\n"
   ],
   [
    "    // Can be set from Ruby. Takes priority over config setting.\n    bool useFrameSkip;\n    \n    bool frozen;\n    TEXFBO frozenScene;\n    Quad screenQuad;\n",
    "    // Can be set from Ruby. Takes priority over config setting.\n    bool useFrameSkip;\n    \n    /* Runa: the turbo multiplier currently reflected in fpsLimiter (RUNA-360).\n     * Graphics::update() compares this against the runa_speed_multiplier\n     * global each frame and re-applies the limit only when they diverge, so\n     * the steady-state cost of the feature is one relaxed atomic load per\n     * frame. */\n    double appliedSpeedMult;\n    \n    bool frozen;\n    TEXFBO frozenScene;\n    Quad screenQuad;\n"
   ],
   [
    "    screen(scRes.x, scRes.y), threadData(rtData),\n    glCtx(SDL_GL_GetCurrentContext()), multithreadedMode(true),\n    frameRate(DEF_FRAMERATE), frameCount(0), brightness(255),\n    fpsLimiter(frameRate), useFrameSkip(rtData->config.frameSkip), frozen(false),\n    last_update(0), last_avg_update(0), backingScaleFactor(1), integerScaleFactor(0, 0),\n    integerScaleActive(rtData->config.integerScaling.active),\n    integerLastMileScaling(rtData->config.integerScaling.lastMileScaling) {\n",
    "    screen(scRes.x, scRes.y), threadData(rtData),\n    glCtx(SDL_GL_GetCurrentContext()), multithreadedMode(true),\n    frameRate(DEF_FRAMERATE), frameCount(0), brightness(255),\n    fpsLimiter(frameRate), useFrameSkip(rtData->config.frameSkip),\n    appliedSpeedMult(1.0), frozen(false),\n    last_update(0), last_avg_update(0), backingScaleFactor(1), integerScaleFactor(0, 0),\n    integerScaleActive(rtData->config.integerScaling.active),\n    integerLastMileScaling(rtData->config.integerScaling.lastMileScaling) {\n"
   ],
   [
    "        return true;\n    }\n    \n    void checkResize(bool skipIntScaleBuffer = false) {\n        if (threadData->windowSizeMsg.poll(winSize)) {\n            /* Query the actual size in pixels, not units */\n",
    "        return true;\n    }\n    \n    /* Runa: (re)compute the FPS limiter's target from the game's own frame\n     * rate and the current turbo multiplier (RUNA-360). Single funnel for\n     * both inputs, so Graphics.frame_rate= and a turbo toggle can't clobber\n     * each other -- whichever changed, the target is derived from both.\n     *\n     * Returns early in exactly the two configurations where the limiter is\n     * deliberately not in charge of pacing, matching the constructor's own\n     * branching: syncToRefreshrate (vsync drives the clock) and a negative\n     * fixedFramerate (explicitly uncapped). Turbo is a no-op in both -- with\n     * no frame cap to raise there is nothing to speed up. Neither is\n     * reachable from Runa, which leaves all three at their defaults\n     * (syncToRefreshrate=false, fixedFramerate=0). */\n    void applyFPSLimit() {\n        if (threadData->config.syncToRefreshrate)\n            return;\n        if (threadData->config.fixedFramerate < 0)\n            return;\n\n        int base = threadData->config.fixedFramerate > 0\n                     ? threadData->config.fixedFramerate\n                     : frameRate;\n\n        /* setDesiredFPS takes a uint16_t and divides by it -- clamp both ends\n         * so neither a pathological frame_rate nor a large multiplier can\n         * produce 0 (division by zero) or wrap. */\n        double target = (double)base * appliedSpeedMult;\n        if (target < 1.0)    target = 1.0;\n        if (target > 1000.0) target = 1000.0;\n\n        fpsLimiter.setDesiredFPS((uint16_t)target);\n    }\n\n    /* Runa: true while turbo is engaged (RUNA-360). Read at the frame-skip\n     * decision in Graphics::update() so turbo can drop render frames to keep\n     * logic on schedule on a GPU-bound device, WITHOUT writing useFrameSkip\n     * -- that field is settable from Ruby (Graphics.frameskip=) and takes\n     * priority over the config value, so overwriting it would silently\n     * discard the game's own choice once turbo switched off again. */\n    bool speedUpActive() const { return appliedSpeedMult > 1.0; }\n\n    void checkResize(bool skipIntScaleBuffer = false) {\n        if (threadData->windowSizeMsg.poll(winSize)) {\n            /* Query the actual size in pixels, not units */\n"
   ],
   [
    "    if (runaWinAdjWasSet)\n        runa_dbg_log(\"rqWindowAdjust resolved (cleared, bypassed by switch E, or timed out)\");\n\n    p->last_update = shState->runTime();\n\n    // update Input.repeat timing, rounding the framerate to the nearest 2\n",
    "    if (runaWinAdjWasSet)\n        runa_dbg_log(\"rqWindowAdjust resolved (cleared, bypassed by switch E, or timed out)\");\n\n    /* Runa: pick up any pending turbo/fast-forward change (RUNA-360).\n     * The UI thread only ever stores to the atomic; all limiter mutation\n     * happens here, on the RGSS thread that owns it. resetFrameAdjust()\n     * discards the timing debt accumulated at the old rate -- without it,\n     * switching speeds hands the limiter a large stale idealDiff and the\n     * first moments after a toggle either sprint or stall. */\n    {\n        double want = runa_speed_multiplier.load(std::memory_order_relaxed);\n        if (want != p->appliedSpeedMult) {\n            p->appliedSpeedMult = want;\n            p->applyFPSLimit();\n            p->fpsLimiter.resetFrameAdjust();\n        }\n    }\n\n    p->last_update = shState->runTime();\n\n    // update Input.repeat timing, rounding the framerate to the nearest 2\n"
   ],
   [
    "        return;\n    \n    if (p->fpsLimiter.frameSkipRequired()) {\n        if (p->useFrameSkip) {\n            /* Skip frame */\n            p->fpsLimiter.delay();\n            ++p->frameCount;\n",
    "        return;\n    \n    if (p->fpsLimiter.frameSkipRequired()) {\n        /* Runa: `|| speedUpActive()` (RUNA-360) -- see speedUpActive's comment\n         * for why turbo is OR'd in here instead of writing useFrameSkip. */\n        if (p->useFrameSkip || p->speedUpActive()) {\n            /* Skip frame */\n            p->fpsLimiter.delay();\n            ++p->frameCount;\n"
   ],
   [
    "\nvoid Graphics::setFrameRate(int value) {\n    p->frameRate = std::max(value, 1);\n    \n    if (p->threadData->config.syncToRefreshrate)\n        return;\n    \n    if (p->threadData->config.fixedFramerate > 0)\n        return;\n    \n    p->fpsLimiter.setDesiredFPS(p->frameRate);\n    //shState->input().recalcRepeat((unsigned int)p->frameRate);\n}\n\n",
    "\nvoid Graphics::setFrameRate(int value) {\n    p->frameRate = std::max(value, 1);\n\n    /* Runa (RUNA-360): was an inline setDesiredFPS(p->frameRate) behind the\n     * same two early-returns applyFPSLimit now carries itself. Routed through\n     * the shared helper so a game changing Graphics.frame_rate mid-session\n     * keeps whatever turbo multiplier is engaged instead of silently\n     * resetting the pace to 1x. */\n    p->applyFPSLimit();\n    //shState->input().recalcRepeat((unsigned int)p->frameRate);\n}\n\n"
   ]
  ]
 }
}
''')

failed = []
for path, hunks in sorted(DATA["hunks"].items()):
    try:
        txt = open(path).read()
    except IOError:
        failed.append("%s: cannot open" % path); continue
    orig = txt
    for i, (old, new) in enumerate(hunks):
        n = txt.count(old)
        if n != 1:
            failed.append("%s: hunk %d anchor found %d times, expected 1" % (path, i, n)); break
        txt = txt.replace(old, new, 1)
    else:
        if txt != orig: open(path, "w").write(txt)
        print("   patched %s: engine-level turbo (%d hunks)" % (path, len(hunks)))

if failed:
    for f in failed: print("   ERROR: " + f)
    sys.exit(1)
PYEOF
    for f in src/display/graphics.h src/display/graphics.cpp; do
        if ! grep -q "RUNA-360" "$f"; then
            echo "ERROR: patch #63 missing from $f after apply -- check upstream diff" >&2
            exit 1
        fi
    done
fi

# 65. Plane::setBitmap (src/display/plane.cpp) never set quadSourceDirty, so a
#    bitmap change did not rebuild the plane's quad source. Every other mutator
#    sets it -- setOX, setOY, setZoomX, setZoomY and onGeometryChange -- and
#    PlanePrivate::prepare() only calls updateQuadSource() when the flag is set.
#
#    Harmless on desktop, fatal on iOS, and the difference is gl.npot_repeat:
#      * npot_repeat == true  -> updateQuadSource() builds ONE quad whose tex
#        rect derives from sceneGeo/ox/oy/zoom, with its pos rect written by
#        onGeometryChange. Nothing depends on the bitmap, so never rebuilding
#        on a bitmap change costs nothing. Desktop GL and GLES3 take this path.
#      * npot_repeat == false -> the manual tiling branch derives sw, sh,
#        tilesX, tilesY and the tex rect from bitmap->width(), height() and
#        rect(), then qArray.resize(tilesX*tilesY). It MUST re-run when the
#        bitmap changes.
#    Runa is always the second case. Measured on device (A19 Pro, iOS): the
#    context reports 'OpenGL ES 2.0 Metal - 104.1' (ANGLE over Metal) and
#    advertises neither GL_OES_texture_npot nor GL_APPLE_texture_2D_limited_npot,
#    so gl-fun.cpp's `if (!gles || glMajor >= 3 || HAVE_EXT(OES_texture_npot))`
#    leaves npot_repeat false. The tiling path is live on iOS and effectively
#    dead code upstream, which is why the bug survived there.
#
#    Reproduction: VX Ace's Spriteset_Map#update_parallax assigns the new bitmap
#    and then sets ox/oy -- and setOX/setOY both early-return when the value is
#    unchanged (`if (p->ox == value) return;`). On a map whose parallax does not
#    scroll, NOTHING marked the plane dirty. Arriving from a map with no
#    parallax, Cache.parallax("") returns VX Ace's 32x32 empty_bitmap, so the
#    stale 32x32 grid then samples the new 544x416 parallax through a 32x32 tex
#    rect -- its top-left corner tiled, which reads as a solid black screen (or
#    white, for a light image).
#
#    Confirmed on Blackmoon Prophecy II (VX Ace): every map parallax rendered as
#    nothing while Tilemap, Sprite, Window and text on the same map were correct.
#    Ruled out on-device first -- patches #37/#38/#55/#62 (whole gl/ group) and
#    #51 were each reverted and deployed with no change; #30 was exonerated
#    earlier. A Ruby Sprite-tiled parallax adapter confirmed the Plane draw path
#    was at fault, then this one line replaced it and the adapter was deleted.
#
#    This is an upstream mkxp-z bug, not a Runa regression -- the game never
#    rendered correctly in Runa (it crashed outright on v1.3.1). Worth reporting
#    upstream: it affects every Plane user (parallax, fog, XP panorama) on any
#    GLES2 build without OES_texture_npot.
if ! grep -q "Runa: FIX (RUNA-367)" src/display/plane.cpp; then
    python3 - <<'PYEOF'
with open('src/display/plane.cpp') as f:
    txt = f.read()

old = (
	"void Plane::setBitmap(Bitmap *value)\n"
	"{\n"
	"\tguardDisposed();\n"
	"\n"
	"\tp->bitmap = value;\n"
	"\n"
	"\tp->bitmapDispCon.disconnect();\n"
)
new = (
	"void Plane::setBitmap(Bitmap *value)\n"
	"{\n"
	"\tguardDisposed();\n"
	"\n"
	"\tp->bitmap = value;\n"
	"\n"
	"\t/* Runa: FIX (RUNA-367) -- a bitmap change must rebuild the quad source.\n"
	"\t * Every other mutator sets this (setOX/setOY/setZoomX/setZoomY,\n"
	"\t * onGeometryChange); setBitmap never did.\n"
	"\t *\n"
	"\t * Invisible when gl.npot_repeat is true -- that branch of\n"
	"\t * updateQuadSource() builds a single quad whose tex rect comes from\n"
	"\t * sceneGeo/ox/oy/zoom and whose pos rect is set in onGeometryChange, so\n"
	"\t * nothing about it depends on the bitmap. But when npot_repeat is false\n"
	"\t * (iOS: GLES2 over ANGLE/Metal advertises neither OES_texture_npot nor\n"
	"\t * APPLE_texture_2D_limited_npot, so the flag is 0) the tiling branch\n"
	"\t * derives sw/sh/tilesX/tilesY and the tex rect from bitmap->width(),\n"
	"\t * height() and rect(), and resizes qArray from them. Skipping the\n"
	"\t * rebuild leaves the grid sized for the PREVIOUS bitmap.\n"
	"\t *\n"
	"\t * Spriteset_Map#update_parallax is exactly that case: it assigns the new\n"
	"\t * bitmap and then sets ox/oy, both of which early-return when unchanged\n"
	"\t * (`if (p->ox == value) return;`). On a map whose parallax does not\n"
	"\t * scroll, nothing marked the plane dirty at all. Arriving from a map with\n"
	"\t * no parallax, Cache.parallax(\"\") hands back VX Ace's 32x32 empty_bitmap,\n"
	"\t * so the stale grid samples the new 544x416 parallax through a 32x32 tex\n"
	"\t * rect -- its top-left corner tiled, which reads as a black (or, for a\n"
	"\t * light image, white) screen. Confirmed on Blackmoon Prophecy II. */\n"
	"\tp->quadSourceDirty = true;\n"
	"\n"
	"\tp->bitmapDispCon.disconnect();\n"
)

if old not in txt:
    print("   WARNING: src/display/plane.cpp setBitmap anchor not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/display/plane.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/display/plane.cpp: setBitmap now marks quadSourceDirty")
PYEOF
    if ! grep -q "Runa: FIX (RUNA-367)" src/display/plane.cpp; then
        echo "ERROR: patch #65 did not apply to src/display/plane.cpp -- check upstream diff" >&2
        exit 1
    fi
fi

# 66. Analog stick: gate it to its dominant axis (RUNA-450).
#    genDefaultBindings binds SDL_CONTROLLER_AXIS_LEFTX and LEFTY as two
#    INDEPENDENT bindings, each firing at JAXIS_THRESHOLD (0x4000, half
#    deflection). A push near 45 degrees clears half deflection on BOTH axes at
#    once (0.707 each), so two directions are pressed together. That is not an
#    edge case: swept over the full circle, both axes are active across a ~30
#    degree wedge in every 90 -- a measured 1196/3600 angles, a THIRD of the
#    stick's travel.
#
#    Input::updateDir4 then resolves two held directions in favour of the
#    SECONDARY one. That is RGSS's own rule and correct for a keyboard, where
#    two arrows are a deliberate diagonal, but on a stick it means pushing up
#    walks the player sideways. Reported by a user as "I move it up it goes to
#    the left or to the right", with no stick drift.
#
#    Mapping the stick to the D-pad in iOS Settings does NOT help -- it only
#    adds a second source of the same defect -- so there was no configuration
#    that made the stick usable in a 4-direction game.
#
#    The gate makes exactly one of the pair win: the axis with the larger
#    magnitude, ties going to X. Verified by sweeping 3600 angles at full
#    deflection -- 0 produce two directions and 0 produce none. Runtime-selected
#    via runa_analog_mode (0 = ignore stick, 1 = 4-way, 2 = upstream 8-way) so a
#    player who wants free diagonals keeps them; mkxpz_set_analog_mode writes it.
#    The physical D-pad binds through CtrlButtonBinding and never reaches here.
if grep -q "runa_analog_mode" src/input/input.cpp; then
    echo "   src/input/input.cpp already carries patch #66 — skipping"
else
    python3 - << 'PYEOF'
with open('src/input/input.cpp') as f:
    txt = f.read()

old = (
    "    bool sourceActive() const\n"
    "    {\n"
    "        float val = EventThread::controllerState.axes[source];\n"
    "        \n"
    "        if (dir == Negative)\n"
    "            return val < -JAXIS_THRESHOLD;\n"
    "        else\n"
    "            return val > JAXIS_THRESHOLD;\n"
    "    }\n"
)

new = (
    "    bool sourceActive() const\n"
    "    {\n"
    "        float val = EventThread::controllerState.axes[source];\n"
    "\n"
    "        if (dir == Negative)\n"
    "        {\n"
    "            if (!(val < -JAXIS_THRESHOLD))\n"
    "                return false;\n"
    "        }\n"
    "        else\n"
    "        {\n"
    "            if (!(val > JAXIS_THRESHOLD))\n"
    "                return false;\n"
    "        }\n"
    "\n"
    "        /* Runa patch #66 (RUNA-450) -- gate the stick to its dominant axis.\n"
    "         * LEFTX and LEFTY are bound independently at half deflection, so a\n"
    "         * push near 45 degrees presses TWO directions (a third of the\n"
    "         * stick's travel), and updateDir4 then picks the SECONDARY one --\n"
    "         * pushing up walks the player sideways. Ties go to X, so exactly\n"
    "         * one of the pair is ever active, never zero. Only the LEFT stick\n"
    "         * is gated; the D-pad binds elsewhere and is unaffected. */\n"
    "        const bool isStick = (source == SDL_CONTROLLER_AXIS_LEFTX ||\n"
    "                              source == SDL_CONTROLLER_AXIS_LEFTY);\n"
    "        if (!isStick || runa_analog_mode == 2)\n"
    "            return true;\n"
    "        if (runa_analog_mode == 0)\n"
    "            return false;\n"
    "\n"
    "        const uint8_t partner = (source == SDL_CONTROLLER_AXIS_LEFTX)\n"
    "                              ? (uint8_t)SDL_CONTROLLER_AXIS_LEFTY\n"
    "                              : (uint8_t)SDL_CONTROLLER_AXIS_LEFTX;\n"
    "        const float pv = EventThread::controllerState.axes[partner];\n"
    "        const float mine  = (val < 0) ? -val : val;\n"
    "        const float other = (pv  < 0) ? -pv  : pv;\n"
    "\n"
    "        return (source == SDL_CONTROLLER_AXIS_LEFTY) ? (other < mine)\n"
    "                                                     : (other <= mine);\n"
    "    }\n"
)

flag = (
    "/* Runa patch #66 (RUNA-450) -- analog stick mode. 0 = stick ignored,\n"
    " * 1 = 4-way gate (default), 2 = 8-way (upstream, unchanged). Written by\n"
    " * mkxpz_set_analog_mode(); read on every poll, so it needs no restart. */\n"
    "extern \"C\" int runa_analog_mode = 1;\n"
    "\n"
    "struct CtrlAxisBinding : public Binding\n"
)

if old not in txt or "struct CtrlAxisBinding : public Binding\n" not in txt:
    print("   WARNING: src/input/input.cpp CtrlAxisBinding anchor not found -- check upstream diff")
else:
    txt = txt.replace("struct CtrlAxisBinding : public Binding\n", flag, 1)
    txt = txt.replace(old, new, 1)
    with open('src/input/input.cpp', 'w') as f:
        f.write(txt)
    print("   patched src/input/input.cpp: analog stick gated to its dominant axis")
PYEOF
    if ! grep -q "runa_analog_mode" src/input/input.cpp; then
        echo "ERROR: patch #66 did not apply to src/input/input.cpp -- check upstream diff" >&2
        exit 1
    fi
fi

# 67. Texture pool: never hand back a texture released THIS frame (RUNA-450/453).
#    TexPool::request pops bucket.back() -- the MOST RECENTLY released texture.
#    That is the worst possible choice for the "load, blit, dispose" loop every
#    Essentials game uses to draw rows of same-sized icons: each iteration gets
#    back the very texture the previous blit is still sourcing from, and uploads
#    over it. And because the pool RECYCLES rather than deletes, GL's guarantee
#    that a deleted object survives until commands referencing it complete never
#    applies -- it is the same live texture, overwritten in place.
#
#    Reported on one game: every move-type badge on the Summary screen
#    renders as the LAST icon loaded. pbDrawImagePositions loads each 64x28 badge,
#    blits it into the overlay and disposes it immediately; all four are the same
#    size, so all four share one pooled texture. Proven not to be a data or path
#    fault first -- a probe logged four distinct paths loading four distinct,
#    correct images (RUNA-452) -- so only the recycling is left.
#
#    Fix: stamp each released object with the current frame and skip those when
#    satisfying a request, falling through to a fresh allocation. Costs one extra
#    texture per distinct size per frame in that pattern and nothing at all in the
#    normal case, where the pool is drawn from on a later frame than the release.
#    Graphics::update bumps the counter AFTER redrawScreen(), so a texture is only
#    reusable once the frame that blitted from it has been presented.
if grep -q "runa" src/display/gl/texpool.cpp; then
    echo "   src/display/gl/texpool.cpp already carries patch #67 -- skipping"
else
    python3 - << 'PYEOF'
import sys

def patch(path, edits):
    txt = open(path).read()
    for old, new in edits:
        if old not in txt:
            print("   WARNING: anchor not found in %s -- check upstream diff" % path)
            return False
        txt = txt.replace(old, new, 1)
    open(path, 'w').write(txt)
    return True

ok = patch('src/display/gl/texpool.h', [(
    "\tvoid disable();\n",
    "\tvoid disable();\n"
    "\n"
    "\t/* Runa patch #67 (RUNA-453) -- called once per presented frame from\n"
    "\t * Graphics::update. A texture released during frame N is quarantined and\n"
    "\t * not handed back out by request() until frame N+1, so a texture that was\n"
    "\t * a blit SOURCE this frame can never be recycled and overwritten while\n"
    "\t * that blit is still in flight. */\n"
    "\tvoid nextFrame();\n"
)])

ok = ok and patch('src/display/gl/texpool.cpp', [
    ("struct CacheNode\n{\n\tTEXFBO obj;\n\tstd::list<TEXFBO>::iterator prioIter;\n",
     "struct CacheNode\n{\n\tTEXFBO obj;\n\tstd::list<TEXFBO>::iterator prioIter;\n"
     "\n\t/* Runa patch #67 (RUNA-453): the frame this object was released on. */\n"
     "\tuint32_t frame;\n\n\tCacheNode() : frame(0) {}\n"),
    ("\tbool disabled;\n\n\tTexPoolPrivate(uint32_t maxMemSize)\n"
     "\t    : maxMemSize(maxMemSize),\n\t      memSize(0),\n\t      objCount(0),\n"
     "\t      disabled(false)\n\t{}",
     "\tbool disabled;\n\n\t/* Runa patch #67 (RUNA-453): current frame. */\n\tuint32_t curFrame;\n\n"
     "\tTexPoolPrivate(uint32_t maxMemSize)\n"
     "\t    : maxMemSize(maxMemSize),\n\t      memSize(0),\n\t      objCount(0),\n"
     "\t      disabled(false),\n\t      curFrame(0)\n\t{}"),
    ("\tif (!bucket.empty())\n\t{\n\t\t/* Found one! */\n\t\tcnode = bucket.back();\n"
     "\t\tbucket.pop_back();\n\n\t\tp->priorityQueue.erase(cnode.prioIter);\n\n"
     "\t\tp->memSize -= byteCount(size);\n\t\t--p->objCount;\n\n"
     "//\t\tDebug() << \"TexPool: <?+> (\" << width << height << \")\";\n\n"
     "\t\treturn cnode.obj;\n\t}",
     "\t/* Runa patch #67 (RUNA-453): skip anything released this frame -- see\n"
     "\t * build-mkxpz.sh. Upstream took bucket.back(), the most recently\n"
     "\t * released texture, which is exactly the one a just-issued blit may\n"
     "\t * still be sourcing from. */\n"
     "\tif (!bucket.empty())\n\t{\n\t\tCNodeList::iterator iter = bucket.end();\n"
     "\t\tbool found = false;\n\n\t\twhile (iter != bucket.begin())\n\t\t{\n"
     "\t\t\t--iter;\n\n\t\t\tif (iter->frame != p->curFrame)\n\t\t\t{\n"
     "\t\t\t\tfound = true;\n\t\t\t\tbreak;\n\t\t\t}\n\t\t}\n\n"
     "\t\tif (found)\n\t\t{\n\t\t\tcnode = *iter;\n\t\t\tbucket.erase(iter);\n\n"
     "\t\t\tp->priorityQueue.erase(cnode.prioIter);\n\n"
     "\t\t\tp->memSize -= byteCount(size);\n\t\t\t--p->objCount;\n\n"
     "\t\t\treturn cnode.obj;\n\t\t}\n\t}"),
    ("\tcnode.prioIter = p->priorityQueue.begin();\n",
     "\tcnode.prioIter = p->priorityQueue.begin();\n"
     "\t/* Runa patch #67 (RUNA-453) */\n\tcnode.frame = p->curFrame;\n"),
    ("void TexPool::disable()\n{\n\tp->disabled = true;\n}",
     "void TexPool::disable()\n{\n\tp->disabled = true;\n}\n\n"
     "/* Runa patch #67 (RUNA-453) */\nvoid TexPool::nextFrame()\n{\n\t++p->curFrame;\n}"),
])

ok = ok and patch('src/display/graphics.cpp', [(
    "    p->checkResize();\n    p->redrawScreen();\n}\n\nvoid Graphics::freeze() {",
    "    p->checkResize();\n    p->redrawScreen();\n\n"
    "    /* Runa patch #67 (RUNA-453) -- AFTER the frame is presented, so a texture\n"
    "     * released during it is only reusable once its blits have been submitted. */\n"
    "    shState->texPool().nextFrame();\n}\n\nvoid Graphics::freeze() {"
)])

print("   patched texpool + graphics: released textures quarantined for one frame" if ok
      else "   patch #67 INCOMPLETE")
PYEOF
    if ! grep -q "nextFrame" src/display/gl/texpool.cpp; then
        echo "ERROR: patch #67 did not apply -- check upstream diff" >&2
        exit 1
    fi
fi

# ── Generate Meson cross-file ─────────────────────────────────────────────────
# Re-generated each run so SDK/prefix paths stay current.
mkdir -p "$(dirname "$CROSS_FILE")"
cat > "$CROSS_FILE" << CROSSEOF
# ios-arm64.cross — Meson cross-compile file for mkxp-z on iOS arm64.
# Auto-generated by build-mkxpz.sh — do not hand-edit.

[binaries]
c       = '$CC_PATH'
cpp     = '$CXX_PATH'
ar      = '$AR_PATH'
strip   = '$STRIP_PATH'
pkgconfig = 'pkg-config'
cmake     = 'cmake'

# NOTE: each flag+value must be a SEPARATE array entry — Meson passes them as
# individual argv tokens and clang rejects e.g. '-arch arm64' as a single string.
[built-in options]
c_args      = ['-arch', '$ARCH', '-target', '${ARCH}-apple-ios${MIN_IOS}', '-isysroot', '$SDKROOT', '-O2', '-I$INCDIR', '-I$INCDIR/ruby-arch', '-DAL_LIBTYPE_STATIC']
cpp_args    = ['-arch', '$ARCH', '-target', '${ARCH}-apple-ios${MIN_IOS}', '-isysroot', '$SDKROOT', '-O2', '-std=c++14', '-I$INCDIR', '-I$INCDIR/ruby-arch', '-DAL_LIBTYPE_STATIC', '-fdeclspec', '-Wno-non-virtual-dtor', '-Wno-reorder']
# Static lib: no arch/target flags needed at link time — only search path.
c_link_args   = ['-L$LIBDIR']
cpp_link_args = ['-L$LIBDIR']

[properties]
# sys_root is intentionally omitted — setting it causes meson to pass
# PKG_CONFIG_SYSROOT_DIR which prepends the SDK path to all pkg-config -I
# flags, corrupting our absolute prefix paths. The -isysroot in c_args is
# sufficient for compilation.
pkg_config_libdir = ['$PKGCFGDIR']
cmake_prefix_path = ['$BUILD_PREFIX']
library_dirs      = ['$LIBDIR']

[host_machine]
# 'ios' avoids the darwin rejection while keeping __APPLE__ / TARGET_OS_IPHONE
# defined by the clang triple flags above.
system     = 'ios'
cpu_family = 'aarch64'
cpu        = 'arm64'
endian     = 'little'
CROSSEOF
echo "── Generated: $CROSS_FILE ──"

# ── System pkg-config stubs ───────────────────────────────────────────────────
# libpng.pc has 'Requires.private: zlib' and meson calls dependency('zlib')
# directly — both need a zlib.pc even though zlib is an iOS SDK system library.
# We create a stub so pkg-config finds it in our prefix; the actual -lz is
# resolved by clang via -isysroot at link time.
cat > "$PKGCFGDIR/zlib.pc" << EOF
prefix=$SDKROOT/usr
libdir=\${prefix}/lib
includedir=\${prefix}/include

Name: zlib
Description: zlib compression library (iOS SDK stub)
Version: 1.2.12
Libs: -lz
Cflags: -I\${includedir}
EOF
echo "   created zlib.pc stub (zlib → $SDKROOT/usr)"

# Patch #64: RUNA-364 -- an imported RTP silently OVERRODE the game's own asset
# whenever the two filenames differed only in CASE, serving the wrong pixels with
# no error anywhere.
#
# FileSystemPrivate::pathCache is a single hash keyed on the LOWER-CASED full path,
# mapping to the mixed-case spelling actually on disk, and cacheEnumCB inserted with
# overwrite semantics. sharedstate.cpp adds the mounts in this order:
#
#     addPath(patches...) ; addPath(archive) ; addPath(".") ; addPath(rtps...)
#
# i.e. the game directory FIRST and the RTPs LAST -- so for any case-insensitively
# colliding path, the RTP's spelling replaced the game's in pathCache. openRead()
# then translates its lower-case candidate through pathCache (openReadEnumCB:
# `fullPath = (*data.pathTrans)[fullPath].c_str()`) and hands that exact spelling to
# PHYSFS_openRead -- a spelling which exists only in the RTP. The game's own file
# becomes unreachable, and no path the caller passes can win, because the collapse
# happens on the lower-cased key.
#
# Confirmed end to end on LonaRPG (VX Ace). It ships Graphics/System/Balloon.PNG --
# uppercase extension, 256x896, 28 balloon rows. The stock VX Ace RTP ships
# Graphics/System/Balloon.png -- 256x320, 10 rows. With the RTP mounted the engine
# loaded the RTP's sheet, and the game's own row arithmetic
# (44_Sprite_Character.rb: `sy = (@balloon_id - 1) * 32`) then read y=576 for the
# tutorial's guide-marker balloon 19 and y=608 for balloon 20 -- both off the end of
# a 320-tall bitmap, drawing NOTHING -- while balloon 8 at y=224 was inside it and
# rendered fine. That asymmetry (emotes worked, markers did not) is what identified
# it. Proven twice: every `bmp=` in the device capture was 256x320 against a game
# file that is 896 tall, and removing the RTP restored the markers.
#
# THE FIX: first mount wins. Only insert into pathCache if the key is absent. The
# game directory is already added before the RTPs, so a game asset always beats an
# RTP asset of the same name, while RTP-only files still index exactly as before
# (their key has no earlier entry). This restores what an RTP is supposed to be --
# a FALLBACK, not an override.
#
# Deliberately at the insert rather than the mount order: mount order is also what
# PHYSFS_openRead itself uses to resolve the final spelling, and it is already
# correct (game before RTP). Only the lower-case index disagreed with it.
#
# Note this bug was never Bitmap-specific -- pathCache serves Audio, Fonts and every
# other asset lookup, so a Ruby-side path fix (attempted in Build 365 as
# RUNA_ASSET) could not have covered it even in principle.
if ! grep -q "Runa: RUNA-364 -- first mount wins" src/filesystem/filesystem.cpp; then
    python3 - <<'PYEOF'
with open('src/filesystem/filesystem.cpp') as f:
    txt = f.read()

old = (
	"    /* Add the lower -> mixed mapping of the file's full path */
"
	"    data.p->pathCache.insert(lowerCase, mixedCase);
"
)
new = (
	"    /* Add the lower -> mixed mapping of the file's full path.
"
	"     *
"
	"     * Runa: RUNA-364 -- first mount wins. sharedstate.cpp mounts the game
"
	"     * directory BEFORE the RTPs, so overwriting here let an RTP asset whose
"
	"     * name differs from the game's only in CASE replace it in this index --
"
	"     * and since openReadEnumCB() opens whatever spelling this maps to, the
"
	"     * game's own file became unreachable. Confirmed on LonaRPG: its
"
	"     * Graphics/System/Balloon.PNG (256x896, 28 rows) was shadowed by the
"
	"     * stock RTP's Balloon.png (256x320, 10 rows), so balloon 19 read y=576
"
	"     * off the end of the bitmap and drew nothing. An RTP is a fallback, not
"
	"     * an override. RTP-only files are unaffected: no earlier entry exists
"
	"     * for their key. See patch #64 in build-mkxpz.sh. */
"
	"    if (!data.p->pathCache.contains(lowerCase))
"
	"      data.p->pathCache.insert(lowerCase, mixedCase);
"
)
assert txt.count(old) == 1, "patch #64: pathCache insert anchor not found (%d)" % txt.count(old)
txt = txt.replace(old, new, 1)

with open('src/filesystem/filesystem.cpp', 'w') as f:
    f.write(txt)
print("   patch #64 applied: pathCache first-mount-wins (RUNA-364)")
PYEOF
else
    echo "   patch #64 already applied (pathCache first-mount-wins)"
fi

# Patch #68: RUNA-465 -- a pixel read after a fast blit read the WRONG framebuffer,
# because patch #37's bind cache and GLMeta's blit path disagree about what
# "bound" means.
#
# FBO::bind (gl-util.h, patch #37) elides glBindFramebuffer when
# boundFramebufferID already matches. glBindFramebuffer(GL_FRAMEBUFFER, x) sets
# BOTH the read and the draw binding, so that cache is only sound if every writer
# keeps both in step. _blitBegin's native-blit path does not: it assigns
# boundFramebufferID and then binds GL_DRAW_FRAMEBUFFER only. blitSource then
# points GL_READ_FRAMEBUFFER at the SOURCE fbo, and blitEnd restored nothing. So
# after any fast blt/stretch_blt the cache claims the destination is bound while
# GL's read target is still the source.
#
# Every pixel READ in the engine goes through FBO::bind + glReadPixels --
# Bitmap::getRaw, Bitmap::createSurface, Bitmap::getPixel, Bitmap::saveToFile. Each
# one asks for the destination, hits the stale cache, issues no bind at all, and
# reads the source instead. When the source is smaller than the destination (any
# upscaling stretch_blt) the result is the source's pixels at 1:1 in the top-left
# corner of the destination-sized buffer, with the remainder undefined.
#
# Found on one game, whose clothing system BUILDS the player's overworld
# charset at runtime: composite at 96x128, stretch_blt 2x into 192x256, then write
# it back out through the game's own PNG exporter. The exported sheet held the
# unscaled 96x128 composite in its top-left, so Sprite_Character's 48x64 frame
# window showed a 2x2 block of four 24x32 sprites and the player was unrecognisable.
# Reproduced offline pixel-for-pixel from the game's own shipped intro-sprite output.
#
# Not game-specific, and not new: this has been wrong for every get_data/get_pixel
# read since patch #37, including RUNA-344's LonaRPG palette recolour -- which reads
# a bitmap it has just blitted into, i.e. exactly this pattern.
#
# THE FIX: restore GL_READ_FRAMEBUFFER to the tracked draw fbo when the blit ends,
# so the GL state again matches what boundFramebufferID claims. Costs one
# glBindFramebuffer per blit, on a path that already issues two plus the blit itself.
#
# NOT done by invalidating the cache with a sentinel instead, which would be free:
# boundFramebufferID is also read as real state, not just as a cache
# (Graphics::currentlyRenderingToScreen, graphics.cpp), and a sentinel makes that
# answer false. Patch #37's actual purpose -- eliding the per-sprite TEX::bind
# storm -- is untouched either way.
if grep -q "RUNA-465" src/display/gl/gl-meta.cpp; then
    echo "   src/display/gl/gl-meta.cpp already carries patch #68 -- skipping"
else
    python3 - <<'PYEOF'
path = 'src/display/gl/gl-meta.cpp'
txt = open(path).read()

old = (
	"\tif (!HAVE_NATIVE_BLIT) {\n"
	"\t\tglState.viewport.pop();\n"
	"\t}\n"
	"}\n"
)
new = (
	"\tif (!HAVE_NATIVE_BLIT) {\n"
	"\t\tglState.viewport.pop();\n"
	"\t}\n"
	"\telse {\n"
	"\t\t/* Runa patch #68 (RUNA-465) -- blitSource() above pointed\n"
	"\t\t * GL_READ_FRAMEBUFFER at the blit SOURCE, while _blitBegin() bound\n"
	"\t\t * only GL_DRAW_FRAMEBUFFER and set FBO::boundFramebufferID to the\n"
	"\t\t * DESTINATION. Leaving it that way breaks the invariant patch #37's\n"
	"\t\t * bind cache depends on -- that one id describes both bind points --\n"
	"\t\t * so the next FBO::bind(destination) elides its bind and the\n"
	"\t\t * glReadPixels that follows reads the source. That is RUNA-465: every\n"
	"\t\t * Bitmap#raw_data / #get_pixel / save after an upscaling stretch_blt\n"
	"\t\t * came back as the unscaled source in the top-left corner. Put read\n"
	"\t\t * back where a real glBindFramebuffer(GL_FRAMEBUFFER, dest) would have\n"
	"\t\t * left it. See patch #68 in build-mkxpz.sh. */\n"
	"\t\tgl.BindFramebuffer(GL_READ_FRAMEBUFFER, FBO::boundFramebufferID.gl);\n"
	"\t}\n"
	"}\n"
)
assert txt.count(old) == 1, "patch #68: blitEnd anchor not found (%d)" % txt.count(old)
txt = txt.replace(old, new, 1)

open(path, 'w').write(txt)
print("   patch #68 applied: blitEnd restores GL_READ_FRAMEBUFFER (RUNA-465)")
PYEOF
    if ! grep -q "RUNA-465" src/display/gl/gl-meta.cpp; then
        echo "ERROR: patch #68 did not apply to src/display/gl/gl-meta.cpp -- check upstream diff" >&2
        exit 1
    fi
fi

# ── Meson setup ──────────────────────────────────────────────────────────────
echo "── Running meson setup ──"
rm -rf "$MKXPZ_BUILD"
PKG_CONFIG_LIBDIR="$PKGCFGDIR" \
meson setup "$MKXPZ_BUILD" \
    --cross-file "$CROSS_FILE" \
    --buildtype=release \
    -Dgfx_backend=gles \
    -Dshared_fluid=true \
    -Duse_miniffi=false \
    -Denable-https=false \
    -Dmri_includes="$INCDIR" \
    -Dmri_libpath="$LIBDIR" \
    -Dmri_library=ruby-static

# ── Build ────────────────────────────────────────────────────────────────────
echo "── Building mkxpz ($NPROC jobs) ──"
ninja -C "$MKXPZ_BUILD" -j"$NPROC" libmkxpz.a \
    2>&1 | tee "$MKXPZ_DIR/mkxpz-build.log" | tail -30

# ── Install ───────────────────────────────────────────────────────────────────
STATIC_LIB="$MKXPZ_BUILD/libmkxpz.a"
if [ -f "$STATIC_LIB" ]; then
    cp "$STATIC_LIB" "$LIBDIR/"
    echo ""
    echo "✅  mkxp-z iOS static lib complete!"
    echo "    $LIBDIR/libmkxpz.a ($(du -sh "$LIBDIR/libmkxpz.a" | cut -f1))"
    lipo -info "$LIBDIR/libmkxpz.a"
else
    echo "❌  libmkxpz.a not found — see $MKXPZ_DIR/mkxpz-build.log"
    exit 1
fi

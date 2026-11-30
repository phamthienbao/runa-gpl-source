#!/usr/bin/env bash
# Patches for mkxp-z's bundled SDL2 fork (libsdl-org/SDL via the mkxp-z/SDL
# mirror, branch mkxp-z-2.28.1). Called from scripts/ios.make right after the
# sdl2 clone, before the cmake configure/build -- unlike build-mkxpz.sh's
# numbered patches (which target mkxp-z's own src/*.cpp), SDL2 is a separate
# dependency built into libSDL2.a before mkxp-z is ever touched, so it needs
# its own patch step wired at clone time.
#
# Usage: patch-sdl2.sh <path-to-cloned-sdl2-source>

set -euo pipefail

SDL2_SRC="$1"
cd "$SDL2_SRC"

echo "── Applying SDL2 patches ──"

# Patch #1: stop updateKeyboard() (SDL_uikitviewcontroller.m) from resizing
# the live GL/Metal rendering view for on-screen-keyboard avoidance.
#
# self.view here IS mkxp-z's actual SDL_uikitopenglview / SDL_uikitmetalview
# -- the surface the RGSS render thread continuously draws to on a background
# thread. Every call (SDL_StartTextInput/SDL_StopTextInput -> UIKit's
# UIKeyboardWillShow/HideNotification -> keyboardWillShow:/keyboardWillHide:
# -> setKeyboardHeight: -> updateKeyboard, or SDL_SetTextInputRect while the
# keyboard is visible) mutates self.view.frame on the MAIN thread with zero
# synchronization against that render thread. Setting .frame triggers UIKit's
# layoutSubviews on this view, which for the GL path calls updateFrame() ->
# renderbufferStorage:fromDrawable: (recreating the backing store), and for
# the Metal path calls updateDrawableSize() -- both touching the shared
# CAEAGLLayer/CAMetalLayer + EAGLContext the render thread is concurrently
# using. Confirmed root cause of a device crash (EXC_CRASH/SIGABRT, Metal
# command-buffer validation abort via MTLReportFailure) when toggling Runa's
# "Show Keyboard" button during gameplay -- crash log showed the main thread
# aborting inside SDL_uikitopenglview updateFrame/layoutSubviews while
# GraphicsPrivate::redrawScreen (RGSS render thread) was mid-frame on the same
# drawable.
#
# Runa's games render their own on-screen text (RGSS Input.text_input) --
# there is no visible native UITextField overlapping game content that
# legitimately needs the keyboard-avoidance shift. This also matches an
# invariant Runa's own code already established for this exact view:
# mkxpz_bridge.mm's viewport-zoom transform (RUNA-329/356) is explicitly
# documented as "never touching frame/bounds/backing store" on the SDL root
# view, only .transform. Stock SDL2 was the one remaining path still doing
# it. Fix: make updateKeyboard() a no-op. Both of its call sites
# (setKeyboardHeight: and UIKit_SetTextInputRect) only need the method to
# exist, not to do anything -- the on-screen keyboard's OS-level presentation
# is unaffected either way.
if ! grep -q "Runa: never resize/reposition the live GL/Metal rendering view" src/video/uikit/SDL_uikitviewcontroller.m; then
    python3 - <<'PYEOF'
with open('src/video/uikit/SDL_uikitviewcontroller.m') as f:
    txt = f.read()

old = (
    "- (void)updateKeyboard\n"
    "{\n"
    "    CGAffineTransform t = self.view.transform;\n"
    "    CGPoint offset = CGPointMake(0.0, 0.0);\n"
    "    CGRect frame = UIKit_ComputeViewFrame(window, self.view.window.screen);\n"
    "\n"
    "    if (self.keyboardHeight) {\n"
    "        int rectbottom = self.textInputRect.y + self.textInputRect.h;\n"
    "        int keybottom = self.view.bounds.size.height - self.keyboardHeight;\n"
    "        if (keybottom < rectbottom) {\n"
    "            offset.y = keybottom - rectbottom;\n"
    "        }\n"
    "    }\n"
    "\n"
    "    /* Apply this view's transform (except any translation) to the offset, in\n"
    "     * order to orient it correctly relative to the frame's coordinate space. */\n"
    "    t.tx = 0.0;\n"
    "    t.ty = 0.0;\n"
    "    offset = CGPointApplyAffineTransform(offset, t);\n"
    "\n"
    "    /* Apply the updated offset to the view's frame. */\n"
    "    frame.origin.x += offset.x;\n"
    "    frame.origin.y += offset.y;\n"
    "\n"
    "    self.view.frame = frame;\n"
    "}\n"
)
new = (
    "- (void)updateKeyboard\n"
    "{\n"
    "    /* Runa: never resize/reposition the live GL/Metal rendering view for\n"
    "     * on-screen-keyboard avoidance -- see patch #1 in patch-sdl2.sh for\n"
    "     * why. Both call sites (setKeyboardHeight: and\n"
    "     * UIKit_SetTextInputRect) only need this method to exist, not to do\n"
    "     * anything; the OS keyboard's own presentation is unaffected. */\n"
    "}\n"
)

if old not in txt:
    print("   WARNING: SDL_uikitviewcontroller.m updateKeyboard() body not found -- check upstream diff")
else:
    txt = txt.replace(old, new, 1)
    with open('src/video/uikit/SDL_uikitviewcontroller.m', 'w') as f:
        f.write(txt)
    print("   patched src/video/uikit/SDL_uikitviewcontroller.m: updateKeyboard() no longer mutates self.view.frame")
PYEOF
fi

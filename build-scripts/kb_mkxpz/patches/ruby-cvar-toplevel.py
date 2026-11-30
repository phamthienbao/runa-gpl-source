#!/usr/bin/env python3
"""Runa Ruby Patch 4 -- a class variable at PLAIN top level is served from
Object instead of raising.

WHY
---
Ruby 3.0 turned `@@var` written at top level into
`RuntimeError: class variable access from toplevel`.  Ruby 1.8 -- which is
what RGSS1 actually ships, and what the mkxp-z builds these games are
distributed with embed -- allowed it and stored the variable on Object, as
did every Ruby up to 2.7 (with a warning).  So the construct is correct on
the reference platform and fatal here.

Reported case: an RGSS1 game whose one packed script
section `eval`s every file in `Data/Scripts/`.  `004_Win32API.rb:62` opens
its `$MKXP` branch with a bare `@@RGSSWINDOW=nil`; the game's own loader
re-raises, so the game cannot boot at all.  It is not a section Runa can
afford to lose either -- `Win32API.pbFindRgssWindow` is defined there and
called from `051_Scene_Movie`, `144_PSystem_Controls` and
`025_Sprite_Resizer`, and RUNA-396 already makes those calls succeed.

WHY THIS IS NARROW, AND MUST STAY NARROW
----------------------------------------
Deleting the raise outright would also REVIVE code that is dead today and
is correctly dead.  Ruby's walk skips singleton crefs before it reaches the
top level, so `class << Obj; @@x = ...; end` lands here too -- and two games
in the local library ship exactly that, both currently discarded whole:

  * Atline, Town of Gears -- `class << Graphics` (118 sites), a Win32API
    window resizer that also aliases `Graphics.update` to per-frame window
    polling.  Recorded as deliberately-not-fixed in CHANGELOG (RUNA-568).
  * Sin Path Diorama -- `class << Graphics` (3 sites), which REPLACES
    `Graphics.snap_to_bitmap` with a GDI BitBlt of the desktop.  Every
    Win32API call in it returns 0 under Runa and it ends in
    `RtlMoveMemory.call(hb.address, ...)`, which mkxp-z has no `address`
    for.  Reviving it breaks every screen-snap transition in a game that
    works today.

So the repair fires only when the cref walk reached the top level having
passed through NOTHING but eval-pushed crefs -- i.e. the code really was
written at plain top level.  Any singleton involvement (`class << obj`,
`instance_eval`) keeps raising, which leaves both games byte-identical.
Measured over the whole local library: 5 sites repaired (the reported game, one
file), 121 declined (Atline 118, Sin Path Diorama 3), nothing else has one.

ESCAPE HATCH / CONTROL
----------------------
`RUNA_STRICT` (same constant Patch 3 uses) restores stock 3.1 behaviour at
runtime, in the same binary.  That is what lets the off-device harness run
its controls without building a second Ruby.

Usage: ruby-cvar-toplevel.py <path to vm_insnhelper.c>
Exit 0 = patched or already patched, 2 = anchors not found.
"""
import sys

MARKER = "runa_cvar_toplevel_should_raise"

HELPERS = '''/* ---- Runa Patch 4: class variable at plain top level (see
 * patches/ruby-cvar-toplevel.py for the full reasoning) ---------------- */
static int
runa_cvar_toplevel_should_raise(void)
{
    if (!rb_const_defined(rb_cObject, rb_intern("RUNA_STRICT")))
        return 0;
    return RTEST(rb_const_get(rb_cObject, rb_intern("RUNA_STRICT")));
}

static VALUE
runa_cvar_toplevel_log_body(VALUE unused)
{
    if (rb_const_defined(rb_cObject, rb_intern("RUNA_DIAG"))) {
        rb_funcall(rb_const_get(rb_cObject, rb_intern("RUNA_DIAG")),
                   rb_intern("miss"), 4,
                   ID2SYM(rb_intern("platform")),
                   rb_str_new_cstr("Ruby"),
                   ID2SYM(rb_intern("cvar_toplevel")),
                   rb_str_new_cstr("@@var at plain toplevel served from Object"
                                   " -- pre-3.0 semantics (Runa Patch 4)"));
    }
    return Qnil;
}

/* The repair is on a SUCCESS path, so a diagnostic that raised would turn a
 * working access into the crash this patch exists to remove.  rb_protect,
 * and the pending exception is cleared. Bounded because a game can reach
 * this every frame; RUNA_DIAG.miss dedups on its own key besides. */
static void
runa_cvar_toplevel_log(void)
{
    static int served = 0;
    int state = 0;
    if (served >= 32) return;
    served++;
    rb_protect(runa_cvar_toplevel_log_body, Qnil, &state);
    if (state) rb_set_errinfo(Qnil);
}

'''

OLD_SIG = (
    "static inline VALUE\n"
    "vm_get_cvar_base(const rb_cref_t *cref, const rb_control_frame_t *cfp, int top_level_raise)\n"
    "{\n"
    "    VALUE klass;\n"
)
NEW_SIG = (
    HELPERS +
    "static inline VALUE\n"
    "vm_get_cvar_base(const rb_cref_t *cref, const rb_control_frame_t *cfp, int top_level_raise)\n"
    "{\n"
    "    VALUE klass;\n"
    "    int runa_via_singleton = 0;\t/* Runa Patch 4 */\n"
)

OLD_WALK = (
    "\t    CREF_PUSHED_BY_EVAL(cref) || CREF_SINGLETON(cref))) {\n"
    "\tcref = CREF_NEXT(cref);\n"
    "    }\n"
    "    if (top_level_raise && !CREF_NEXT(cref)) {\n"
    "        rb_raise(rb_eRuntimeError, \"class variable access from toplevel\");\n"
    "    }\n"
)
NEW_WALK = (
    "\t    CREF_PUSHED_BY_EVAL(cref) || CREF_SINGLETON(cref))) {\n"
    "\t/* Runa Patch 4: remember whether a SINGLETON cref was skipped on the\n"
    "\t * way out.  `class << obj` and instance_eval land at the top level\n"
    "\t * the same way plain top-level code does, and only the plain case is\n"
    "\t * repaired. */\n"
    "\tif (CREF_SINGLETON(cref) ||\n"
    "\t    (!NIL_P(CREF_CLASS(cref)) && FL_TEST(CREF_CLASS(cref), FL_SINGLETON))) {\n"
    "\t    runa_via_singleton = 1;\n"
    "\t}\n"
    "\tcref = CREF_NEXT(cref);\n"
    "    }\n"
    "    if (top_level_raise && !CREF_NEXT(cref)) {\n"
    "        if (runa_via_singleton || runa_cvar_toplevel_should_raise()) {\n"
    "            rb_raise(rb_eRuntimeError, \"class variable access from toplevel\");\n"
    "        }\n"
    "        runa_cvar_toplevel_log();\n"
    "    }\n"
)


def main(path):
    with open(path) as f:
        txt = f.read()
    if MARKER in txt:
        print("-- vm_insnhelper.c: Patch 4 (cvar at toplevel) already applied --")
        return 0
    missing = [n for n, s in (("vm_get_cvar_base signature", OLD_SIG),
                              ("cref walk + raise", OLD_WALK)) if s not in txt]
    if missing:
        print(f"   WARNING: vm_insnhelper.c Patch 4 anchors not found: {missing}"
              " -- check upstream diff")
        return 2
    txt = txt.replace(OLD_SIG, NEW_SIG, 1).replace(OLD_WALK, NEW_WALK, 1)
    with open(path, "w") as f:
        f.write(txt)
    print("-- Patched vm_insnhelper.c: @@var at plain toplevel served from Object --")
    return 0


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    sys.exit(main(sys.argv[1]))

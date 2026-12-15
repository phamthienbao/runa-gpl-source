"""Runa Ruby Patch 6 -- a private Kernel method called WITH a receiver goes to
the receiver's own method_missing when the game wrote one.

WHY
---
mkxp-z's Ruby fork switches method visibility off: in vm_call_method,
`case METHOD_VISI_PRIVATE:` and `case METHOD_VISI_PROTECTED:` both start with
`goto call_anyway;` ("public/private methods are disabled in mkxp-z").  So
`obj.select(0)` runs Kernel#select (IO.select) even though Kernel#select is
private.  On the PC (RGSS3, Ruby 1.9.2) and on stock 3.1 the same call is a
private call with an explicit receiver, which Ruby hands to
`obj.method_missing(:select, 0)`.

Reported case (RUNA-768): one RGSS3 game's confirm window calls
`@popup_confirm_window.select(0)`. Its window class has no `select` of its
own; the game's base window class has a method_missing that forwards
every unknown name to its inner Window_Command.  Under mkxp-z the
call never gets there: IO.select(0) raises "wrong argument type Integer
(expected Array)" and the game closes the moment the player confirms.
Device probe 2026-11-29 (dev 1.5.6+932): even an empty class whose only
method is method_missing gets IO.select for `.select(0)`.

WHY THIS IS NARROW, AND MUST STAY NARROW
----------------------------------------
Visibility stays off everywhere else, because fan games built on mkxp-z were
tested that way.  The stock route is restored only when ALL of these hold:

  1. the call has an explicit receiver (no VM_CALL_FCALL), so a bare
     `format(...)` or `select(...)` inside the class still runs Kernel's;
  2. the method found is private and owned by Kernel or by a module in
     Kernel's ancestors (Runa prepends RUNA_FMT_KERNEL for sprintf/format);
  3. the receiver's class has a method_missing that the GAME wrote: not
     BasicObject's, not one owned by Object or Kernel, and not one defined in
     Runa's own preload file (`runa_audio_patch.rb`).  Runa defines
     method_missing on Object, String, Hash, Font and a few modules, so
     "not the basic one" alone would turn privacy back on for every object.

A call that passes 1 and 2 but not 3 runs the method as mkxp-z does, through
a call cache copied onto the stack, the same trick stock Ruby uses for
protected calls.  That keeps the call site from caching a fastpath, so a
class that defines method_missing AFTER the site was first used is still
seen.  These calls are rare (an explicit receiver on a Kernel function), so
the extra lookup per call costs nothing measurable.

ESCAPE HATCH / CONTROL
----------------------
`RUNA_STRICT` (same constant Patches 3 and 4 use) turns the repair off at
runtime, in the same binary, which is the mkxp-z behaviour.  That is the
in-binary control for comparing the two.

Usage: ruby-private-to-method-missing.py <path to vm_insnhelper.c>
Exit 0 = patched or already patched, 2 = anchors not found.
"""
import sys

MARKER = "runa_p6_game_method_missing"

HELPERS = '''/* ---- Runa Patch 6: private Kernel method with a receiver goes to the
 * game's method_missing (see patches/ruby-private-to-method-missing.py) -- */
static int
runa_p6_disabled(void)
{
    if (!rb_const_defined(rb_cObject, rb_intern("RUNA_STRICT")))
        return 0;
    return RTEST(rb_const_get(rb_cObject, rb_intern("RUNA_STRICT")));
}

/* Kernel's own functions, and anything Runa prepends to Kernel. */
static int
runa_p6_kernel_owned(const rb_callable_method_entry_t *cme)
{
    VALUE owner;
    if (!cme) return 0;
    owner = cme->owner;
    if (owner == rb_mKernel) return 1;
    if (RB_TYPE_P(owner, T_MODULE) && RTEST(rb_class_inherited_p(rb_mKernel, owner)))
        return 1;
    return 0;
}

/* 1 when the receiver's method_missing was written by the game. */
static int
runa_p6_game_method_missing(VALUE recv)
{
    static const char runa_file[] = "runa_audio_patch.rb";
    const long tlen = (long)sizeof(runa_file) - 1;
    const rb_method_entry_t *me = rb_method_entry(CLASS_OF(recv), idMethodMissing);
    VALUE owner, loc, path;
    long n;

    if (!me || UNDEFINED_METHOD_ENTRY_P(me)) return 0;
    owner = me->owner;
    if (owner == rb_cBasicObject || owner == rb_cObject || owner == rb_mKernel)
        return 0;
    loc = rb_method_entry_location(me);
    if (NIL_P(loc) || !RB_TYPE_P(loc, T_ARRAY) || RARRAY_LEN(loc) < 1) return 0;
    path = RARRAY_AREF(loc, 0);
    if (!RB_TYPE_P(path, T_STRING)) return 0;
    n = RSTRING_LEN(path);
    if (n >= tlen && memcmp(RSTRING_PTR(path) + n - tlen, runa_file, tlen) == 0)
        return 0;
    return 1;
}

static VALUE
runa_p6_log_body(VALUE args)
{
    VALUE recv = RARRAY_AREF(args, 0);
    VALUE mid = RARRAY_AREF(args, 1);
    if (rb_const_defined(rb_cObject, rb_intern("RUNA_DIAG"))) {
        VALUE msg = rb_sprintf("Kernel#%"PRIsVALUE" called with a receiver on %"PRIsVALUE
                               " -- sent to its own method_missing, as on the PC (Runa Patch 6)",
                               rb_sym2str(mid), rb_class_name(rb_obj_class(recv)));
        rb_funcall(rb_const_get(rb_cObject, rb_intern("RUNA_DIAG")),
                   rb_intern("miss"), 4,
                   ID2SYM(rb_intern("platform")),
                   rb_str_new_cstr("Ruby"),
                   ID2SYM(rb_intern("private_to_method_missing")),
                   msg);
    }
    return Qnil;
}

/* On a success path, so a diagnostic that raised must not break the call:
 * rb_protect, error cleared, and bounded. */
static void
runa_p6_log(VALUE recv, ID mid)
{
    static int served = 0;
    int state = 0;
    if (served >= 32) return;
    served++;
    rb_protect(runa_p6_log_body, rb_ary_new_from_args(2, recv, ID2SYM(mid)), &state);
    if (state) rb_set_errinfo(Qnil);
}

'''

OLD_SIG = (
    "static inline VALUE\n"
    "vm_call_method(rb_execution_context_t *ec, rb_control_frame_t *cfp, struct rb_calling_info *calling)\n"
    "{\n"
)
NEW_SIG = HELPERS + OLD_SIG

OLD_PRIVATE = (
    "\t  case METHOD_VISI_PRIVATE:\n"
    "        goto call_anyway;\n"
)
NEW_PRIVATE = (
    "\t  case METHOD_VISI_PRIVATE:\n"
    "\t    /* Runa Patch 6: an explicit-receiver call of a private Kernel\n"
    "\t     * method goes to the receiver's method_missing when the game\n"
    "\t     * wrote one (stock Ruby's route); otherwise mkxp-z's call_anyway,\n"
    "\t     * through an uncached cc so the answer is re-checked each call. */\n"
    "\t    if (!(vm_ci_flag(ci) & VM_CALL_FCALL) &&\n"
    "\t        runa_p6_kernel_owned(vm_cc_cme(cc)) && !runa_p6_disabled()) {\n"
    "\t        if (runa_p6_game_method_missing(calling->recv)) {\n"
    "\t            enum method_missing_reason stat = MISSING_PRIVATE;\n"
    "\t            if (vm_ci_flag(ci) & VM_CALL_VCALL) stat |= MISSING_VCALL;\n"
    "\t            vm_cc_method_missing_reason_set(cc, stat);\n"
    "\t            runa_p6_log(calling->recv, vm_ci_mid(ci));\n"
    "\t            return vm_call_method_missing(ec, cfp, calling);\n"
    "\t        }\n"
    "\t        else {\n"
    "\t            struct rb_callcache runa_cc_on_stack = *cc;\n"
    "\t            FL_SET_RAW((VALUE)&runa_cc_on_stack, VM_CALLCACHE_UNMARKABLE);\n"
    "\t            calling->cc = &runa_cc_on_stack;\n"
    "\t            return vm_call_method_each_type(ec, cfp, calling);\n"
    "\t        }\n"
    "\t    }\n"
    "        goto call_anyway;\n"
)


def main(path):
    with open(path) as f:
        txt = f.read()
    if MARKER in txt:
        print("-- vm_insnhelper.c: Patch 6 (private Kernel method -> game method_missing) already applied --")
        return 0
    missing = [n for n, s in (("vm_call_method signature", OLD_SIG),
                              ("private case goto call_anyway", OLD_PRIVATE)) if s not in txt]
    if missing:
        print(f"   WARNING: vm_insnhelper.c Patch 6 anchors not found: {missing}"
              " -- check upstream diff")
        return 2
    if txt.count(OLD_PRIVATE) != 1:
        print("   WARNING: Patch 6 private-case anchor is not unique -- not applied")
        return 2
    txt = txt.replace(OLD_SIG, NEW_SIG, 1).replace(OLD_PRIVATE, NEW_PRIVATE, 1)
    with open(path, "w") as f:
        f.write(txt)
    print("-- Patched vm_insnhelper.c: private Kernel method with a receiver -> game method_missing --")
    return 0


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    sys.exit(main(sys.argv[1]))

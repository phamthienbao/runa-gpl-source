#!/usr/bin/env python3
"""Runa Ruby Patch 5 -- `begin ... else ... end` with no `rescue` warns again
instead of being a hard SyntaxError.

WHY
---
Ruby 2.6 promoted "else without rescue is useless" from a warning to a parse
ERROR (`yyerror1` in parse.y's `bodystmt` rule).  Every Ruby an RGSS engine
actually shipped -- 1.8 for RGSS1, and the Ruby 1.8 embedded in the mkxp-z
builds these games are distributed with -- accepted it, ran the `begin` body
and then the `else` body in sequence.

One game's `Data/Scripts/700_OnlineBattles.rb` has two of them
(:5730 and :5773), both written as "do this, then do that":

    begin
      yield record
    else
      print ProtocolError.new("Unconsumed input: #{record}") if !record.empty?
    end

A SyntaxError in one folder-loaded file is fatal for that game: its loader
does `rescue ScriptError; raise ScriptError.new($!.message)`, so the whole
launch dies.  This is the second of the two blockers that keep that game from
booting; Patch 4 (class variable at plain top level) is the first.

WHAT IT DOES NOT CHANGE
-----------------------
The semantics are already present and merely unreachable: `new_bodystmt` still
carries `else if (rescue_else) { result = block_append(p, result, rescue_else); }`,
which is exactly the pre-2.6 "run both in sequence" behaviour.  So this patch
only moves the diagnostic, it does not invent an execution model.

It is strictly error-to-success and cannot reach code that compiles today: the
branch fires only when `opt_rescue` is empty, which is a hard parse failure on
stock 3.1, so nothing that runs now can depend on it.  `begin/rescue/else/end`
is untouched.

Usage: ruby-else-without-rescue.py <path to parse.y>
Exit 0 = patched or already patched, 2 = anchor not found.
"""
import sys

OLD = '{if (!$2) {yyerror1(&@3, "else without rescue is useless");}}'
NEW = ('{if (!$2) {/* Runa Patch 5 -- a warning again, as it was through 2.5;\n'
       '\t\t\t     * see patches/ruby-else-without-rescue.py */\n'
       '\t\t\t    rb_warn0L(@3.beg_pos.lineno, "else without rescue is useless");}}')


def main(path):
    with open(path) as f:
        txt = f.read()
    if "Runa Patch 5" in txt:
        print("-- parse.y: Patch 5 (else without rescue) already applied --")
        return 0
    n = txt.count(OLD)
    if n != 1:
        print(f"   WARNING: parse.y Patch 5 anchor found {n} times, expected 1"
              " -- check upstream diff")
        return 2
    with open(path, "w") as f:
        f.write(txt.replace(OLD, NEW, 1))
    print("-- Patched parse.y: `begin/else/end` without rescue warns instead of failing --")
    return 0


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    sys.exit(main(sys.argv[1]))

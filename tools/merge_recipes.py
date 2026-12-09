"""Merges recipe files (glidepath_recipes.bin) made from different recordings of one game.

Each recording only holds what that play session met, so a pack's recipe file
grows by merging the new one into it: pipelines are matched by their content
(the first 4 bytes, "seconds after launch when first seen", are ignored and the
earliest kept), shader hashes and root signatures by their own bytes.

The compute layout rule ('L', see make_recipes.py) is kept when the inputs that
have one agree. An input without one doesn't veto it: make_recipes.py leaves it
out when it can't read the shaders' declarations (DXIL, Shader Model 6), not
only when a recording breaks it - so check a new recording's message.

  python tools/merge_recipes.py <out.bin> <in1.bin> <in2.bin> [...]
"""
import struct, sys


def read(path):
    d = open(path, "rb").read()
    assert d[:8] == b"GPRCP001", path + ": not a Glidepath recipe file"
    recs = []; q = 16
    while q + 5 <= len(d):
        kind = d[q:q + 1]; n = struct.unpack_from("<I", d, q + 1)[0]
        assert q + 5 + n <= len(d), path + ": cut short"
        recs.append((kind, d[q + 5:q + 5 + n])); q += 5 + n
    return d[8:16], recs


out_path, inputs = sys.argv[1], sys.argv[2:]
assert len(inputs) >= 2, __doc__
header = None
hashes, roots, pipes, rules = {}, {}, {}, []
for path in inputs:
    h, recs = read(path)
    assert header is None or h == header, path + ": made for a different build of the game (exe size differs)"
    header = h
    rule = set()
    for kind, pay in recs:
        if kind == b"H": hashes.setdefault(pay[:16], pay)
        elif kind == b"R": roots.setdefault(pay, pay)
        elif kind == b"P":
            key = pay[4:]; t = struct.unpack_from("<I", pay)[0]
            if key not in pipes or t < struct.unpack_from("<I", pipes[key])[0]: pipes[key] = pay
        elif kind == b"L": rule.add(pay)
        else: raise SystemExit(path + ": unknown record " + repr(kind))
    rules.append(rule)
    print("%s: %d pipelines, %d shaders, %d root signatures, layout rule %s"
          % (path, sum(k == b"P" for k, _ in recs), sum(k == b"H" for k, _ in recs),
             sum(k == b"R" for k, _ in recs), "yes" if rule else "no"))
have = [r for r in rules if r]
keep_rule = bool(have) and all(r == have[0] for r in have)

out = bytearray(b"GPRCP001" + header)
for kind, group in ((b"H", hashes.values()), (b"R", roots.values()),
                    (b"P", sorted(pipes.values(), key=lambda p: struct.unpack_from("<I", p)[0])),
                    (b"L", have[0] if keep_rule else ())):
    for pay in group: out += kind + struct.pack("<I", len(pay)) + pay
open(out_path, "wb").write(out)
print("%s: %d pipelines, %d shaders, %d root signatures, layout rule %s - %.1f MB"
      % (out_path, len(pipes), len(hashes), len(roots), "kept" if keep_rule else "left out (none, or the inputs disagree)",
         len(out) / 1048576.0))

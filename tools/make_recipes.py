"""Makes glidepath_recipes.bin from a recording (glidepath_pipelines.bin).

A recording holds every pipeline the game built, with its shaders' code. A
recipe file is the same list with the shader code taken out: each pipeline's
settings, the hashes and sizes of its shaders, and its root signature. It
holds none of the game's code, so it can ship with a release; with
[Shaders] Ahead = 1 Glidepath finds the shaders in the game's own memory and
builds the pipelines before the game asks for them.

Records kept: 'R' root signatures (not one the game handed over inside a whole
shader: that would be its code), 'P' pipelines. Added: 'H' = a shader's hash
and a CRC-32 of its code (so a copy taken from memory can be checked), and
'L' = for compute pipelines, which root signature goes with how many constant
buffers the shader declares - written only if that holds for every compute
pipeline in the recording. With it Glidepath also builds compute pipelines
nobody recorded.

  python tools/make_recipes.py <glidepath_pipelines.bin> <glidepath_recipes.bin>
"""
import struct, sys, zlib, collections
from recipe_records import holds_shader, records


def stage_and_cbs(code):
    """A shader's stage (5 = compute) and highest constant buffer register + 1, from its declarations."""
    nchunks = struct.unpack_from("<I", code, 28)[0]
    for c in range(nchunks):
        off = struct.unpack_from("<I", code, 32 + c * 4)[0]
        if code[off:off + 4] not in (b"SHEX", b"SHDR"): continue
        d = off + 8
        ntok = struct.unpack_from("<I", code, d + 4)[0]
        toks = struct.unpack_from("<%dI" % ntok, code, d)
        top = 0; i = 2
        while i < ntok:
            t = toks[i]; op = t & 0x7FF
            ln = toks[i + 1] if op == 0x35 else (t >> 24) & 0x7F
            if ln == 0: break
            if op == 0x59:
                j = i + 1
                if t & 0x80000000:
                    while toks[j] & 0x80000000: j += 1
                    j += 1
                operand = toks[j]; j += 1
                if operand & 0x80000000:
                    while toks[j] & 0x80000000: j += 1
                    j += 1
                if toks[j] < 64: top = max(top, toks[j] + 1)
            i += ln
        return toks[0] >> 16, top
    return -1, 0


src = open(sys.argv[1], "rb").read()
assert src[:8] == b"GPPSO001", "not a Glidepath recording"
out = bytearray(b"GPRCP001" + src[8:16])          # the game's exe size carries over
q = 16; counts = {"S": 0, "R": 0, "P": 0}; shader_bytes = 0
shaders = {}; compute = []
# layouts that hold a whole shader stay out, and with them the pipelines that use one: they couldn't be built
left_out = {pay[:8] for kind, pay in records(src) if kind == "R" and holds_shader(pay[8:])}
without = 0
while q + 5 <= len(src):
    kind = chr(src[q]); n = struct.unpack_from("<I", src, q + 1)[0]
    if q + 5 + n > len(src) or kind not in counts: break
    counts[kind] += 1
    pay = src[q + 5:q + 5 + n]
    if kind == "R" and holds_shader(pay[8:]):
        counts["R"] -= 1
    elif kind == "S":
        shader_bytes += n
        shaders[pay[:16]] = pay[16:]
        h = pay[:16] + struct.pack("<I", zlib.crc32(pay[16:]) & 0xFFFFFFFF)
        out += b"H" + struct.pack("<I", len(h)) + h
    else:
        cs = None
        if kind == "P":
            key = pay[4:]; k = 0; rs = None; shape = []
            while k + 8 <= len(key):
                ty, ln = struct.unpack_from("<II", key, k); p = key[k + 8:k + 8 + ln]; k += 8 + ln
                if ty == 6 and struct.unpack_from("<I", p, 16)[0]: cs = p[:16]
                elif ty == 0: rs = p
                shape.append((ty, None if ty in (0, 6) else p))
            if rs is not None and rs[:8] in left_out:
                counts["P"] -= 1; without += 1; q += 5 + n
                continue
            if cs is not None: compute.append((cs, rs, tuple(shape)))
        # --no-compute (a test): leave every compute pipeline out, so all of them have to be guessed
        if not (cs is not None and "--no-compute" in sys.argv): out += src[q:q + 5 + n]
    q += 5 + n

# the layout table: constant buffers -> root signature, if it is a rule in this game
table = collections.defaultdict(set); shapes = set()
for cs, rs, shape in compute:
    shapes.add(shape)
    code = shaders.get(cs)
    if code is None or rs is None: continue
    stage, cbs = stage_and_cbs(code)
    if stage == 5: table[cbs].add(rs)
rule = bool(table) and all(len(v) == 1 for v in table.values()) and \
       shapes == {((18, struct.pack("<I", 1)), (0, None), (6, None))}
if rule:
    for cbs, v in sorted(table.items()):
        pay = struct.pack("<I", cbs) + next(iter(v))
        out += b"L" + struct.pack("<I", len(pay)) + pay
open(sys.argv[2], "wb").write(out)
print(f"{counts['P']} pipelines, {counts['R']} root signatures kept; {counts['S']} shaders ({shader_bytes / 1048576:.0f} MB of code) left out"
      + (f"; {without} pipelines left out, their layout is a whole shader" if without else ""))
print(f"compute pipelines: {len(compute)}; layout rule (constant buffers -> root signature): "
      + (f"holds, {len(table)} layouts written" if rule else "does NOT hold in this recording - compute pipelines nobody recorded won't be guessed"))
print(f"{sys.argv[2]}: {len(out) / 1048576:.1f} MB")

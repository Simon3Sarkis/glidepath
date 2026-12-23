"""Makes a ray tracing recipe (glidepath_rtrecipe.bin) from a recorded glidepath_rtpipelines.bin.

The recipe keeps the state object descriptions ('O') and root signatures ('R') and drops every
shader library ('S'): Glidepath finds each library's code in the game's own memory by its digest.

    python tools/rt_recipe.py <glidepath_rtpipelines.bin> <out glidepath_rtrecipe.bin>
"""
import struct, sys
from recipe_records import holds_shader

def main(src, dst):
    b = open(src, 'rb').read()
    if b[:8] != b'GPRTSO01':
        sys.exit('not a recorded ray tracing pipeline file')
    out = bytearray(b'GPRTRC01' + b[8:16])
    q, n = 16, {'S': 0, 'R': 0, 'O': 0}
    while q + 5 <= len(b):
        kind = chr(b[q]); ln = struct.unpack_from('<I', b, q + 1)[0]
        if q + 5 + ln > len(b) or kind not in n:
            break
        n[kind] += 1
        if kind == 'R' and holds_shader(b[q + 13:q + 5 + ln]):
            n['R'] -= 1   # a whole shader handed over as a root signature: its code stays out
        elif kind != 'S':
            out += b[q:q + 5 + ln]
        q += 5 + ln
    open(dst, 'wb').write(out)
    print(f"{n['O']} state objects, {n['R']} root signatures kept; {n['S']} libraries left out -> {dst} ({len(out)} bytes)")

if __name__ == '__main__':
    main(sys.argv[1], sys.argv[2])

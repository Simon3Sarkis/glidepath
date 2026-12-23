"""Reading Glidepath's recordings and recipes: their records, and whether they hold a game's shader code.

glidepath_pipelines.bin (GPPSO001) and glidepath_rtpipelines.bin (GPRTSO01) are recordings: they hold the game's
shaders and stay on the player's PC. glidepath_recipes.bin (GPRCP001) and glidepath_rtrecipe.bin (GPRTRC01) are
recipes: they may be shared, so no shader code may be in them."""
import struct

RECORDINGS = (b"GPPSO001", b"GPRTSO01")
RECIPES = (b"GPRCP001", b"GPRTRC01")


def records(data):
    """(kind, payload) of every whole record."""
    q = 16
    while q + 5 <= len(data):
        n = struct.unpack_from("<I", data, q + 1)[0]
        if q + 5 + n > len(data):
            return
        yield chr(data[q]), data[q + 5:q + 5 + n]
        q += 5 + n


def holds_shader(blob):
    """A root signature handed over inside a whole compiled shader (parts DXIL, SHEX ...). The layout by itself is the part RTS0."""
    if len(blob) < 32 or blob[:4] != b"DXBC":
        return False
    for c in range(struct.unpack_from("<I", blob, 28)[0]):
        if 36 + c * 4 > len(blob):
            return True
        at = struct.unpack_from("<I", blob, 32 + c * 4)[0]
        if at + 8 > len(blob) or blob[at:at + 4] not in (b"RTS0", b"HASH"):
            return True
    return False


def shader_code_in(data):
    """Why this file can't be shared, or None: it's a recording, or a recipe with shader code in it."""
    if data[:8] in RECORDINGS:
        return "a recording, with the game's shaders in it"
    if data[:8] in RECIPES:
        n = sum(kind == "S" or kind == "R" and holds_shader(pay[8:]) for kind, pay in records(data))
        if n:
            return f"a recipe with {n} compiled shaders of the game in it"
    return None

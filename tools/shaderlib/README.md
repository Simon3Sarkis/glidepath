# shaderlib research tools (0.7.7, not shipped)

Offline research for the "compile the game's shaders outside the game" plan. They read the game's own
files on this machine; no game data is stored here and none may be committed.

- `utoc.py`, `lib.py`, `extract.py` - IoStore .utoc/.ucas reader, shader library index, DXIL extraction.
- `ood.py` - maps the game exe without running it (DONT_RESOLVE_DLL_REFERENCES), fills only system/CRT imports,
  and calls the game's own statically linked OodleLZ_Decompress (Stalker 2: exe+0x2683B00).
- `cover.py` - how many shaders the game used (glidepath_pipelines.bin) are in the library.
- `rts.py`, `uers.py`, `score.py` - root signature parser and the UE5 root signature rule, scored against a recording.
- `pairs.py`, `pairs2.py` - VS+PS pair prediction from shader maps + signatures.
- `shaderexp.cpp` - driver-cache experiments (--exp, --cross, --rule, --offline, --repeat).
- `pe.py`, `fn.py`, `ds.py` - capstone helpers (GP_EXE = the exe).

Run Python with `-I`. Usage example:
`python -I extract.py <game exe> "<Content/Paks>;<DLC dir>" 0x2683B00`

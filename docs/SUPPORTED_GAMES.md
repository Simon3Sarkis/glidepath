# Supported games

These 15 games have their own setup in Glidepath. In Glidepath Manager, open the game and pick
**Essentials (recommended)** to use it.

**How they were tested:** by playing them, on one PC (RTX 4090, Ryzen 9 9950X3D, 96 GB RAM), in
parts of each game, not from start to finish. Other PCs and other parts of a game can behave
differently. "Last played with" is the Glidepath version of the last play test.

| | Meaning |
|---|---|
| ✅ Smooth | No stutter worth mentioning during play. What's left is in the notes. |
| 🟡 Better | Clearly smoother, but some hitches remain. |

## ✅ Smooth

| Game | Engine | Last played with | What to know |
|---|---|---|---|
| [RESIDENT EVIL 4 (Remake)](#resident-evil-4-remake) | RE Engine | 0.7.8 | No stutter with every shader cache emptied, after about a minute in the main menu |
| FINAL FANTASY VII REBIRTH | Unreal Engine 4 | 0.7.8 | Smooth with empty shader caches too. Opening the menu still stutters |
| Stellar Blade | Unreal Engine 4 | 0.7.8 | Opening the menu still stutters (about 0.2 s) |
| High on Life | Unreal Engine 4 | 0.7.8 | Short hitch (about 0.3 s) as the world first appears |
| WILD HEARTS | Katana Engine | 0.7.8 | Fixes a crash at the first frame with RivaTuner running. Loading still has long frames |
| [S.T.A.L.K.E.R. 2: Heart of Chornobyl](#stalker-2-heart-of-chornobyl) | Unreal Engine 5 | 0.7.7 | Menu and loading are heavy on a first launch; play is smooth |
| The First Berserker: Khazan | Unreal Engine 4 | 0.7.5 | Use Essentials. The "full setup" gave frame rate bumps at the first load |
| Cronos: The New Dawn | Unreal Engine 5 | 0.7.9 | Smooth with empty shader caches too. Loading, and the first seconds after it, still have long frames |
| [Black Myth: Wukong](#black-myth-wukong) | Unreal Engine 5 | 0.7.8 | Felt smooth in a short run with empty shader caches. Let the shader screen finish first; loading still has long frames |
| Alan Wake 2 | Northlight | 0.6.7 | No hitches after the first 30 seconds (loading) |
| Lies of P | Unreal Engine 4 | 0.5.0 | One hitch in a run with empty shader caches |
| STAR WARS Galactic Racer | Unreal Engine 5 | 0.4.0 | No frame over 22 ms after the first loading, with stand-in shaders on |
| Senua's Saga: Hellblade II | Unreal Engine 5 | 0.4.0 | No frame over 20 ms in 4.5 minutes, with stand-in shaders on |

## 🟡 Better, not finished

| Game | Engine | Last played with | What's left |
|---|---|---|---|
| Silent Hill: Townfall | Unreal Engine 5 | 0.4.0 | Small drops when a new area starts up (the game's own code) |
| CONTROL Resonant | Northlight | 0.6.0 | Small hitches from the game's own processor work |

## Other DirectX 12 games

Other DirectX 12 games show up in the Manager by themselves and get a general setup that only
remembers shaders. If a game is missing, add it with **+** and its `.exe`. These games have no
tested setup, so how much it helps varies.

**DirectX 11 games** get the frame rate cap, frame times, benchmarks and the stats panel. The
stutter fixes need DirectX 12.

**Not supported:**
- games with anti-tamper protection that stops foreign DLLs (for example PRAGMATA);
- games with anti-cheat, and online modes that forbid mods.

## Notes per game

### RESIDENT EVIL 4 (Remake)

- While you play, Glidepath remembers the shaders the game uses. When the graphics driver's cache
  is empty (after a driver update, for example), it builds them in the main menu and shows
  "Preparing shaders 62%", then **"Ready to play"**. On the test PC that took about a minute.
- Wait for that message before loading a save. Loading straight away on an empty cache hasn't been
  tested with this version.
- The very first time you play, there is nothing remembered yet, so new shaders can still hitch.
- Works next to the RE4RS upscaler mod.

### S.T.A.L.K.E.R. 2: Heart of Chornobyl

- Fixes a crash or black screen at launch (the game makes extra graphics devices and removes one).
- The bag and the PDA are built during the loading screen, so they open without a stutter.
- On a first launch the frame rate can dip for a moment while shaders are built in the background.

### Black Myth: Wukong

**With empty shader caches** (0.7.8, 4K, ray tracing on, about a minute and a half of play after the
game's own shader screen, which took about 2.5 minutes):
- Play felt smooth. The long frames left came while loading and in the first seconds after it, and
  when opening the equipment and settings screens.
- The test PC also had a list of the game's late shaders, made from its own game files. It isn't part
  of the download, so on your PC an effect can hitch the first time it appears.

Measured on a recorded 3-minute route through Chapter 1, played back the same way each time
(RTX 4090, 1440p, ray tracing on, with the C# fixes below):

| Average | 1% low | 0.1% low | Frames over 16.7 ms | Worst frame |
|---|---|---|---|---|
| about 106.5 fps | 73.6-73.9 fps | 54-56 fps | 9-14 in 3 minutes | 24-30 ms |

What still hitches:
- frames where the game makes hundreds of GPU resources at once as a new area streams in (18-30 ms);
- one frame of 15-25 ms when new ray tracing shaders are built.

**Optional C# fixes** (tick **C# fixes** when you use the setup):
- **GpFix** stops the garbage collections that freeze the game during play, and loads a few assets
  early (first transformation, shrine menu).
- **GpWarm** prepares the game's C# code at the title screen.

Both run on [B1CSharpLoader](https://github.com/czastack/B1CSharpLoader) by chenstack (czastack),
included with credit. Manual steps: [profiles/BlackMythWukong/README.txt](../profiles/BlackMythWukong/README.txt).

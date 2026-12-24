# Supported games

These 16 games have their own setup in Glidepath. In Glidepath Manager, open the game and click
**Install Glidepath**. The tested setup is used by itself; there is nothing to choose.

**How they were tested:** by playing them, on one PC (RTX 4090, Ryzen 9 9950X3D, 96 GB RAM), in
parts of each game, not from start to finish. Other PCs and other parts of a game can behave
differently. "Last played with" is the Glidepath version of the last play test. Four games were
tested with parts on that their setup has off now; their row says so.

| | Meaning |
|---|---|
| ✅ Smooth | No stutter worth mentioning during play. What's left is in the notes. |
| 🟡 Better | Clearly smoother, but some stutters remain. |

## ✅ Smooth

| Game | Engine | Last played with | What to know |
|---|---|---|---|
| [RESIDENT EVIL 4 (Remake)](#resident-evil-4-remake) | RE Engine | 0.8.0 | No stutter with every shader cache emptied, after about a minute in the main menu. Aiming through a sniper scope no longer stutters |
| FINAL FANTASY VII REBIRTH | Unreal Engine 4 | 0.7.8 | Smooth with empty shader caches too. Opening the menu still stutters |
| Stellar Blade | Unreal Engine 4 | 0.7.8 | Opening the menu still stutters (about 0.2 s) |
| High on Life | Unreal Engine 4 | 0.7.8 | Short hitch (about 0.3 s) as the world first appears |
| WILD HEARTS | Katana Engine | 0.7.8 | Fixes a crash at the first frame with RivaTuner running. Loading still has long frames |
| [S.T.A.L.K.E.R. 2: Heart of Chornobyl](#stalker-2-heart-of-chornobyl) | Unreal Engine 5 | 0.7.7 | Menu and loading are heavy on a first launch; play is smooth |
| [The First Berserker: Khazan](#the-first-berserker-khazan) | Unreal Engine 4 | 0.7.5 | The game starts in DirectX 11: switch it to DirectX 12 first |
| Cronos: The New Dawn | Unreal Engine 5 | 0.7.9 | Smooth with empty shader caches too. Loading, and the first seconds after it, still have long frames |
| Alan Wake 2 | Northlight | 0.6.7 | No hitches after the first 30 seconds (loading) |
| [Lies of P](#lies-of-p) | Unreal Engine 4 | 0.8.0 | No stutter after loading, with empty shader caches too. Two parts used in that test are off since then |
| [The Medium](#the-medium) | Unreal Engine 4 | 0.8.0 | Smooth with ray tracing on and empty shader caches. One camera shot still drops the frame rate for a moment |
| CONTROL Resonant | Northlight | 0.8.0 | No frame over 17 ms in a short run (about 100 seconds) after loading |
| STAR WARS Galactic Racer | Unreal Engine 5 | 0.4.0 | No frame over 22 ms after the first loading. Tested with [stand-in shaders](#stand-in-shaders) on; the setup has them off |
| Senua's Saga: Hellblade II | Unreal Engine 5 | 0.4.0 | No frame over 20 ms in 4.5 minutes. Tested with [stand-in shaders](#stand-in-shaders) on; the setup has them off |

## 🟡 Better, some stutters left

| Game | Engine | Last played with | What's left |
|---|---|---|---|
| [Black Myth: Wukong](#black-myth-wukong) | Unreal Engine 5 | 0.8.0 | Small hitches about once a second, and a few longer frames when a new area, a cutscene or a menu starts |
| Silent Hill: Townfall | Unreal Engine 5 | 0.8.0 | Small drops when a new area loads in (the game's own code), and a freeze of 0.2-0.3 seconds about 10 seconds after a level loads (cause not known yet). Tested with [stand-in shaders](#stand-in-shaders) on; the setup has them off |

### Stand-in shaders

With them, the game doesn't wait for a new shader: the thing it draws shows up a moment late instead of
causing a stutter. They are still marked as experimental, so Galactic Racer, Hellblade II and Townfall
have them off, and a new effect can cause a short stutter the first time you see it. To switch them on:
**Show advanced** > **Settings** > **Stand-in shaders (no waiting)**. Switch them off again if things
flicker or stay missing.

## Other DirectX 12 games

Other DirectX 12 games show up in the Manager by themselves. They start with **Essentials**, which only
remembers shaders. If a game still stutters, click **Try stronger fixes** on its page: that uses a
general setup for its engine. If a game is missing, add it with **+** and its `.exe`. These games have
no tested setup, so how much it helps varies.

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
- Works next to the RE4RS upscaler mod. With it, the first looks through a sniper scope took 50 ms; now
  they take 13-18 ms, then 10-12 ms, where a frame normally takes 7.

### The First Berserker: Khazan

- The game starts in DirectX 11, where the stutter fixes don't work. To switch it, start the game once
  and close it. Press Windows+R, paste this line and press Enter:
  `notepad %LOCALAPPDATA%\BBQ\Saved\Config\WindowsNoEditor\GameUserSettings.ini`
  Set `bUseD3D12InGame=True` under `[D3DRHIPreference]` and save.
- Building shaders ahead is off in this setup: it was one of the parts that gave the game frame rate
  bumps at the first load.

### Lies of P

- **Known problem:** on one player's PC the game sometimes stops while a save is loading, right before the
  first picture of the game world ([issue #6](https://github.com/Simon3Sarkis/glidepath/issues/6)). The
  cause isn't known yet. In that player's good launches this is the moment when the game sets up AMD FSR 3
  frame generation; the test of this setup ran without frame generation. If it happens to you too, please
  add the file from **Export report** to that issue.
- In the test, two more parts were on: building shaders from a recipe file (`Ahead`) and memory that has
  to start out empty (`SuballocateZeroed`). They are off since 0.8.1 because of that problem, but that
  player's logs show the same stop with both off, so they aren't the cause. Without them a first launch can
  have a few more short stutters.
- An update keeps the settings a game has. If you had Glidepath in Lies of P before this change, click
  **Use the tested setup** on the game's page to get the new ones.

### The Medium

- Start it as **"The Medium DX12"** in Steam. The game runs in DirectX 11 otherwise, where the stutter
  fixes and ray tracing don't work.
- Played with ray tracing on and every shader cache emptied: in a minute and a half, six frames over
  20 ms, the longest 28.5 ms.
- One camera shot still drops from 115 to 59 fps for 1.5 seconds (a ray tracing pass that takes longer
  on the graphics card there).

### S.T.A.L.K.E.R. 2: Heart of Chornobyl

- Fixes a crash or black screen at launch (the game makes extra graphics devices and removes one).
- The bag and the PDA are built during the loading screen, so they open without a stutter.
- On a first launch the frame rate can dip for a moment while shaders are built in the background.

### Black Myth: Wukong

**Better, but not smooth yet.** Played with 0.8.0, ray tracing on, at about 100 fps (a frame takes
10 ms):
- Small hitches are left: single frames of 14-20 ms, about once a second. Their cause isn't found
  yet.
- A few longer frames (20-40 ms) come when a new area streams in, when a cutscene or the meditation
  sequence starts, at a boss defeat, and when you open the shrine, equipment or settings screens.
- The big freezes from the game's C# memory clean-up are gone during play.

**With empty shader caches:** let the game's own shader screen finish and wait for Glidepath's
**"Ready to play"** message. The late shaders are now built during that screen, not in the first
minute of play. The test PC also had a list of those shaders, made from its own game files. It isn't
part of the download, so on your PC an effect can hitch the first time it appears.

Measured with an earlier version (0.7.0) on a recorded 3-minute route through Chapter 1, played back
the same way each time (RTX 4090, 1440p, ray tracing on, with the C# fixes below):

| Average | 1% low | 0.1% low | Frames over 16.7 ms | Worst frame |
|---|---|---|---|---|
| about 106.5 fps | 73.6-73.9 fps | 54-56 fps | 9-14 in 3 minutes | 24-30 ms |

**Optional C# fixes.** They belong to the setup, and the app asks about them when you install. You can
also add them later: tick **C# fixes** under **Show advanced** > **Settings** > **Setup** and click
**Use this setup**.
- **GpFix** stops the garbage collections that freeze the game during play, and loads a few assets
  early (first transformation, shrine menu).
- **GpWarm** prepares the game's C# code at the title screen.

The setup also gives the game's C# memory more room, so its big clean-ups come far less often.

GpFix and GpWarm run on [B1CSharpLoader](https://github.com/czastack/B1CSharpLoader) by chenstack
(czastack), included with credit. Manual steps: [profiles/BlackMythWukong/README.txt](../profiles/BlackMythWukong/README.txt).

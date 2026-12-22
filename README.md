<p align="center"><img src="launcher/Assets/glidepath-256.png" width="128" alt="Glidepath icon"></p>

# Glidepath

**Based on [Ishimura Patch](https://github.com/lukeman3000/ishimura-patch) by lukeman3000.**
This is a separate fork, not Ishimura Patch and not an official version of it.

Glidepath reduces **stutter in DirectX 12 PC games**. It comes with a Windows app that finds your
games and sets everything up.

**[Download the latest version](https://github.com/Simon3Sarkis/glidepath/releases/latest)** ·
[What's new](https://github.com/Simon3Sarkis/glidepath/releases) ·
[Supported games](docs/SUPPORTED_GAMES.md) · [Install](#install) · [Guides](#guides)

It works on the two kinds of stutter most games have:

- **Shader stutter**: a hitch the first time something new appears, while its shader is built.
- **Traversal stutter**: hitches while you move through the world, when the game asks for a lot of
  new graphics memory at once.

## Supported games

**16 games** have their own tested setup.

**✅ Smooth (14):** RESIDENT EVIL 4 (Remake) · FINAL FANTASY VII REBIRTH · Stellar Blade ·
High on Life · WILD HEARTS · S.T.A.L.K.E.R. 2: Heart of Chornobyl · The First Berserker: Khazan ·
Cronos: The New Dawn · Alan Wake 2 · Lies of P · The Medium · CONTROL Resonant ·
STAR WARS Galactic Racer · Senua's Saga: Hellblade II

**🟡 Better, some stutters left (2):** Black Myth: Wukong · Silent Hill: Townfall

➡️ **[Test notes for each game](docs/SUPPORTED_GAMES.md)**: how it was tested, what still stutters,
and what to know before you play.

Other DirectX 12 games get a general setup. DirectX 11 games get the frame rate tools only, not the
stutter fixes.

## Install

1. Download `Glidepath-<version>.zip` from
   [Releases](https://github.com/Simon3Sarkis/glidepath/releases/latest) and unzip it anywhere.
   Keep the files together.
2. Run `GlidepathManager.exe`. You don't need to install .NET.
3. Pick a game and click **Install Glidepath**, then start the game as usual.

Each game starts with its tested setup; a game without one starts with shader caching only. Later
versions install themselves from inside the app.

**To remove it**, open the game's **⋯** menu and click **Uninstall Glidepath**. Only Glidepath's own
files are removed. **Clear everything** in the same menu also deletes the shaders it remembered.

<details>
<summary>Install without the Manager</summary>

1. Copy `glidepath.dll` next to the game's `.exe` and rename it `winmm.dll`. For Galactic Racer and
   Stellar Blade use `version.dll`, and for WILD HEARTS `dxgi.dll`.
2. Copy the game's settings file from `profiles/<Game>/` to the same folder and rename it
   `glidepath.ini`. No file for your game? Use `profiles/Essentials.ini`.

</details>

> Glidepath doesn't change the game's program or data files. It loads next to the game as a DLL. Some
> Unreal Engine setups add lines to the game's `Engine.ini`; uninstalling takes them out again.
>
> Don't use it in games with anti-cheat or in online modes that forbid mods.

## What it does

| | |
|---|---|
| **Remembers shaders** | Shaders the game builds are saved on your PC and built again in the background at the next launch |
| **Sets graphics memory aside** | Small memory requests come from blocks made ahead of time, not from slow calls in the middle of a frame |
| **Smooths world loading** | Unreal Engine settings that spread loading and clean-up over many frames |
| **Steadies frame pacing** | A finer timer, and an optional frame rate cap just under your screen's refresh rate |
| **Shows why it stuttered** | Every stutter is listed with its likely cause and, where there is one, the setting that helps |
| **Measures** | In-game stats panel, timed benchmarks and before/after comparisons |
| **Protects you from crashes** | After two crashed launches in a row, the optional parts are switched off and tested one by one |

In-game keys: **F7** benchmark · **F8** mark a stutter · **F10** stats panel (when it's on).

## Guides

| Page | What's in it |
|---|---|
| [Supported games](docs/SUPPORTED_GAMES.md) | Test results and notes per game |
| [Glidepath Manager](docs/MANAGER.md) | Everything the app can do, and sharing setups |
| [How it works](docs/HOW_IT_WORKS.md) | Each fix explained, with its setting |
| [Building](docs/BUILDING.md) | Build it from source |
| [Release notes](https://github.com/Simon3Sarkis/glidepath/releases) | What's new and what's fixed in each version |
| [Changes from Ishimura Patch](docs/CHANGES.md) | The technical list of what was added, by version |

**Something wrong?** [Open an issue](https://github.com/Simon3Sarkis/glidepath/issues) and attach
the zip from **Export report** in the Manager. Your Windows user name is taken out of it.

## License and credits

Free for non-commercial use, under [Ishimura Patch's license](LICENSE), included unchanged.
Unofficial fan-made tool, not affiliated with or endorsed by any game's publisher, developer or
engine maker.

- **[Ishimura Patch](https://github.com/lukeman3000/ishimura-patch)** by lukeman3000: the memory,
  logging and crash report code this is built on.
- **MinHook** by Tsuda Kageyu (`third_party/minhook`, its own license).
- **[B1CSharpLoader](https://github.com/czastack/B1CSharpLoader)** by chenstack (czastack): runs the
  Black Myth: Wukong C# fixes. Included unchanged with Harmony, Mono.Cecil and SharpDX (MIT, notices
  in `profiles/BlackMythWukong`).
- **[WukongTweak](https://github.com/Lyall/WukongTweak)** by Lyall (MIT): the byte pattern and object
  layout used to find Unreal's console variables. Reimplemented, no code copied.
- **Silent Hill 2 Stuttering Fix** by xNestya and other community Unreal Engine research: informed the
  engine settings. Behaviour observed from its logs only, no code used.

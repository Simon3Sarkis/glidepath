<p align="center"><img src="launcher/Assets/glidepath-256.png" width="128" alt="Glidepath icon"></p>

# Glidepath

**Based on [Ishimura Patch](https://github.com/lukeman3000/ishimura-patch) by lukeman3000.**
This is a separate fork, not Ishimura Patch and not an official version of it.

Glidepath reduces **stutter in DirectX 12 PC games**. It comes with a Windows app that finds your
games and sets everything up.

**[Download the latest version](https://github.com/Simon3Sarkis/glidepath/releases/latest)** ·
[What's new](https://github.com/Simon3Sarkis/glidepath/releases) ·
[Supported games](docs/SUPPORTED_GAMES.md) · [Install](#install) ·
[Antivirus](#my-antivirus-says-its-a-virus) · [Guides](#guides)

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

Other DirectX 12 games start with shader caching, and the app has a general setup for when that isn't
enough. DirectX 11 games get the frame rate tools only, not the stutter fixes.

## Install

1. Download `Glidepath-<version>.zip` from
   [Releases](https://github.com/Simon3Sarkis/glidepath/releases/latest) and unzip it anywhere.
   Keep the files together.
2. Run `GlidepathManager.exe`. You don't need to install .NET.
3. Pick a game and click **Install Glidepath**, then start the game as usual.

A game from the list above uses its tested setup by itself; any other game starts with shader caching
only. The app tells you when there is a new version, and **Update now** installs it.

**To remove it**, open the game's **⋯** menu and click **Uninstall Glidepath**. Only Glidepath's own
files are removed. The shaders it remembered and your benchmark runs stay, in case you install it again.
To remove those too, click **Show advanced**, then **Clear everything** in the same menu, and
**Uninstall Glidepath** after that.

<details>
<summary>Install without the Manager</summary>

1. Find the folder with the game's real `.exe`. In Unreal Engine games that is
   `<Game>\Binaries\Win64` inside the game's folder (Stellar Blade: `SB\Binaries\Win64`), not the
   small `.exe` at the top.
2. Copy `dll\glidepath.dll` into that folder and rename it `winmm.dll`. For Galactic Racer and
   Stellar Blade use `version.dll`, and for WILD HEARTS `dxgi.dll`.
3. Copy the game's settings file from `profiles/<Game>/` to the same folder and rename it
   `glidepath.ini`. No file for your game? Use `profiles/Essentials.ini`.
4. Two games also have a recipe file. Copy it to the same folder and rename it:
   - Stellar Blade: `stellar-blade.recipes.bin` becomes `glidepath_recipes.bin`
   - Cronos: `cronos.rtrecipe.bin` becomes `glidepath_rtrecipe.bin`

The setups were made on a 24 GB graphics card, and the Manager lowers their memory limits for cards
with 16 GB or less. By hand, set `PrewarmBlocks = 2` in `glidepath.ini` on such a card: change that line
if it is there, or add it under `[Fix]`.

If another mod in that folder is called `d3d12.dll`, set `LoadD3D12Early = 0` under `[Advanced]` the same
way. Otherwise the game may not start.

To remove it by hand, write `[Glidepath]` and `Enabled = 0` as the first two lines of `glidepath.ini` and
start the game once. That takes Glidepath's lines out of the game's `Engine.ini`. Then delete the DLL and
everything in that folder whose name starts with `glidepath`.

</details>

> Glidepath doesn't change the game's program or data files. It loads next to the game as a DLL. Some
> Unreal Engine setups add lines to the game's `Engine.ini`; uninstalling takes them out again.
>
> Don't use it in games with anti-cheat or in online modes that forbid mods.

## My antivirus says it's a virus

Some antivirus programs, Windows Defender among them, sometimes flag Glidepath. The names they show
(`Contebrew.A!ml`, `DLLhijack`, `MalwareX-gen`, `Ulise` and others) are automatic guesses.

**Why they guess that:** Glidepath has to load under the name of a Windows file (`winmm.dll`,
`version.dll` or `dxgi.dll`) and change what DirectX 12 does inside the game. Malware does such things
too. And Glidepath has no digital signature, because those cost money.

**What you can do:**

- **Check the download.** The [release page](https://github.com/Simon3Sarkis/glidepath/releases/latest)
  shows a SHA-256 for each file. `Get-FileHash Glidepath-<version>.zip` in PowerShell must give the
  same one (capital or small letters don't matter).
- **Look at the code.** All of it is here, and you can [build Glidepath yourself](docs/BUILDING.md).
- **If you trust it**, restore the file and allow it in your antivirus. In Windows Security that is
  under **Virus & threat protection > Protection history**.

If an antivirus takes Glidepath's file out of a game, the Manager says so on that game's page.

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
| [Settings](glidepath.default.ini) | What the settings in `glidepath.ini` do, each with its built-in value |
| [Building](docs/BUILDING.md) | Build it from source |
| [Release notes](https://github.com/Simon3Sarkis/glidepath/releases) | What's new and what's fixed in each version |
| [Changes from Ishimura Patch](docs/CHANGES.md) | The technical list of what was added, by version |

**Something wrong?** [Open an issue](https://github.com/Simon3Sarkis/glidepath/issues) and attach
the zip from the Manager: the game's **⋯** menu > **Export report**. Your Windows user name is taken
out of it.

## License and credits

Free for non-commercial use, under [Ishimura Patch's license](LICENSE), included unchanged.
Unofficial fan-made tool, not affiliated with or endorsed by any game's publisher, developer or
engine maker.

- **[Ishimura Patch](https://github.com/lukeman3000/ishimura-patch)** by lukeman3000: the memory,
  logging and crash report code this is built on.
- **MinHook** by Tsuda Kageyu, inside the DLL, and Microsoft's **.NET**, inside the app: their license
  texts are in [THIRD-PARTY-NOTICES.txt](THIRD-PARTY-NOTICES.txt).
- **[B1CSharpLoader](https://github.com/czastack/B1CSharpLoader)** by chenstack (czastack): runs the
  Black Myth: Wukong C# fixes. Its programs are included unchanged, with Harmony, Mono.Cecil and
  SharpDX (MIT, notices in `profiles/BlackMythWukong`).
- **[WukongTweak](https://github.com/Lyall/WukongTweak)** by Lyall (MIT): the byte pattern and object
  layout used to find Unreal's console variables. Reimplemented, no code copied.
- **Silent Hill 2 Stuttering Fix** by xNestya and other community Unreal Engine research: informed the
  engine settings. Behaviour observed from its logs only, no code used.

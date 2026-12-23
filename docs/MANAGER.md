# Glidepath Manager

[← Back to the README](../README.md)

The Windows app that comes with Glidepath. It finds your games, installs Glidepath in them, and shows
what happened while you played.

- [Games and setups](#games-and-setups)
- [Find out why a game stutters](#find-out-why-a-game-stutters)
- [Make it smoother](#make-it-smoother)
- [Measure](#measure)
- [Safety and updates](#safety-and-updates)
- [Share setups (game packs)](#share-setups-game-packs)

## Games and setups

- Finds every installed game (Steam, Epic, GOG, Ubisoft, EA, Battle.net, Rockstar, Xbox,
  common game folders and folders you add), works out which ones run in DirectX 12, and
  shows them with their cover art.
- Warns before installing into a game that isn't DirectX 11 or 12 or uses anti-cheat.
- Installs, updates and uninstalls Glidepath in each game with one click.
- A game's page opens on **Overview**: switch Glidepath on or off for that game, see whether its
  shaders are ready, whether the memory use fits your graphics card, and how the last session
  went. That's all a normal install needs. **Show advanced** adds the other tabs (Settings,
  Sessions, Shaders, Game info) and more entries in the ⋯ menu, and the app remembers it.
- **Setup** for each game (Settings tab): **Tested setup (recommended)** is the default. A game
  without a tested setup starts with **Essentials (recommended)** (shader caching only); the button
  **Try stronger fixes** on its Overview switches it to a general setup for its engine. Shared packs
  are listed here too. If a game has a tested setup but uses other settings, **Use the tested setup**
  on its Overview puts the tested ones in; the old ones are kept.
- **Clear everything** (⋯ menu, with **Show advanced** on) deletes every file Glidepath made for a
  game (settings, remembered shaders, recipes, logs, pack add-ons) and takes its lines out of the
  game's Engine.ini. Only the DLL stays, switched off; the switch on the Overview brings the game's
  own setup back. **Uninstall Glidepath** takes the DLL out too.
- Shows the settings in plain words, each with a **(!)** button that explains what it does,
  its default, and when a change takes effect. The ones hardly anyone needs are folded away
  under **Fine-tuning**. The rest are only in `glidepath.ini`;
  [glidepath.default.ini](../glidepath.default.ini) explains most of them.

Covers come from Steam automatically. A free [SteamGridDB](https://www.steamgriddb.com) API key (App
settings) is optional and adds community artwork. The app comes in 9 languages.

## Find out why a game stutters

These are on the game's **Sessions** tab (click **Show advanced** to see the tabs):

- What happened in your last session: average frame rate, 1% and 0.1% lows, worst
  frame, a frame-time graph, each stutter and its likely cause.
- **Why it stuttered**: sorts every stutter of the last session by its cause (loading,
  shaders being built, graphics memory requests, video memory running out, waits on the
  driver or Windows, or the game's own code) and says for each whether Glidepath can fix
  it, with a button for the setting that would help. It also spots **uneven frame
  pacing** (frames that take quite different times one after another) and suggests a
  frame rate limit at the rate the game holds 95% of the time, and sums up what the
  **hitch recorder** saw (what the frame thread waited on, what kept the other threads busy).

To find a cause that isn't named yet:

- **Diagnose stutters** (Settings tab, under **For troubleshooting**): play normally, and
  Glidepath names the cause of each stutter as it happens. Turn it off again once you have
  your answer.
- **Stutter test** (⋯ menu, with **Show advanced** on): shows the worst case, a first launch. It
  deletes this game's shader caches, records every stutter and starts the game. Play for 5 to 10
  minutes, close the game and look at the Sessions tab. **End the stutter test** turns the detailed
  recording off again.
- **PC check** (at the top of the app): reads the Windows and driver settings that matter for
  stutter (GPU scheduling, Game Mode, background recording, the driver's shader cache, page file,
  memory), whether your games sit on a hard drive or an SSD, which graphics chip games
  use on laptops with two, and how much video memory other programs already hold, and
  explains each one. It only reads; the buttons open the Windows page.

## Make it smoother

- **Fits your graphics card**: the tested setups were made on a 24 GB card. On a card with 16 GB
  or less, installing Glidepath, a pack or another ready-made setup also lowers how much video
  memory Glidepath sets aside, so the game keeps it. Settings you changed yourself before
  installing stay, and updating a game changes no settings.
- **Tune for my PC** (Settings tab, one click): sets the game's Glidepath settings for this PC
  (video memory, memory, processor) and for how the last session went, shows every change with
  its reason, and can undo it. In a game with a tested setup it lowers memory limits that are
  too high for this PC, and only suggests other changes to the memory settings. After your next
  session it compares it with the last one before the tuning (lows, stutters per minute) and
  says whether the game got smoother, with **Undo the tuning** right there.
- **Auto-tune** (Sessions tab, under **Benchmarks**): one run with your settings as they are,
  then the Manager changes one setting per run (only ones that make sense for the game and the
  PC) and keeps it when the 1% low rises at least 3% without the 0.1% low or the average dropping
  beyond run-to-run noise. Stop at any point and keep what helped, or undo all of it.
- **Streaming and memory clean-up** (Settings tab) for Unreal Engine games: engine settings
  that spread world loading and memory clean-up over many frames, with two ready-made sets:
  **Any PC** (no extra memory, safe everywhere) and **High-end PC** (adds bigger memory pools;
  the setup Glidepath is tuned with, offered when the PC has 12 GB of video memory and
  32 GB of RAM or more). You can also edit the lines yourself.
- **Shader recipe** (Shaders tab): **Save a recipe to share** turns the shaders you've recorded
  by playing into a recipe file that holds no shader code, so you can share it with other
  players of the same game version; **Use a recipe file** puts one in place for a game.
- Notices a **graphics driver update** and offers to prepare the shaders of every game that
  needs it, in one go (**Shader cache** at the top of the app).

## Measure

- **In-game stats panel** (Settings tab, off by default; F10 shows and hides it): GPU
  load, temperature and power, video memory, CPU, RAM, frame rate, 1% and 0.1% lows, a
  frame-time graph, Glidepath's memory pool, shaders built while playing and the last
  stutter with its cause. Glidepath draws it itself, so it works where RivaTuner's
  overlay doesn't, and next to it when both are on.
- **Benchmarks**: press **F7** in the game to record a timed run (60 s by default, with a
  chime at the start and the end). The **Benchmarks** part of the Sessions tab puts up to three
  runs side by side in one chart (average, 1% low and 0.1% low per run, with the change against
  run 1), the numbers, and the settings that differed between them.
- **Compare (A/B test)** (Sessions tab): play the same part twice with one setting
  changed and see which ran smoother and which settings differed. Or compare the
  traversal fix on and off inside one session: for that, choose a key first
  (Settings tab, **Key to switch the fix on and off**) and press it while you play.

## Safety and updates

- **Safe mode**: after two crashed launches in a row, the game's page says so and the game
  starts with Glidepath's optional and experimental parts off. After a launch of 2 minutes
  or more without a crash, it turns them back on one launch at a time and names the part
  the game crashes with; keep that part off with one click. If the game still crashes with
  everything optional off, Glidepath stays out of it, which shows whether the crashes are
  Glidepath's at all.
- Updates itself: when a new release is out, a bar at the top offers **Update now**, then
  **Update games** lets you pick which games get the new version. Their settings are kept. It also puts
  Glidepath back into the games an antivirus took it out of.
- **Keep this Glidepath version** (a game's ⋯ menu; **Keep this version** when you right-click its
  cover) locks a game that runs well: "Update games" lists it but leaves it unticked, and updating it
  by itself asks first.
- **Go back to the previous version** (⋯ menu) returns a game to the version and settings it had
  before its last update, and locks it.
- If an antivirus takes Glidepath's file out of a game, the game's page says so and how to put it back.
- **Export report** (⋯ menu, or the Sessions tab): a zip with the logs, settings and last session for
  a bug report, with your Windows user name taken out.

## Share setups (game packs)

Every game with a ready-made profile comes with a **game pack**: the setup it was tested
with, the results it gave and the PC it was tested on. **Install Glidepath** uses it by itself.
To change it later, open the game, click **Show advanced**, and go to the **Setup** card on the
**Settings** tab (the tested pack is listed as **Tested setup (recommended)**; the last two of
these are in the card's own ⋯ menu):

- **Use this setup**: puts in the tested settings (yours are kept as
  `glidepath.ini.before-pack`; **Put my old settings back** in the ⋯ menu restores them), the
  shader recipe when the game has one, and optional fixes made for that game (Black Myth: Wukong's
  C# fixes). After that, change anything you like: the pack is only a starting point.
- **Share my setup**: saves your own setup as a `.gppack` file, with a shader recipe made
  from your play, the lists your fixes learned, your latest benchmark or play-session
  results and your PC's parts (each optional). Testing-only options and folder names from
  your PC are left out.
- **Import a pack**: loads a `.gppack` someone shared. It is checked first: it must be for
  this game, and it may only hold settings, a shader recipe and text lists, never DLLs or
  programs (optional fixes always come from the files that ship with Glidepath).

A pack tested on a faster PC gives the same smoothness on yours, not the same frame rate.
In the repository each game's pack is a folder in `profiles/` (`pack.json`, its settings,
its recipe and any extra files); a `.gppack` is a zip of the same thing.

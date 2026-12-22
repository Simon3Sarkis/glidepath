namespace GlidepathManager.Models;

public enum SettingKind { Toggle, Choice, Number, Text }

public record SettingOption(string Value, string Label)
{
    /// <summary>The label in the app's language (combo boxes show this).</summary>
    public string Shown => Loc.T(Label);
}

/// <summary>
/// One glidepath.ini setting as the app shows it: a plain title, a one-line hint that is always visible,
/// and the longer explanation behind the (!) button. Section/key/default match what the DLL reads
/// (glidepath.cpp ReadKeys / pso.cpp), so a missing key shows the value the DLL would use.
/// GLIDEPATH 0.7.2: Essential = highlighted as a key setting; Advanced = listed under "Fine-tuning"
/// (always shown now, there is no Advanced switch any more).
/// </summary>
public record SettingDef(
    string Group,
    string Section,
    string Key,
    string Label,
    string Info,
    SettingKind Kind,
    string Default,
    bool Advanced = false,
    bool Experimental = false,
    bool LiveReload = false,
    SettingOption[]? Options = null,
    int Min = 0,
    int Max = int.MaxValue,
    string Unit = "",
    string Hint = "",
    bool Essential = false,
    int MinOn = 0);   // the smallest value that isn't 0 (0 = off or automatic); the DLL doesn't use anything between

public record SettingGroup(string Id, string Title, string Glyph, string Summary);

public static class SettingCatalog
{
    public const string GMemory = "memory";
    public const string GShaders = "shaders";
    public const string GPerf = "perf";
    public const string GTrouble = "trouble";
    public const string GOverlay = "overlay";

    public static readonly SettingGroup[] Groups =
    {
        new(GMemory, "Stutter while moving around", "\uE7F4",
            "Hitches while you walk, drive or fly into new areas. Usually the biggest source of stutter in big open games."),
        new(GShaders, "Stutter when something new appears", "\uE81E",
            "Hitches the first time you see a new effect, enemy or area, while the game builds the graphics code for it (shaders)."),
        new(GPerf, "Smoothness, frame rate and compatibility", "\uE9F5",
            "Frame rate limit, even frame pacing, CPU cores, NVIDIA Reflex, and getting along with other mods."),
        new(GOverlay, "In-game stats panel and benchmarks", "\uE9D2",
            "A small panel in the game with frame rate, lows, GPU and CPU load and the last stutter, plus a key for timed benchmark runs."),
        new(GTrouble, "For troubleshooting", "\uE9D9",
            "What Glidepath writes to its log file, crash reports, and the keys that help find the cause of a stutter. The defaults are right for almost everyone."),
    };

    static readonly SettingOption[] Keys =
    {
        new("", "Off"), new("F1", "F1"), new("F2", "F2"), new("F3", "F3"), new("F4", "F4"), new("F5", "F5"),
        new("F6", "F6"), new("F7", "F7"), new("F8", "F8"), new("F9", "F9"), new("F10", "F10"), new("F11", "F11"),
        new("F12", "F12"), new("Pause", "Pause"), new("ScrollLock", "Scroll Lock"), new("Insert", "Insert"),
        new("Home", "Home"), new("End", "End"),
    };

    public static readonly SettingDef[] All =
    {
        // ---------------- Stutter while moving around (GPU memory) ----------------
        new(GMemory, "Fix", "Suballocate", "Fix stutter while moving around",
            "The main fix. Games stutter while you move through the world because they ask Windows for new " +
            "graphics memory one piece at a time, and each request can take several milliseconds.\n\n" +
            "With this on, Glidepath reserves a few large blocks of graphics memory up front and hands out " +
            "pieces of them instantly.\n\nYou can also switch it on and off while playing with the in-game key below.",
            SettingKind.Toggle, "0", LiveReload: true, Essential: true,
            Hint: "Keep this on. It removes most hitches when new areas load in."),
        new(GMemory, "Fix", "ToggleKey", "Key to switch the fix on and off",
            "Press this key while playing to switch the fix above on or off. A rising chime means on, " +
            "a falling chime means off. Handy for feeling the difference yourself.",
            SettingKind.Choice, "", Options: Keys, LiveReload: true,
            Hint: "Lets you compare with and without the fix while playing."),
        new(GMemory, "Fix", "SuballocateZeroed", "Also cover memory that must start empty",
            "Some memory has to start out blank (all zeros). Normally that is left to Windows, which is slow. " +
            "With this on, it gets its own pool of fresh, already-blank memory.\n\nRecommended for most games.",
            SettingKind.Toggle, "0",
            Hint: "Removes more of the same hitches. Recommended for most games."),
        new(GMemory, "Fix", "ZeroedGpuWrittenTextures", "Also cover empty images the graphics card draws into",
            "Extends the option above to textures the graphics card writes to itself. They come from fresh " +
            "memory, so nothing left over from earlier can show up in them.",
            SettingKind.Toggle, "0",
            Hint: "Goes with the option above. Safe in most games."),
        new(GMemory, "Fix", "SuballocateRenderTargets", "Also cover full-screen images",
            "Games sometimes re-create all their screen-sized buffers at once: when you open the pause menu, " +
            "change resolution, or enter a new area. That can cost 50-150 ms in one frame.\n\n" +
            "With this on, those buffers come from the pool too, and Glidepath prepares each one before the game " +
            "uses it.\n\nTurn it off if you see flicker, black areas or garbage on screen.",
            SettingKind.Choice, "0",
            Options: new[] { new SettingOption("0", "Off"), new SettingOption("1", "On"), new SettingOption("2", "On, cleared first") },
            Hint: "Fixes the hitch when opening menus or entering areas. Turn off if you see flicker or black areas."),
        new(GMemory, "Fix", "SuballocateNotResident", "Also cover memory the game loads later",
            "Some engines (such as Remedy's Northlight in Control and Alan Wake 2) create almost every resource " +
            "with the not-resident flag (0x800) and page it in later.\n\n" +
            "With this on, those requests come from Glidepath's already-resident blocks and their residency calls " +
            "are skipped, cutting streaming hitches. Turn it off if the game runs short of video memory.",
            SettingKind.Toggle, "0",
            Hint: "Mainly for Control and Alan Wake 2. Turn off if the game runs out of video memory."),
        new(GMemory, "Fix", "CacheDisplayModes", "Remember the screen's modes",
            "Some games (Black Myth: Wukong) ask Windows for every display mode of the screen while you play, " +
            "which can hold a frame up for up to a few hundred milliseconds.\n\n" +
            "With this on, Glidepath reads the mode lists once in the background and answers from memory; when a " +
            "screen is plugged in or its mode changes, it reads them again. 'Measure only' just counts those calls " +
            "and their time in the log (DISPLAY lines). Read at launch.",
            SettingKind.Choice, "0",
            Options: new[] { new SettingOption("0", "Off"), new SettingOption("1", "On"), new SettingOption("2", "Measure only") },
            Hint: "Fixes rare long freezes in games that keep asking about the screen (such as Black Myth: Wukong)."),
        new(GMemory, "Fix", "CacheDeviceNames", "Remember controller and device names",
            "When a game refreshes its list of controllers, the Steam overlay asks every connected device (controllers, " +
            "keyboards, mice, headsets) for its name on the game's main thread. Each device takes a few milliseconds " +
            "to answer, so with many devices this holds a frame up for 80 ms or more (Black Myth: Wukong).\n\n" +
            "With this on, Glidepath remembers each device's name the first time it is asked and answers from " +
            "memory after that. A device plugged in later is asked once, like before. Read at launch.",
            SettingKind.Toggle, "0",
            Hint: "Fixes hitches when many controllers, mice or headsets are plugged in."),
        new(GMemory, "Fix", "RaiseCopyQueue", "Load textures faster",
            "Gives the game's texture-upload work high priority on the graphics card, so new areas finish " +
            "loading their textures sooner.",
            SettingKind.Toggle, "0",
            Hint: "Blurry textures sharpen sooner after you arrive somewhere new."),
        new(GMemory, "Fix", "RenderTargetsNotZeroed", "Skip clearing new full-screen images",
            "Screen buffers that stay outside the pool are normally cleared by Windows when they are made, which " +
            "takes time. The game draws over them anyway, so the clearing can usually be skipped.\n\n" +
            "Only matters when 'Also cover full-screen images' is off.",
            SettingKind.Toggle, "0", Advanced: true,
            Hint: "Only matters when 'Also cover full-screen images' is off."),
        new(GMemory, "Advanced", "RaiseDirectQueue", "High priority for the game's main drawing",
            "Raises the priority of the game's main graphics work on the card. Rarely helps; leave off unless " +
            "testing.",
            SettingKind.Toggle, "0", Advanced: true,
            Hint: "Rarely helps. Leave off unless testing."),
        new(GMemory, "Advanced", "SuballocateGpuWrittenTextures", "Also cover every image the graphics card draws into",
            "Pools all textures the graphics card writes to, not only the cleared ones. Some games show corrupted " +
            "lighting or shadows with this on. Test before keeping it.",
            SettingKind.Toggle, "0", Advanced: true, Experimental: true,
            Hint: "Can cause wrong lighting or shadows in some games. Test before keeping it."),
        new(GMemory, "Fix", "BlockMB", "Block size",
            "How big each reserved block of graphics memory is. Bigger blocks fit bigger requests (needed for " +
            "screen buffers) but hold more memory.\n\nUse 256 MB when 'Also cover full-screen images' is on.",
            SettingKind.Choice, "128", Advanced: true,
            Options: new[] { new SettingOption("64", "64 MB"), new SettingOption("128", "128 MB"), new SettingOption("256", "256 MB") },
            Hint: "Use 256 MB when 'Also cover full-screen images' is on."),
        new(GMemory, "Fix", "PrewarmBlocks", "Blocks made at startup",
            "How many blocks are reserved as soon as the game starts, so the first areas don't wait for them. " +
            "More blocks are added automatically as needed.",
            SettingKind.Number, "4", Advanced: true, Min: 0, Max: 16, Unit: "blocks",
            Hint: "More are added by themselves when needed."),
        new(GMemory, "Fix", "MaxPoolMB", "Most video memory to reserve",
            "The most graphics memory the pool may hold. 0 = automatic: 30% of what Windows gives the game (40% from " +
            "12 GB, 50% from 18 GB; at least 512 MB on cards under 6 GB), and it never grows once the card is 90% full.\n\nOnly set a number if the game runs out of video memory.",
            SettingKind.Number, "0", Advanced: true, Min: 0, Max: 16384, MinOn: 256, Unit: "MB (0 = automatic)",
            Hint: "0 picks a safe amount for your card. Only change it if the game runs out of video memory."),
        new(GMemory, "Fix", "MaxResourceKB", "Largest piece handed out",
            "Requests bigger than this go to Windows as normal. Raise it to 131072 (128 MB) when pooling screen " +
            "buffers, which can be large at 4K.",
            SettingKind.Number, "16384", Advanced: true, Min: 64, Max: 262144, Unit: "KB",
            Hint: "Raise to 131072 when 'Also cover full-screen images' is on at 4K."),
        new(GMemory, "Fix", "HostBlockMB", "Upload block size",
            "Block size for the memory the game uses to send data to the graphics card.",
            SettingKind.Number, "32", Advanced: true, Min: 4, Max: 64, Unit: "MB",
            Hint: "Memory used to send data to the graphics card."),
        new(GMemory, "Fix", "MaxHostPoolMB", "Most upload memory",
            "The most system memory the upload pool may hold.",
            SettingKind.Number, "512", Advanced: true, Min: 16, Max: 2048, Unit: "MB",
            Hint: "The most RAM the upload blocks may use."),

        // ---------------- Stutter when something new appears (shaders) ----------------
        new(GShaders, "Shaders", "Record", "Remember shaders",
            "Saves every shader the game builds on your PC to glidepath_pipelines.bin, next to the game. " +
            "The next time you play, they can be prepared before you need them.\n\nThe file holds the game's own " +
            "shaders, so it stays on your PC.",
            SettingKind.Toggle, "1", Essential: true,
            Hint: "Keep this on. Your next play sessions get smoother the more you play."),
        new(GShaders, "Shaders", "Preload", "Prepare remembered shaders at startup",
            "When the game starts, builds every remembered shader in the background, so scene changes and new " +
            "effects don't stutter. From the second play session on, most shader stutter is gone.",
            SettingKind.Toggle, "1", Essential: true,
            Hint: "Keep this on. Uses the remembered shaders to stop the same stutter coming back."),
        new(GShaders, "Shaders", "Async", "Stand-in shaders (no waiting)",
            "When the game needs a shader that isn't ready, it gets a stand-in right away and the real one builds " +
            "in the background. Instead of a stutter, something may appear a few frames late the first time.\n\n" +
            "Turn it off if you see flicker or objects missing for more than a moment.",
            SettingKind.Toggle, "0", Experimental: true, Essential: true,
            Hint: "Turns first-time stutters into a short pop-in. Turn off if things flicker or stay missing."),
        new(GShaders, "Shaders", "Hold", "Keep prepared shaders ready",
            "Keeps prepared shaders in memory and hands them straight back when the game asks. Costs some RAM " +
            "(around 1-1.5 GB in big games).",
            SettingKind.Toggle, "1",
            Hint: "Uses some RAM (about 1-1.5 GB in big games) to answer the game instantly."),
        new(GShaders, "Shaders", "Ahead", "Build shaders before the game needs them",
            "Uses a recipe file (glidepath_recipes.bin) that lists the shaders a game is known to use. While a level " +
            "loads, Glidepath finds them in the game's memory and builds them early, so even a first play session " +
            "is smooth.\n\nOnly works for games that ship a recipe file, and only with the game version it was made for.",
            SettingKind.Toggle, "0",
            Hint: "Smooth from the very first session, for games that come with a recipe file."),
        new(GShaders, "Shaders", "AheadCompute", "Also build effect shaders early",
            "Builds compute shaders (used for lighting, particles and post effects) as soon as they appear in memory, " +
            "even if no recipe file lists them. With 'Stand-in shaders' on, it also learns the game's compute layouts " +
            "automatically at runtime without needing a recipe file.",
            SettingKind.Toggle, "1",
            Hint: "Covers lighting, particle and post-processing effects too."),
        new(GShaders, "Shaders", "AsyncCompute", "Stand-ins for effect shaders",
            "Also uses stand-ins for compute shaders. An effect can be skipped for a moment instead (a brief flash " +
            "or a frame of wrong lighting). In some games this caused lasting glitches or GPU hangs.",
            SettingKind.Toggle, "0", Advanced: true, Experimental: true,
            Hint: "Can cause flashes, wrong lighting or freezes in some games. Test before keeping it."),
        new(GShaders, "Shaders", "AsyncComputeGuard", "Protect effect stand-ins",
            "While an effect shader builds, holds back drawing that depends on it. Keep on whenever 'Stand-ins for " +
            "effect shaders' is on.",
            SettingKind.Toggle, "1", Advanced: true,
            Hint: "Keep on whenever 'Stand-ins for effect shaders' is on."),
        new(GShaders, "Shaders", "AsyncWithD3D12Mod", "Allow stand-ins next to d3d12.dll mods",
            "Stand-ins switch themselves off when another mod installed as d3d12.dll (such as an upscaler or frame " +
            "generation mod) is running, because they crashed together in testing. Turn this on only to test.",
            SettingKind.Toggle, "0", Advanced: true, Experimental: true,
            Hint: "Crashed together in testing. Only for testing."),
        new(GShaders, "Shaders", "PreloadThreads", "CPU threads for preparing shaders",
            "How many CPU threads prepare remembered shaders at startup. 0 = automatic (4, or fewer on a CPU with under 12 threads).",
            SettingKind.Number, "0", Advanced: true, Min: 0, Max: 64, Unit: "threads (0 = automatic)",
            Hint: "0 picks a good number for your CPU."),
        new(GShaders, "Shaders", "AheadThreads", "CPU threads for building ahead",
            "How many CPU threads build shaders ahead of the game. 0 = automatic (all but two, or a third of the CPU when it has under 12 threads).",
            SettingKind.Number, "0", Advanced: true, Min: 0, Max: 64, Unit: "threads (0 = automatic)",
            Hint: "0 picks a good number for your CPU."),
        new(GShaders, "Shaders", "AheadScanThreads", "CPU threads for finding shaders",
            "How many threads search the game's memory for shaders while a level loads. Fewer threads disturb " +
            "the game less; more find shaders sooner. 0 = automatic (8, or fewer on a CPU with under 12 threads).",
            SettingKind.Number, "0", Advanced: true, Min: 0, Max: 32, Unit: "threads (0 = automatic)",
            Hint: "0 picks a good number for your CPU."),
        new(GShaders, "Shaders", "AsyncThreads", "CPU threads for stand-in builds",
            "How many CPU threads build the real shaders behind stand-ins. 0 = automatic (all but two, or a third of the CPU when it has under 12 threads).",
            SettingKind.Number, "0", Advanced: true, Min: 0, Max: 64, Unit: "threads (0 = automatic)",
            Hint: "0 picks a good number for your CPU."),
        new(GShaders, "Shaders", "AsyncMaxQueue", "Most stand-ins at once",
            "If a loading burst asks for more new shaders than this, the extra ones are built the normal way.",
            SettingKind.Number, "256", Advanced: true, Min: 1, Max: 65536, Unit: "shaders",
            Hint: "Extra ones are built the normal way."),
        new(GShaders, "Shaders", "MaxHeld", "Most shaders kept ready",
            "The most prepared shaders kept in memory.",
            SettingKind.Number, "60000", Advanced: true, Min: 0, Max: 1000000, Unit: "shaders",
            Hint: "Limits how much RAM 'Keep prepared shaders ready' uses."),

        // ---------------- Smoothness, frame rate and compatibility ----------------
        new(GPerf, "FrameRate", "AutoCap", "Cap just under the refresh rate",
            "For G-Sync and FreeSync screens. When 'Frame rate limit' is 0, caps the frame rate a little below your " +
            "screen's refresh rate (138 fps on a 144 Hz screen, 224 on 240 Hz), the margin NVIDIA Reflex uses. That keeps " +
            "every frame inside the variable refresh range, so frames never wait for the screen and pacing stays even.\n\n" +
            "Glidepath reads the refresh rate of the screen the game is on. With frame generation (DLSS FG, FSR FG) " +
            "use the driver's or the game's limiter instead.\n\nChanges apply while the game runs.",
            SettingKind.Toggle, "0", LiveReload: true, Essential: true,
            Hint: "For G-Sync and FreeSync screens: the smoothest motion with no tearing."),
        new(GPerf, "FrameRate", "MaxFps", "Frame rate limit",
            "Caps the frame rate with even frame pacing. 0 = no limit (use the game's or your driver's limiter).\n\n" +
            "Changes apply while the game runs.",
            SettingKind.Number, "0", Min: 0, Max: 2000, MinOn: 20, Unit: "FPS (0 = off)", LiveReload: true, Essential: true,
            Hint: "A steady limit feels smoother than a frame rate that jumps around."),
        new(GPerf, "Advanced", "LoadD3D12Early", "Load DirectX 12 early",
            "Loads Windows' DirectX 12 as soon as the game starts, so Glidepath is ready before the game draws " +
            "anything.\n\nTurn it OFF if you use another mod installed as d3d12.dll (OptiScaler, RE4RS, SCSKiller and " +
            "similar): with it on, the game may not start.",
            SettingKind.Toggle, "1", Essential: true,
            Hint: "Turn OFF if the game won't start next to another mod named d3d12.dll (such as OptiScaler)."),
        new(GPerf, "FrameRate", "TimerResolution", "Finer Windows timer",
            "Windows wakes sleeping programs on a timer tick, which can be as coarse as 15.6 ms. Games that pace " +
            "themselves by sleeping, and Glidepath's own frame limiter, are only as even as that tick.\n\n" +
            "With this on, the game gets a 0.5 ms timer, also while its window is in the background. It only affects " +
            "the game, not the rest of Windows.",
            SettingKind.Toggle, "0",
            Hint: "More even frame times. Only affects the game."),
        new(GPerf, "FrameRate", "LowLatency", "Short frame queue (lower latency)",
            "When the graphics card is the slower side, the game prepares frames ahead and they wait in a queue: what you " +
            "see is older than it needs to be, and frame times follow the queue's ups and downs.\n\n" +
            "With this on, the game starts a frame only once the graphics card has finished the one before the last, " +
            "using the card's own \"done\" signal (in DirectX 11 games, Windows' frame queue set to one frame). Input feels " +
            "more direct; the average frame rate can drop a little.\n\nTurned off by itself when frame generation " +
            "(DLSS FG, FSR 3 FG, OptiScaler) is loaded, which keeps its own queue. Read when the game starts.",
            SettingKind.Toggle, "0", Experimental: true,
            Hint: "Controls feel more direct; the average frame rate can drop a little."),
        new(GPerf, "Advanced", "CacheCores", "Keep the game on the V-Cache cores",
            "For AMD Ryzen X3D processors with two dies (such as the 7950X3D or 9950X3D). Keeps the game on the die " +
            "with the extra cache, which runs games faster.\n\nAMD's driver only does this for games it recognizes. " +
            "'Automatic' does it only when such a processor is found. Does nothing on other processors.",
            SettingKind.Choice, "0",
            Options: new[] { new SettingOption("0", "Off (Windows decides)"), new SettingOption("1", "On"), new SettingOption("auto", "Automatic") },
            Hint: "For AMD Ryzen 7950X3D / 9950X3D and similar. Does nothing on other processors."),
        new(GPerf, "Reflex", "Reflex", "Allow NVIDIA Reflex",
            "Leaves NVIDIA Reflex to the game. DLSS Frame Generation needs it, so keep this on unless told otherwise.",
            SettingKind.Toggle, "1",
            Hint: "Keep on. DLSS Frame Generation needs it."),
        new(GPerf, "Prefetch", "Prefetch", "Read game files ahead",
            "Notes which parts of the game's files it reads while you play, and at the next launch reads them into " +
            "Windows' file cache in the background (at low priority), so levels and streamed textures come from memory " +
            "instead of the drive.\n\nHelps most on hard drives and SATA SSDs, and in games that stream a lot. Nothing is held " +
            "in memory: Windows drops these first when it needs the room. Skipped on a launch with less than 4 GB of memory free. " +
            "Read when the game starts.",
            SettingKind.Toggle, "0", Experimental: true,
            Hint: "Faster loading on hard drives and slower SSDs."),
        new(GPerf, "Prefetch", "MaxMB", "Most to read ahead",
            "The most game data read ahead at launch. 0 = automatic: 40% of the free memory, at most 16 GB.",
            SettingKind.Number, "0", Advanced: true, Min: 0, Max: 65536, Unit: "MB (0 = automatic)",
            Hint: "0 picks a safe amount for your RAM."),

        // ---------------- In-game stats panel and benchmarks (overlay.cpp) ----------------
        new(GOverlay, "Overlay", "Overlay", "In-game stats panel",
            "Draws a small panel in the game: GPU load, temperature and power (NVIDIA cards; other cards show the game's " +
            "GPU load from Windows), video memory, CPU, RAM, frame rate, 1% and 0.1% lows, a frame-time graph, " +
            "Glidepath's memory pool, shaders built while playing, and the last stutter with its cause.\n\n" +
            "It's drawn by Glidepath itself, so it works where RivaTuner's overlay doesn't, and next to it when both are on. " +
            "Read when the game starts.",
            SettingKind.Choice, "0", Essential: true,
            Options: new[] { new SettingOption("0", "Off"), new SettingOption("1", "Shown from the start"), new SettingOption("2", "Hidden until the key") },
            Hint: "See frame rate, lows and the cause of the last stutter while you play."),
        new(GOverlay, "Overlay", "Key", "Show / hide key",
            "Press this key in game to show or hide the stats panel.",
            SettingKind.Choice, "F10", Options: Keys,
            Hint: "Shows or hides the panel while playing."),
        new(GOverlay, "Overlay", "Position", "Corner",
            "Which corner of the screen the panel sits in.",
            SettingKind.Choice, "bottom-left",
            Options: new[] { new SettingOption("bottom-left", "Bottom left"), new SettingOption("top-left", "Top left"),
                             new SettingOption("top-right", "Top right"), new SettingOption("bottom-right", "Bottom right") },
            Hint: "Where the panel sits on screen."),
        new(GOverlay, "Overlay", "Size", "Size",
            "100% suits a 1080p picture; the panel grows with the resolution by itself, so 100% also looks the same at 1440p and 4K.",
            SettingKind.Number, "100", Min: 50, Max: 300, Unit: "%",
            Hint: "100% looks the same at any resolution."),
        new(GOverlay, "Overlay", "Font", "Font",
            "The panel's font. Read when the game starts.",
            SettingKind.Choice, "Arial",
            Options: new[] { new SettingOption("Arial", "Arial"), new SettingOption("Segoe UI", "Segoe UI"), new SettingOption("Bahnschrift", "Bahnschrift"),
                             new SettingOption("Calibri", "Calibri"), new SettingOption("Verdana", "Verdana"), new SettingOption("Tahoma", "Tahoma"),
                             new SettingOption("Consolas", "Consolas") },
            Hint: "The panel's lettering."),
        new(GOverlay, "Benchmark", "Key", "Benchmark key",
            "Press this key in the game to start a timed benchmark run; a chime plays when it starts and when it's saved. " +
            "Play the same part of the game each time and compare up to three runs on the Sessions tab, or let Auto-tune " +
            "find the settings that help. Read when the game starts.",
            SettingKind.Choice, "F7", Options: Keys,
            Hint: "Starts a timed run you can compare on the Sessions tab."),
        new(GOverlay, "Benchmark", "Seconds", "Benchmark length",
            "How long a run lasts, in seconds of play. 0 = until you press the key again. A minute is a good length: long " +
            "enough for the lows to settle, short enough to repeat the same stretch.",
            SettingKind.Number, "60", Min: 0, Max: 3600, Unit: "seconds (0 = until the key)",
            Hint: "A minute is a good length."),

        // ---------------- For troubleshooting ----------------
        new(GTrouble, "Diagnostics", "Diagnose", "Diagnose stutters",
            "Play normally - no keys to press - and Glidepath names the cause of each stutter as it happens: a screen the " +
            "game built (and whether for the first time), something it stopped to read from disk, a shader the frame " +
            "waited for, graphics memory requests, waits in the driver, or a loading screen. When nothing explains a " +
            "stutter it says so instead of guessing.\n\nAfter you play, the Sessions tab's \"Why it stuttered\" shows each " +
            "cause with what fixes it. It also turns on the hitch recorder and a few logs that only read, so turn it off " +
            "again once you have your answer. Read at launch.",
            SettingKind.Toggle, "0",
            Hint: "Names the cause of each stutter while you play, then shows the fix."),
        new(GTrouble, "Advanced", "SafeMode", "Safe mode after crashes",
            "After two crashed launches in a row, the next launches start with Glidepath's optional and experimental parts " +
            "off (your settings stay as they are; a copy is used). After a launch of 2 minutes or more without a crash, " +
            "they come back one launch at a time, and the part the game crashes with stays off. If the game still crashes " +
            "twice with everything optional off, Glidepath stays out of it entirely, which tells you whether the crashes " +
            "are Glidepath's at all.\n\nThe game's page in this app says what safe mode is trying and what it found, and " +
            "lets you keep that off for good or go back to normal. Changing any setting ends it too.",
            SettingKind.Toggle, "1",
            Hint: "Keep on. If the game keeps crashing, Glidepath finds the part to blame and switches it off."),
        new(GTrouble, "Advanced", "Logging", "Log detail",
            "How much goes into glidepath.log, next to the game.\n\nNormal lists each stutter and its cause, plus a " +
            "summary every 30 seconds, which is what's needed for bug reports. 'Everything' makes very large files.",
            SettingKind.Choice, "2",
            Options: new[] { new SettingOption("0", "Off"), new SettingOption("1", "Errors only"), new SettingOption("2", "Normal"), new SettingOption("3", "Everything") },
            Hint: "Normal is right for bug reports. The Sessions tab reads this log."),
        new(GTrouble, "Advanced", "FrameTimes", "Record frame times",
            "Saves every frame's time to the glidepath_sessions folder next to the game (about 1 MB per hour), plus a " +
            "copy of the settings each session started with. The Sessions tab draws its graph, 1% lows and " +
            "comparisons from these. The last 20 sessions are kept.",
            SettingKind.Toggle, "1",
            Hint: "Needed for the graphs and comparisons on the Sessions tab."),
        new(GTrouble, "Advanced", "HitchMs", "Count as a stutter above",
            "A frame that takes longer than this is logged as a stutter, with its cause.",
            SettingKind.Number, "20", Min: 1, Max: 1000, Unit: "ms",
            Hint: "Frames slower than this are listed as stutters."),
        new(GTrouble, "Advanced", "CaptureKey", "Stutter marker key",
            "Press this key in game the moment you feel a stutter. The log marks that moment, which makes it much " +
            "easier to find the cause.",
            SettingKind.Choice, "F8", Options: Keys,
            Hint: "Press it when you feel a stutter, so it's easy to find later."),
        new(GTrouble, "Advanced", "CrashInfo", "Graphics crash reports",
            "If the graphics driver crashes, saves a report (glidepath_crash_<date>.log) next to the game.\n\n" +
            "'Detailed' also asks Windows for the exact GPU command that failed; it can cost a little performance.",
            SettingKind.Choice, "1",
            Options: new[] { new SettingOption("0", "Off"), new SettingOption("1", "On"), new SettingOption("2", "Detailed") },
            Hint: "Saves a report if the graphics driver crashes."),
        new(GTrouble, "Advanced", "Direct3D11", "Work in DirectX 11 games",
            "In DirectX 11 games Glidepath gives the frame rate cap, frame times and benchmarks, the stats panel and the " +
            "short frame queue. The stutter fixes (memory and shaders) are for DirectX 12 only. Off = Glidepath leaves " +
            "DirectX 11 alone. Read when the game starts.",
            SettingKind.Toggle, "1", Advanced: true,
            Hint: "Frame limit, stats and benchmarks in DirectX 11 games (the stutter fixes are DirectX 12 only)."),
    };

    public static SettingDef? Find(string section, string key) =>
        All.FirstOrDefault(d => d.Section.Equals(section, StringComparison.OrdinalIgnoreCase) &&
                                d.Key.Equals(key, StringComparison.OrdinalIgnoreCase));
}

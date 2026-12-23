Glidepath - Black Myth: Wukong C# fixes (optional)
====================================================

Glidepath itself (winmm.dll + glidepath.ini, installed by Glidepath Manager)
works on its own. This folder adds two small C# mods for the game's own C#
code. They need B1CSharpLoader, which is included here.

What they do
------------
GpFix   - LightGC: during play the game forces full, blocking garbage
          collections (100-400 ms frames when walking back into a streamed
          area, from its memory timer, and when the menu's character view
          opens). GpFix keeps only the cheap part and leaves the collections to
          the engine's own schedule. With the game's low-memory flag set, or on
          loading screens, nothing changes.
          Preload: assets the game loads synchronously during play (freezing a
          frame - the first transformation, the shrine menu, menu pages) are
          remembered in Mods\GpFix\preload.txt and loaded in the background
          after each level load. Settings: Mods\GpFix\gpfix.ini.
GpWarm  - With the loader's JIT mode, the game compiles C# the first time it
          runs - in the middle of play. Glidepath records what was compiled
          ([Mono] JitRecord in glidepath.ini); GpWarm compiles that list ahead
          of time at the title screen, on a low-priority thread. It runs no
          game code. The first launch uses the list from the tester's play;
          what your own play adds helps from the next launch on. Everything it
          compiled is kept in Mods\GpWarm\warm_keep.txt, so a method stays
          warmed after it drops out of the record.

Install
-------
With Glidepath Manager: open Black Myth: Wukong and click "Install Glidepath".
The C# fixes belong to the tested setup, and the app asks about them. To add
them later, click "Show advanced", open the Settings tab, tick "C# fixes" in the
"Setup" card and click "Use this setup".
The Manager copies the files below into b1\Binaries\Win64 and keeps your own
b1cs.ini and gpfix.ini if you already have them. Uninstalling Glidepath in the
Manager offers to take them out again.

By hand:
1. Install Glidepath for Black Myth: Wukong in Glidepath Manager first.
2. Copy everything in the files\ folder into the game's b1\Binaries\Win64 folder
   (where b1-Win64-Shipping.exe is):
       version.dll
       CSharpLoader\   (with Mods\GpFix and Mods\GpWarm inside)
   If another mod already uses version.dll, see B1CSharpLoader-README.en.md
   ("Compatibility with Other Plugins").
3. Start the game.

The loader can show its log in a black console window. That is switched off here;
set Console=1 in CSharpLoader\b1cs.ini if you want to see it, and leave the
window open while you play.

Mods\GpWarm\warm_keep.txt and Mods\GpFix\preload.txt come filled in from the
tester's play; both keep growing with yours.

Remove: delete version.dll and the CSharpLoader folder from b1\Binaries\Win64.

Note: the loader switches the game's C# from its interpreter to JIT mode (its
author warns this may affect stability, and some trainers stop working). It ran
without problems in our testing (over 50 launches). Don't use it online.

Logs: Mods\GpFix\gpfix.txt, Mods\GpWarm\warm.txt.
Source: src\GpFix.cs, src\GpWarm.cs (built against the game's own C# and
B1CSharpLoader's CSharpModBase + Harmony).

Credits and licenses
--------------------
- B1CSharpLoader 0.0.8 by chenstack (czastack):
  https://github.com/czastack/B1CSharpLoader - its programs and its readme are
  included unchanged (files\version.dll, files\CSharpLoader\,
  B1CSharpLoader-README.en.md); in its settings file b1cs.ini the console window
  is switched off. All credit for the loader goes to its author; if you like it,
  support the original project.
- It ships these libraries, each under the MIT License:
  Harmony (0Harmony.dll) - Copyright (c) 2017 Andreas Pardeike,
    https://github.com/pardeike/Harmony
  Mono.Cecil (Mono.Cecil*.dll) - Copyright (c) 2008 - 2015 Jb Evain,
    Copyright (c) 2008 - 2011 Novell, Inc., https://github.com/jbevain/cecil
  SharpDX (SharpDX*.dll) - Copyright (c) 2010-2014 SharpDX - Alexandre Mutel,
    https://github.com/sharpdx/SharpDX

  MIT License: Permission is hereby granted, free of charge, to any person
  obtaining a copy of this software and associated documentation files (the
  "Software"), to deal in the Software without restriction, including without
  limitation the rights to use, copy, modify, merge, publish, distribute,
  sublicense, and/or sell copies of the Software, and to permit persons to whom
  the Software is furnished to do so, subject to the following conditions: The
  above copyright notice and this permission notice shall be included in all
  copies or substantial portions of the Software. THE SOFTWARE IS PROVIDED "AS
  IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT
  LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE
  AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE
  LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF
  CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
  SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
- GpFix and GpWarm are part of Glidepath (same license as Glidepath).

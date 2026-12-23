# Building

[← Back to the README](../README.md)

You need Visual Studio or the Build Tools 2022 with "Desktop development with C++", and the .NET 10
SDK for the Manager. Making a release also needs Python with `pip install pefile`.

| Command | What it makes |
|---|---|
| `build.bat` | The DLL players get: `dist\winmm.dll`, and the same file as `dist\version.dll` |
| `precompile\build_precompile.bat` | The shader preparer players get: `dist\glidepath-precompile.exe` |
| `launcher\build_launcher.bat` | The Manager: `dist\launcher\GlidepathManager.exe` |
| `build.bat dev` | The development build of the DLL: `dist\dev\winmm.dll` |
| `precompile\build_precompile.bat dev` | The development build of the preparer: `dist\dev\glidepath-precompile.exe` |

**Development builds** also have the tools for finding causes. In the DLL: the GPU timer and driver call
log, the shader cache logs, pictures of single frames, the controller recorder and the timing of single
functions (`diagstubs.cpp` lists them). In the preparer: the reader for a game's own shader files.
Players get builds without them: nothing in the Manager uses these tools, and code that isn't there
can't go wrong or look suspicious to an antivirus. The first line of the log says "dev" when such a DLL
runs.

The DLL and the preparer builds also write a `.pdb` file with the names behind crash addresses. Keep it;
it isn't shipped.

Self-tests are in `tools/`; each has its own `build_*.bat`. The Manager's own test is
`python tools\tunetest\run.py`.

## Making a release

1. Raise the version in all three places: `MOD_VERSION` in `glidepath.cpp`, `version` in
   `profiles\registry.json` and `Version` in `launcher\GlidepathManager.csproj`.
2. Build the DLL and the shader preparer: `build.bat` and `precompile\build_precompile.bat`.
3. Run `python tools\make_release.py`. It refuses a version that is already out, and checks everything
   it can before it builds the Manager. Then it packs `dist\release\Glidepath-<version>.zip` and runs
   `tools\release_check.py` on it. If that finds a problem, no zip is left behind. The zip holds the
   Manager, the DLL (as `dll\glidepath.dll`), the shader preparer, `profiles/`, `glidepath.default.ini`,
   the README, the guides in `docs/` and the licenses.
4. For every other download (a zip for a single game, for example), run
   `python tools\release_check.py <zip> --version <x.y.z>` yourself. It fails when
   - one of our programs has no name, description or version in its properties, or another version,
   - one of our programs is a development build,
   - a settings file has diagnostics or `CacheCores` on,
   - a recipe file has a game's shader code in it,
   - Windows Defender flags something.
5. Scan the zip and the DLL on [VirusTotal](https://www.virustotal.com).
6. Report false alarms. Microsoft: <https://www.microsoft.com/wdsi/filesubmission>, as a software
   developer, with the DLL itself. The addresses of the others are on
   <https://docs.virustotal.com/docs/false-positive-contacts>.
7. Publish. The Manager's updater downloads the `Glidepath-<version>.zip` of the newest GitHub release,
   so the release needs that zip attached.
8. Run `release_check.py` again on the published files after 3 and after 10 days, and report what shows
   up. Verdicts come late: the 0.8.0 DLL on Nexus was clean on its first day, and Windows Defender
   flagged it three days later.

Why the version information matters: 0.8.0 without it was flagged by 11 of 70 antivirus programs on
VirusTotal after eight days. The same DLL with it was flagged by 2 of 68 after three days, Windows
Defender among them.

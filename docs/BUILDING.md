# Building

[← Back to the README](../README.md)

- DLL: `build.bat` (Visual Studio or Build Tools 2022, "Desktop development with C++").
  Output: `dist\winmm.dll` and the same file as `dist\version.dll`.
- Manager: `launcher\build_launcher.bat` (.NET 10 SDK).
- Shader preparer: `precompile\build_precompile.bat`.
- Release zip: `python tools\make_release.py` (after the DLL and the shader preparer; it builds the
  Manager itself). The Manager's updater
  downloads the `Glidepath-<version>.zip` asset of the newest GitHub release, so a release
  needs that zip attached, and `MOD_VERSION` (`glidepath.cpp`), `profiles\registry.json`
  and the `Version` in `launcher\GlidepathManager.csproj` raised together.
- Before sharing any download (release or a single-game zip): `python tools\release_check.py <zip> --version <x.y.z>`.
  It fails if one of our programs has no version information (antivirus programs flag a nameless
  DLL under a system name: 0.8.0 went from 15-20 flags of ~67 on VirusTotal to 1 with it), or if a
  shipped ini has diagnostics or CacheCores on. `make_release.py` runs it by itself.

The zip holds the Manager, the DLL (as `glidepath.dll`), the shader preparer, `profiles/`, the README,
the guides in `docs/` and the license. Self-tests are in `tools/`; each has its own `build_*.bat`.

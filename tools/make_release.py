"""Builds dist/release/Glidepath-<version>.zip: Glidepath Manager (self-contained), the DLL,
the shader preparer, all profiles, README and LICENSE. Run build.bat and
build_precompile.bat first; this publishes the Manager itself."""
import json, pathlib, subprocess, sys, zipfile

root = pathlib.Path(__file__).resolve().parent.parent
version = json.loads((root / "profiles" / "registry.json").read_text(encoding="utf-8"))["version"]
pub = root / "dist" / "manager-publish"
subprocess.run(["dotnet", "publish", str(root / "launcher" / "GlidepathManager.csproj"), "-c", "Release",
                "-r", "win-x64", "--self-contained", "true", "-p:PublishSingleFile=true",
                "-p:IncludeNativeLibrariesForSelfExtract=true", "-p:EnableCompressionInSingleFile=true",
                "-p:DebugType=none", "-o", str(pub)], check=True)

out = root / "dist" / "release" / f"Glidepath-{version}.zip"
out.parent.mkdir(parents=True, exist_ok=True)
top = f"Glidepath-{version}/"
files = [(pub / "GlidepathManager.exe", "GlidepathManager.exe"),
         # shipped as glidepath.dll so Windows never loads it into the Manager itself;
         # the Manager copies it into each game as winmm.dll or version.dll
         (root / "dist" / "winmm.dll", "glidepath.dll"),
         (root / "dist" / "glidepath-precompile.exe", "glidepath-precompile.exe"),
         (root / "README.md", "README.md"),
         (root / "LICENSE", "LICENSE")]
dirs = []   # empty folders the package needs (B1CSharpLoader's Data / Plugins)
files += [(p, p.relative_to(root).as_posix()) for p in sorted((root / "docs").glob("*.md"))]   # the README links to them
for p in sorted((root / "profiles").rglob("*")):
    if p.is_file():
        files.append((p, p.relative_to(root).as_posix()))
    elif p.is_dir() and not any(p.iterdir()):
        dirs.append(p.relative_to(root).as_posix() + "/")
with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    for src, name in files:
        if not src.exists():
            sys.exit(f"missing: {src}")
        z.write(src, top + name)
    for d in dirs:
        z.writestr(top + d, "")
# nothing leaves without version information on our programs and diagnostics off (tools/release_check.py)
sys.path.insert(0, str(root / "tools"))
import release_check
if subprocess.run([sys.executable, str(root / "tools" / "profile_check.py")]).returncode:
    sys.exit("profile_check.py found problems in the profiles: no release")
fails, _ = release_check.check(out, version)
if fails:
    out.unlink()
    sys.exit("release check failed - zip deleted:\n  " + "\n  ".join(fails))
print(out, f"{out.stat().st_size / 1e6:.1f} MB", len(files), "files")

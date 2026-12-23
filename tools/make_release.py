"""Builds dist/release/Glidepath-<version>.zip: Glidepath Manager (self-contained), the DLL, the shader
preparer, all profiles, the settings explained, the guides and the licenses. Run build.bat and
build_precompile.bat first; this publishes the Manager itself.

Everything that can be checked without the Manager is checked first; if something is wrong, or this
version is out already, nothing is published or written. The finished zip gets its name only once
release_check.py has passed it, so a refused one never stays behind."""
import json, pathlib, subprocess, sys, zipfile

root = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(root / "tools"))
import release_check

version = json.loads((root / "profiles" / "registry.json").read_text(encoding="utf-8"))["version"]
pub = root / "dist" / "manager-publish"
out = root / "dist" / "release" / f"Glidepath-{version}.zip"
top = f"Glidepath-{version}/"
manager = pub / "GlidepathManager.exe"
# shipped as dll/glidepath.dll so Windows never loads it into the Manager itself (and not beside the app, where 0.8.0 had
# it: UpdateService.CleanUpOldFiles says why);
# the Manager copies it into each game as winmm.dll or version.dll
dll, preparer = root / "dist" / "winmm.dll", root / "dist" / "glidepath-precompile.exe"
files = [(manager, "GlidepathManager.exe"), (dll, "dll/glidepath.dll"), (preparer, "glidepath-precompile.exe")]
files += [(root / n, n) for n in ("README.md", "LICENSE", "THIRD-PARTY-NOTICES.txt", "glidepath.default.ini")]
files += [(p, p.relative_to(root).as_posix()) for p in sorted((root / "docs").glob("*.md"))]   # the README links to them
dirs = []   # empty folders the package needs (B1CSharpLoader's Data / Plugins)
for p in sorted((root / "profiles").rglob("*")):
    if p.is_file():
        files.append((p, p.relative_to(root).as_posix()))
    elif p.is_dir() and not any(p.iterdir()):
        dirs.append(p.relative_to(root).as_posix() + "/")

# ---- before anything is published or written
problems = [f"{out} is there already: raise the version, or move that zip away first"] if out.exists() else []
try:   # another zip under the number of a version that is out would only confuse people (and the updater never offers it)
    if subprocess.run(["git", "-C", str(root), "tag", "-l", f"v{version}"], capture_output=True, text=True).stdout.strip():
        problems.append(f"{version} is out already (git tag v{version}): raise the version")
except OSError:
    print("git isn't on this PC: not checked whether this version is out already")
problems += [f"missing: {src}" for src, _ in files if src != manager and not src.exists()]
if f"<Version>{version}</Version>" not in (root / "launcher" / "GlidepathManager.csproj").read_text(encoding="utf-8-sig"):
    problems.append(f"GlidepathManager.csproj isn't version {version}, as profiles/registry.json is")
problems += release_check.safe_mode_lists()
for part in (dll, preparer, root / "profiles"):
    if part.exists():
        problems += release_check.check(part, version)[0]
if subprocess.run([sys.executable, str(root / "tools" / "profile_check.py")]).returncode:
    problems.append("profile_check.py found problems in the profiles (listed above)")
if problems:
    sys.exit("no release, nothing was built or written:\n  " + "\n  ".join(problems))

# Not compressed inside the .exe: a compressed single-file program looks like packed malware to scanners,
# and the zip compresses it anyway.
subprocess.run(["dotnet", "publish", str(root / "launcher" / "GlidepathManager.csproj"), "-c", "Release",
                "-r", "win-x64", "--self-contained", "true", "-p:PublishSingleFile=true",
                "-p:IncludeNativeLibrariesForSelfExtract=true", "-p:EnableCompressionInSingleFile=false",
                "-p:DebugType=none", "-o", str(pub)], check=True)

out.parent.mkdir(parents=True, exist_ok=True)
unchecked = out.with_name(f"Glidepath-{version}.unchecked.zip")
try:
    with zipfile.ZipFile(unchecked, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for src, name in files:
            z.write(src, top + name)
        for d in dirs:
            z.writestr(top + d, "")
    fails, _ = release_check.check(unchecked, version)
    flagged, note = release_check.defender(unchecked)
    print(flagged or note)
    if flagged:
        fails.append(flagged)
    if fails:
        sys.exit("release check failed, no zip was left behind:\n  " + "\n  ".join(fails))
    unchecked.rename(out)
finally:
    unchecked.unlink(missing_ok=True)
print(out, f"{out.stat().st_size / 1e6:.1f} MB", len(files), "files")

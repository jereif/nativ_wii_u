#!/usr/bin/env python3
"""make_release.py [out folder] (2026-12-11): "Project Nativ - Wii U" as one folder a player unzips and opens -- the converter
(convert_gui.py) with what it needs inside, so the only thing installed apart is devkitPro (its own installer: its tools aren't
repackaged here).

  <out>/Project Nativ - Wii U.bat     opens the window with the bundled Python
  <out>/nativ, <out>/nativ-wiiu       the project's files (git's, tracked or new, not ignored) and the built libraries the Wii U
                                      build links that git leaves out (libspirv-cross.a, libcafeglsl.a, zlib's sources,
                                      llvm-mingw's mingw32-make.exe for the parallel link)
  <out>/bin/python                    this machine's Python (its standard library, tkinter) and only the packages the
                                      conversion imports, from nativ/.venv: capstone, pycryptodome, Pillow, cryptography
                                      (cffi, pycparser), imageio-ffmpeg
  <out>/bin/msys/usr/bin              MSYS2's sh and the few tools build.sh runs, with their DLLs (convert.py puts them first
                                      on the PATH)

Never in it: anything under dump/ or build/ (games, firmware, channels), otp.bin or licences. Default out:
nativ-wiiu/build/package/ProjectNativ-WiiU (a folder already used -- games or channels in it -- is never wiped). Run it with the project's Python on the machine that has MSYS2 in C:\\msys64."""
import fnmatch, os, shutil, subprocess, sys, sysconfig

HERE = os.path.dirname(os.path.abspath(__file__))
NWU = os.path.dirname(HERE)
ROOT = os.path.dirname(NWU)
NATIV = os.path.join(ROOT, "nativ")
MSYS = r"C:\msys64\usr\bin"
NAME = "Project Nativ - Wii U"   # (the launcher's name; the folder's has no spaces: build.sh can't take them)
FOLDER = "ProjectNativ-WiiU"

# what the build needs that git ignores (*.a, nativ/toolchain/)
EXTRA = [
    "nativ-wiiu/build/spirv-cross-ppc/libspirv-cross.a",
    "nativ-wiiu/third_party/cafeglsl/wiiu-ppc/cafeglsl-1.0.0-rc1-wiiu-ppc/lib/libcafeglsl.a",
    "nativ/toolchain/llvm-mingw/bin/mingw32-make.exe",
]
EXTRA_DIRS = ["nativ/toolchain/zlib-src"]
# never shipped, whatever git says
NEVER = ["*otp*.bin", "*.rif", "work.bin", "*.tik", "*.tmd", "*.cert", "*.h3", "*.app", "*.wup", "*.PUP", "*.pup",
         "nativ/dump/*", "nativ-wiiu/build/*", "*/__pycache__/*",
         # SPIRV-Cross: only its sources and headers are built against -- its tests and reference shaders (paths past
         # Windows' 260 characters) stay out
         "nativ-wiiu/third_party/spirv-cross/*/reference/*", "nativ-wiiu/third_party/spirv-cross/*/shaders*",
         "nativ-wiiu/third_party/spirv-cross/*/tests-other/*", "nativ-wiiu/third_party/spirv-cross/*/samples/*"]
# the packages the conversion imports (and theirs); their .dist-info folders go with them
PACKAGES = ["capstone", "Crypto", "PIL", "cryptography", "cffi", "pycparser", "_cffi_backend*", "imageio_ffmpeg"]
DIST_INFO = ["capstone-*", "pycryptodome-*", "pillow-*", "cryptography-*", "cffi-*", "pycparser-*", "imageio_ffmpeg-*"]
# MSYS2 tools build.sh and wiiu_game.py run (their DLLs found with ldd)
TOOLS = ["sh", "bash", "xargs", "tr", "wc", "grep", "rm", "mkdir", "basename", "dirname", "cygpath", "cat", "sed", "cp", "mv",
         "ls", "head", "tail", "sort", "env", "find", "touch", "date", "sleep", "expr", "test", "true", "false", "printf",
         "echo", "uname", "awk", "gawk", "pwd"]
STDLIB_SKIP = {"test", "idlelib", "ensurepip", "lib2to3", "site-packages", "__pycache__", "turtledemo"}


def copy(src, dst):
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    shutil.copy2(src, dst)


def project_files(out):
    files = subprocess.run(["git", "ls-files", "--cached", "--others", "--exclude-standard", "-z"], cwd=ROOT,
                           capture_output=True, check=True).stdout.decode("utf-8").split("\0")
    n = 0
    for f in files:
        if not f or not os.path.isfile(os.path.join(ROOT, f)): continue
        if any(fnmatch.fnmatch(f, p) or fnmatch.fnmatch(os.path.basename(f), p) for p in NEVER): continue
        copy(os.path.join(ROOT, f), os.path.join(out, f)); n += 1
    for f in EXTRA:
        if not os.path.isfile(os.path.join(ROOT, f)): sys.exit(f"make_release: no {f} (build it first)")
        copy(os.path.join(ROOT, f), os.path.join(out, f)); n += 1
    for d in EXTRA_DIRS:
        shutil.copytree(os.path.join(ROOT, d), os.path.join(out, d), dirs_exist_ok=True)
    print(f"project: {n} files")


def python(out):
    base = sys.base_prefix   # (this venv's own Python)
    dst = os.path.join(out, "bin", "python")
    for n in os.listdir(base):
        p = os.path.join(base, n)
        if os.path.isfile(p) and (n.lower().endswith((".exe", ".dll")) or n in ("LICENSE.txt",)):
            if n.lower() in ("python.exe", "pythonw.exe") or n.lower().endswith(".dll") or n == "LICENSE.txt": copy(p, os.path.join(dst, n))
    for d in ("DLLs", "tcl"):
        shutil.copytree(os.path.join(base, d), os.path.join(dst, d), dirs_exist_ok=True, ignore=shutil.ignore_patterns("__pycache__"))
    lib = os.path.join(base, "Lib")
    for n in os.listdir(lib):
        if n in STDLIB_SKIP: continue
        p = os.path.join(lib, n)
        if os.path.isdir(p): shutil.copytree(p, os.path.join(dst, "Lib", n), dirs_exist_ok=True, ignore=shutil.ignore_patterns("__pycache__", "test", "tests"))
        else: copy(p, os.path.join(dst, "Lib", n))
    site = sysconfig.get_paths()["purelib"]   # (the venv's packages)
    for n in os.listdir(site):
        if any(fnmatch.fnmatch(n, p) for p in PACKAGES + DIST_INFO):
            p = os.path.join(site, n)
            if os.path.isdir(p): shutil.copytree(p, os.path.join(dst, "Lib", "site-packages", n), dirs_exist_ok=True, ignore=shutil.ignore_patterns("__pycache__"))
            else: copy(p, os.path.join(dst, "Lib", "site-packages", n))
    print(f"python: {sys.version.split()[0]} from {base}")


def msys(out):
    dst = os.path.join(out, "bin", "msys", "usr", "bin")
    dlls = set()
    for t in TOOLS:
        exe = os.path.join(MSYS, t + ".exe")
        if not os.path.isfile(exe): continue
        copy(exe, os.path.join(dst, t + ".exe"))
        r = subprocess.run([os.path.join(MSYS, "ldd.exe"), exe], capture_output=True, text=True)
        for line in r.stdout.splitlines():
            if "/usr/bin/" in line: dlls.add(line.split("=>")[1].split()[0].rsplit("/", 1)[1])
    for d in sorted(dlls): copy(os.path.join(MSYS, d), os.path.join(dst, d))
    for d in ("tmp", "etc"): os.makedirs(os.path.join(out, "bin", "msys", d), exist_ok=True)
    copy(os.path.join(os.path.dirname(os.path.dirname(MSYS)), "etc", "fstab"), os.path.join(out, "bin", "msys", "etc", "fstab"))   # (drives as /c/, /d/: build.sh's paths)
    with open(os.path.join(out, "bin", "msys", "README.txt"), "w", encoding="utf-8", newline="\r\n") as f:
        f.write("MSYS2's sh and tools (GPL and other free licences), unchanged, from https://www.msys2.org -- their sources are at\n"
                "https://packages.msys2.org. Project Nativ's build script runs them.\n")
    print(f"msys: {len(TOOLS)} tools, {len(dlls)} DLLs")


def launcher(out):
    with open(os.path.join(out, NAME + ".bat"), "w", encoding="ascii", newline="\r\n") as f:
        f.write("@echo off\nrem Project Nativ - Wii U: opens the converter\n"
                'start "" "%~dp0bin\\python\\pythonw.exe" "%~dp0nativ-wiiu\\tools\\convert_gui.py"\n')


def main():
    out = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(NWU, "build", "package", FOLDER))
    if os.path.isdir(out):
        # (2026-12-11) a release folder somebody used holds their games and channels: it is never wiped, only a clean one
        used = [d for d in (os.path.join(out, "nativ", "dump"), os.path.join(out, "nativ-wiiu", "build", "converted"))
                if os.path.isdir(d) and os.listdir(d)]
        if used: sys.exit(f"make_release: {out} has been used (games or channels in {used[0]}): not deleted -- give another folder")
        shutil.rmtree(out)
    project_files(out)
    python(out)
    msys(out)
    launcher(out)
    size = sum(os.path.getsize(os.path.join(r, f)) for r, _, fs in os.walk(out) for f in fs)
    print(f"release: {out} ({size / 2**20:.0f} MB)")


if __name__ == "__main__":
    main()

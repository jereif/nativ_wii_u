#!/usr/bin/env python3
"""wiiu_game.py <title> show|launch|build|push [options] (2026-12-05): a game's Wii U build and settings, all from its pack.

Each game's Wii U settings live in its pack (nativ/packs/<title>/pack.toml, else the one import generated in
nativ/dump/packs/<title>/), in a [wiiu] table read by pipeline/packconf.py:

    [wiiu]
    APP = "gow"                                   # the RPX's name (wiiu/apps/<APP>_nativ/<APP>.rpx on the card)
    VARIANT = "abi"                               # the generated code's folder: recomp_wiiu_<VARIANT>
    RECOMP_FLAGS = "--abi-calls --abi-indirect"   # recomp.py's options (NATIV_TARGET=wiiu vitarecomp.py recompile <title>)
    BUILD_ENV = "NATIV_LTO=1 NATIV_HOT_O3=game_part5,game_part6"   # build.sh's switches (a list: commas)
    RUN_ENV = "RECOMP_CLOCK=fixed"                # the runtime's, this game's alone: written into its launch.txt

So one game's switches never reach another's: a fix that needs a switch for a new game goes into that game's pack, and a
game that already plays keeps the settings it was checked with. What every game on the console shares is in
nativ-wiiu/wiiu_common.txt (NAME=value lines); the card's nativ/override.txt is the console's own (the log's address) and
nativ/<title>/override.txt a game's test switches, both read over launch.txt (runtime/platform/wiiu/platform_wiiu.c).

  show    the settings the pack gives the Wii U build
  launch  writes build/<title>/launch.txt (the card's nativ/<title>/launch.txt)
  build   builds the RPX with the pack's BUILD_ENV (build/<APP>.rpx, or --out FILE); the RPX reads its game's own files
  push    puts the RPX and launch.txt on the console over FTP (--host, default 192.168.100.10) and checks them; the game's
          data and images are left alone (make_sd.ps1 / a first copy puts those there)
"""
import argparse, hashlib, io, json, os, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
NWU = os.path.dirname(HERE)
NATIV = os.path.normpath(os.path.join(NWU, "..", "nativ"))
sys.path.insert(0, os.path.join(NATIV, "pipeline"))
import packconf  # noqa: E402

SD = "fs:/vol/external01"


def pack_path(title):
    for p in (os.path.join(NATIV, "packs", title, "pack.toml"), os.path.join(NATIV, "dump", "packs", title, "pack.toml")):
        if os.path.isfile(p): return p
    sys.exit(f"wiiu_game: {title} has no pack (nativ/packs/{title}/pack.toml or nativ/dump/packs/{title}/pack.toml)")


def settings(title):
    p = pack_path(title)
    w = os.path.join(NATIV, "dump", "decrypted", title)
    vf = os.path.join(w, "version")
    version = open(vf, encoding="utf-8").read().strip() if os.path.isfile(vf) else ""
    c = packconf.load(p, version, {})
    c["_PACK"], c["_DIR"] = p, w
    c["_OUT"] = os.path.join(w, "recomp_wiiu" + ("_" + c["WIIU_VARIANT"] if c["WIIU_VARIANT"] else ""))
    c["_APP"] = c["WIIU_APP"] or title.lower()
    return c


def common_env():
    f = os.path.join(NWU, "wiiu_common.txt")
    if not os.path.isfile(f): return []
    out = []
    for line in open(f, encoding="utf-8"):
        line = line.split("#", 1)[0].strip()
        if line: out.append(line)
    return out


def launch_text(title, c):
    data = os.path.join(c["_DIR"], "analysis_wiiu", "eboot.data.json")
    if not os.path.isfile(data): sys.exit(f"wiiu_game: no {data}: NATIV_TARGET=wiiu vitarecomp.py analyze {title} first")
    with open(data) as f: entry = "%x" % (json.load(f)["functions"]["module_start"] & ~1)
    base = f"{SD}/nativ/{title}"
    mods = ",".join(f"{base}/recomp_wiiu/{m}.img" for m in c.get("MODULES", "").split())
    lines = [f"# {c.get('NAME', title)} ({title}) for Wii U -- made by nativ-wiiu/tools/wiiu_game.py from {os.path.relpath(c['_PACK'], NATIV)}; edit the pack, not this",
             f"RECOMP_TITLE={c.get('TITLE_ID') or title}", f"RECOMP_GAME_NAME={c.get('NAME', title)}",
             "RECOMP_LOG=0", "NATIV_AUDIO_STATS=0", "NATIV_PRESENT_TEST=0", "NATIV_PROF=300", "NATIV_GX2_LOG=1",
             f"RECOMP_FS={base}/recomp_wiiu/fs", f"RECOMP_APP0={base}/app0"]
    if mods: lines.append(f"RECOMP_MODULES={mods}")
    lines.append("# shared by every game on the console (nativ-wiiu/wiiu_common.txt)")
    lines += common_env()
    pc = c.get("RUN_ENV", "").split()
    if pc: lines.append("# the game's own (its pack's RUN_ENV, the PC's too)"); lines += pc
    wu = c.get("WIIU_RUN_ENV", "").split()
    if wu: lines.append("# the game's Wii U settings (its pack's [wiiu] RUN_ENV)"); lines += wu
    lines += [f"{base}/recomp_wiiu/{c.get('BASE') or 'game'}.img", entry, "0xffffffffffffffff"]
    return "\n".join(lines) + "\n"


def ftp_put(host, path, data):
    import ftplib
    for i in range(10):
        try:
            f = ftplib.FTP(); f.connect(host, 21, timeout=30); f.login()
            d = ""
            for part in path.split("/")[1:-1]:
                d += "/" + part
                try: f.mkd(d)
                except ftplib.error_perm: pass
            f.storbinary("STOR " + path, io.BytesIO(data), blocksize=65536)
            b = io.BytesIO(); f.retrbinary("RETR " + path, b.write); f.quit()
            if hashlib.sha1(b.getvalue()).digest() != hashlib.sha1(data).digest(): raise IOError("read back differs")
            return
        except Exception as e:
            print(f"  ({path}: retry {i + 1}: {e})"); time.sleep(3)
    sys.exit(f"wiiu_game: couldn't put {path}")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("title"); ap.add_argument("cmd", choices=("show", "launch", "build", "push"))
    ap.add_argument("--out"); ap.add_argument("--host", default="192.168.100.10")
    a = ap.parse_args()
    c = settings(a.title)
    rpx = os.path.abspath(a.out) if a.out else os.path.join(NWU, "build", c["_APP"] + ".rpx")
    if a.cmd == "show":
        print(f"pack:          {os.path.relpath(c['_PACK'], NATIV)}")
        for k in ("NAME", "MODULES", "RUN_ENV", "WIIU_APP", "WIIU_VARIANT", "WIIU_RECOMP_FLAGS", "WIIU_BUILD_ENV", "WIIU_RUN_ENV"):
            print(f"{k + ':':14} {c.get(k, '')}")
        print(f"code folder:   {c['_OUT']}{'' if os.path.isdir(c['_OUT']) else '  (not made yet: NATIV_TARGET=wiiu vitarecomp.py recompile ' + a.title + ')'}")
        print(f"RPX:           {rpx}")
        print(f"common:        {' '.join(common_env())}")
    elif a.cmd == "launch":
        d = os.path.join(NWU, "build", a.title); os.makedirs(d, exist_ok=True)
        p = os.path.join(d, "launch.txt"); open(p, "w", newline="\n").write(launch_text(a.title, c)); print(f"wiiu_game: {p}")
    elif a.cmd == "build":
        if not os.path.isdir(c["_OUT"]): sys.exit(f"wiiu_game: no {c['_OUT']}: NATIV_TARGET=wiiu vitarecomp.py recompile {a.title} first")
        env = dict(os.environ, NATIV_WIIU_TITLE=a.title)
        for w in c["WIIU_BUILD_ENV"].split():
            k, _, v = w.partition("="); env[k] = v.replace(",", " ")   # (a list's commas: build.sh reads spaces)
        print("wiiu_game: build.sh with " + " ".join(f"{w.split('=')[0]}" for w in c["WIIU_BUILD_ENV"].split()) + f" NATIV_WIIU_TITLE={a.title}")
        bsh = os.path.join(NATIV, "runtime", "platform", "wiiu", "build.sh")
        r = subprocess.call(["sh", bsh, c["_OUT"].replace("\\", "/"), rpx.replace("\\", "/")], env=env, cwd=os.path.join(NATIV, "runtime"))
        sys.exit(r)
    elif a.cmd == "push":
        if not os.path.isfile(rpx): sys.exit(f"wiiu_game: no {rpx}: wiiu_game.py {a.title} build first")
        app = c["_APP"]
        ftp_put(a.host, f"/fs/vol/external01/wiiu/apps/{app}_nativ/{app}.rpx", open(rpx, "rb").read())
        print(f"wiiu_game: {rpx} -> wiiu/apps/{app}_nativ/{app}.rpx (checked)")
        ftp_put(a.host, f"/fs/vol/external01/nativ/{a.title}/launch.txt", launch_text(a.title, c).encode())
        print(f"wiiu_game: launch.txt -> nativ/{a.title}/launch.txt (checked)")


if __name__ == "__main__":
    main()

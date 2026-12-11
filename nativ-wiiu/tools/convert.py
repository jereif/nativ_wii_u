#!/usr/bin/env python3
"""convert.py (2026-12-11): a Vita game the project has tested, from the player's own copy to a Wii U channel (WUP), in one go.

  convert.py --game <ux0:app/<title> copy> --otp <otp.bin> [--firmware <PSP2UPDAT.PUP>] [--license <work.bin|.rif>]
             [--out <folder>] [--sd <drive or folder>] [--only <work folder>] [--lang es|en]
  convert.py --list            the games it converts, one per line: <work folder>\t<title id>\t<name>\t<note>

Only games whose pack says CONVERTER = "tested..." in [wiiu] (packconf.py): those were played on the console with the settings
their pack holds, and nothing else is offered. A collection makes one channel per game (God of War Collection: two).

The steps, each the same commands used by hand: the firmware decrypted once (vitarecomp.py firmware), the copy decrypted
(vitarecomp.py add --no-build), then per game: import, NATIV_TARGET=wiiu analyze + recompile, the RPX built (wiiu_game.py
build: its pack's flags), its launch.txt, the channel folder (wup/make_title.py) and the WUP (wup/pack_gow.py: the common key
read from otp.bin, piped, never written), and with --sd a verified copy to <sd>/install/<code>. The program is locked to the
console the otp.bin comes from (console_fingerprint: it starts nowhere else).

For the window (convert_gui.py) it prints lines starting with @@: "@@PROGRESS <percent> <text>", "@@GAMES <json>",
"@@DONE <folder>", "@@ERROR <text>"; everything else is the commands' own output. Its log: <out>/convert.log."""
import argparse, filecmp, json, os, shutil, struct, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
NWU = os.path.dirname(HERE)
NATIV = os.path.normpath(os.path.join(NWU, "..", "nativ"))
# the program's own Python when it comes as a release (make_release.py: bin/python beside nativ and nativ-wiiu), else the project's venv
BUNDLED = os.path.normpath(os.path.join(NWU, "..", "bin"))
PY = (os.path.join(BUNDLED, "python", "python.exe") if os.path.isfile(os.path.join(BUNDLED, "python", "python.exe"))
      else os.path.join(NATIV, ".venv", "Scripts", "python.exe") if os.name == "nt" else os.path.join(NATIV, ".venv", "bin", "python"))
DUMP = os.path.join(NATIV, "dump")
sys.path.insert(0, HERE)
import wiiu_game  # noqa: E402

LOG = None


def out(line):
    print(line, flush=True)
    if LOG: LOG.write(line + "\n"); LOG.flush()


LANG = "es"   # --lang: the messages the player sees (the window's language)


def L(es, en):
    return en if LANG == "en" else es


def fail(text):
    out("@@ERROR " + text)
    sys.exit(1)


def progress(pct, text):
    out(f"@@PROGRESS {pct:.0f} {text}")


def run(argv, env_add=None, cwd=None, what=""):
    """a command, its output passed through line by line; a failure stops the conversion"""
    env = dict(os.environ)
    env.update(env_add or {})
    out("$ " + " ".join(os.path.basename(a) if i == 0 else a for i, a in enumerate(argv)))
    p = subprocess.Popen(argv, cwd=cwd or NATIV, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
    for line in p.stdout:
        line = line.rstrip()
        if line: out("  " + line)
    if p.wait(): fail(L(f"falló: {what or os.path.basename(argv[1] if len(argv) > 1 else argv[0])} (código {p.returncode}); los detalles están en convert.log", f"failed: {what or os.path.basename(argv[1] if len(argv) > 1 else argv[0])} (code {p.returncode}); the details are in convert.log"))


def console_fingerprint(otp):
    """the console lock (2026-12-11): SHA-256 of "nativ-console-lock-v2" and the OTP's banks 0-4 and 6 -- the same as the game
    computes on the console from its own OTP (runtime/platform/wiiu/console_lock_wiiu.c). Banks 5 and 7 are left out: dumping
    tools save them differently. Only this goes into the program; the otp.bin can't be recovered from it."""
    import hashlib
    with open(otp, "rb") as f: b = f.read()
    return hashlib.sha256(b"nativ-console-lock-v2" + b"".join(b[i * 128:(i + 1) * 128] for i in (0, 1, 2, 3, 4, 6))).hexdigest()


def sfo_title(copy):
    """the copy's TITLE_ID, from sce_sys/param.sfo (not encrypted in a ux0:app copy)"""
    f = os.path.join(copy, "sce_sys", "param.sfo")
    if not os.path.isfile(f): return None
    b = open(f, "rb").read()
    ko, do, n = struct.unpack("<III", b[8:20])
    for i in range(n):
        kof, _fmt, ln, _mx, dof = struct.unpack("<HHIII", b[20 + i * 16:36 + i * 16])
        if b[ko + kof:b.index(b"\0", ko + kof)] == b"TITLE_ID": return b[do + dof:do + dof + ln].rstrip(b"\0").decode()
    return None


def tested():
    """[(work folder, title id, channel name, note)] of every pack the converter offers"""
    games = []
    for k in sorted(os.listdir(os.path.join(NATIV, "packs"))):
        if not os.path.isfile(os.path.join(NATIV, "packs", k, "pack.toml")): continue
        try: c = wiiu_game.settings(k)
        except SystemExit: continue
        conv = c.get("WIIU_CONVERTER", "")
        if not conv.startswith("tested"): continue
        games.append((k, c.get("TITLE_ID") or k.split("-")[0], c["WIIU_CHANNEL_NAME"] or c.get("NAME", k), conv.partition(":")[2].strip()))
    return games


def posix_tools():
    """build.sh needs a POSIX shell and its tools (sh, xargs, tr...): MSYS2's or Git's. Opened from the window (Windows' own
    PATH) they may not be on the PATH: their usual folders are added for the commands run from here"""
    import shutil as sh
    own = os.path.join(BUNDLED, "msys", "usr", "bin")   # (a release's own copy: first, so it is the one used)
    if os.path.isfile(os.path.join(own, "sh.exe")):
        os.environ["PATH"] = own + os.pathsep + os.environ.get("PATH", ""); return True
    if sh.which("sh") and sh.which("xargs"): return True
    for d in (r"C:\msys64\usr\bin", r"C:\Program Files\Git\usr\bin", r"C:\devkitPro\msys2\usr\bin"):
        if os.path.isfile(os.path.join(d, "sh.exe")) and os.path.isfile(os.path.join(d, "xargs.exe")):
            os.environ["PATH"] = os.environ.get("PATH", "") + os.pathsep + d   # (last: Windows' own programs, Python above all, keep their place)
            return True
    return False


def check_tools():
    root = os.path.dirname(NATIV)
    if " " in root: fail(L(f"la carpeta del programa no puede tener espacios en su ruta ({root}): movela, por ejemplo a C:\\ProjectNativ-WiiU", f"the program's folder can't have spaces in its path ({root}): move it, for example to C:\\ProjectNativ-WiiU"))
    # devkitPro: its Windows installer puts it in C:\devkitPro (devkitPPC beside it); MSYS2's pacman in C:\devkitPro\opt\devkitpro
    exe = "powerpc-eabi-gcc.exe" if os.name == "nt" else "powerpc-eabi-gcc"
    places = [os.environ["DEVKITPRO_WIN"]] if os.environ.get("DEVKITPRO_WIN") else [r"C:\devkitPro\opt\devkitpro", r"C:\devkitPro"]
    dkp = next((d for d in places if os.path.isfile(os.path.join(d, "devkitPPC", "bin", exe))), places[0])
    gcc = os.path.join(dkp, "devkitPPC", "bin", exe)
    if os.name == "nt":   # (build.sh's paths: /c/... for the shell, C:/... for the compiler's specs)
        drive, rest = os.path.splitdrive(dkp)
        os.environ["DKP_POSIX"] = "/" + drive[0].lower() + rest.replace("\\", "/")
        os.environ["DEVKITPRO"] = dkp.replace("\\", "/")
    if not os.path.isfile(gcc): fail(L(f"falta devkitPro con el paquete wiiu-dev: instalalo con su instalador oficial (https://devkitpro.org/wiki/Getting_Started) en C:\\devkitPro y después, en su MSYS2, pacman -S wiiu-dev. No se encontró {gcc}", f"devkitPro with the wiiu-dev package is missing: install it with its official installer (https://devkitpro.org/wiki/Getting_Started) in C:\\devkitPro, then in its MSYS2 run pacman -S wiiu-dev. {gcc} wasn't found"))
    if not os.path.isdir(os.path.join(dkp, "wut", "include")): fail(L(f"falta wut (el paquete wiiu-dev) en {dkp}: en el MSYS2 de devkitPro, pacman -S wiiu-dev", f"wut (the wiiu-dev package) is missing in {dkp}: in devkitPro's MSYS2, pacman -S wiiu-dev"))
    if not os.path.isfile(PY): fail(L(f"falta el entorno de Python del proyecto: {PY}", f"the project's Python environment is missing: {PY}"))
    # the pipeline's library (datadir.py): this program's nativ/dump, where wiiu_game.py and make_title.py read -- without the
    # folder it would pick the player's default library (%LOCALAPPDATA%) and the Wii U build wouldn't find the game
    os.makedirs(DUMP, exist_ok=True)
    os.environ["ATIV_DUMP"] = DUMP
    os.environ["NATIV_PYTHON"] = PY.replace("\\", "/")   # (build.sh's compiler wrapper: this Python, not one an added folder brings)
    if not posix_tools(): fail(L("falta MSYS2 (o Git para Windows): el compilador necesita su sh; instalalo en C:\\msys64", "MSYS2 (or Git for Windows) is missing: the build needs its sh; install it in C:\\msys64"))
    req = os.path.join(HERE, "convert_requirements.txt")
    missing = subprocess.run([PY, "-c", "import PIL, cryptography, imageio_ffmpeg"], capture_output=True).returncode
    if missing: fail(L(f"al Python del proyecto le faltan librerías (Pillow, cryptography, imageio-ffmpeg): {PY} -m pip install -r {req}", f"the project's Python lacks libraries (Pillow, cryptography, imageio-ffmpeg): {PY} -m pip install -r {req}"))


def workdir_for(key, title):
    """a collection's second game works in a folder of its own whose app0 is the collection's (as PCSF00438-gow1)"""
    w = os.path.join(DUMP, "decrypted", key)
    if key == title or os.path.isdir(os.path.join(w, "app0")): return
    base = os.path.join(DUMP, "decrypted", title)
    os.makedirs(w, exist_ok=True)
    if os.name == "nt": subprocess.run(["cmd", "/c", "mklink", "/J", os.path.join(w, "app0"), os.path.join(base, "app0")], check=True, capture_output=True)
    else: os.symlink(os.path.join(base, "app0"), os.path.join(w, "app0"))
    for n in ("license.rif", "version"):
        if os.path.isfile(os.path.join(base, n)): shutil.copyfile(os.path.join(base, n), os.path.join(w, n))
    out(f"work folder {w} (its app0: {title}'s)")


def copy_verified(src, dst):
    os.makedirs(dst, exist_ok=True)
    names = sorted(os.listdir(src))
    for n in names:
        shutil.copyfile(os.path.join(src, n), os.path.join(dst, n))
        if not filecmp.cmp(os.path.join(src, n), os.path.join(dst, n), shallow=False): fail(L(f"la copia de {n} en {dst} salió distinta: puede que la SD esté fallando", f"the copy of {n} in {dst} came out different: the SD card may be failing"))
    return len(names)


def main():
    global LOG, LANG
    for f in (sys.stdout, sys.stderr):
        try: f.reconfigure(encoding="utf-8", errors="replace")
        except AttributeError: pass
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--game"); ap.add_argument("--otp"); ap.add_argument("--firmware"); ap.add_argument("--license")
    ap.add_argument("--out", default=os.path.join(NWU, "build", "converted"))
    ap.add_argument("--sd"); ap.add_argument("--only")
    ap.add_argument("--lang", choices=("es", "en"), default="es")
    a = ap.parse_args()
    LANG = a.lang
    if a.list:
        for g in tested(): print("\t".join(g))
        return
    if not a.game or not a.otp: ap.error("--game and --otp are needed")
    os.makedirs(a.out, exist_ok=True)
    LOG = open(os.path.join(a.out, "convert.log"), "a", encoding="utf-8")
    out(f"=== convert {time.strftime('%Y-%m-%d %H:%M:%S')}")

    # ---- the inputs
    progress(0, L("Comprobando lo necesario", "Checking what is needed"))
    check_tools()
    if not os.path.isfile(a.otp) or os.path.getsize(a.otp) != 1024: fail(L("otp.bin: elegí el otp.bin de tu consola (1024 bytes)", "otp.bin: pick your console's otp.bin (1024 bytes)"))
    lock = console_fingerprint(a.otp)   # (the channel plays only on this console)
    title = sfo_title(a.game)
    if not title: fail(L("no se encontró sce_sys/param.sfo en la carpeta del juego: elegí la carpeta ux0:app/<juego> copiada de la Vita", "no sce_sys/param.sfo in the game folder: pick the ux0:app/<game> folder copied from the Vita"))
    games = [g for g in tested() if g[1] == title and (not a.only or g[0] == a.only)]
    if not games: fail(L(f"{title}: este juego todavía no se puede convertir", f"{title}: this game can't be converted yet"))
    out("@@GAMES " + json.dumps([{"key": k, "title": t, "name": n, "note": note} for k, t, n, note in games]))
    have_fw = os.path.isdir(os.path.join(DUMP, "firmware")) and any(os.listdir(os.path.join(DUMP, "firmware")))
    if not have_fw and not a.firmware: fail(L("falta el firmware de la Vita (PSP2UPDAT.PUP): elegilo una vez y queda guardado", "the Vita firmware (PSP2UPDAT.PUP) is missing: pick it once and it is kept"))

    # ---- once: the firmware, the copy
    steps = 2 + 7 * len(games) + (len(games) if a.sd else 0) + sum(1 for k, *_ in games if wiiu_game.settings(k)["WIIU_DATA_PREPARE"])
    done = [0]

    def step(text):
        progress(100.0 * done[0] / steps, text); done[0] += 1

    step(L("Descifrando el firmware", "Decrypting the firmware") if not have_fw else L("Firmware listo", "Firmware ready"))
    if not have_fw: run([PY, "pipeline/vitarecomp.py", "firmware", os.path.abspath(a.firmware)], what=L("descifrar el firmware", "decrypt the firmware"))
    step(L("Descifrando el juego", "Decrypting the game"))
    if not os.path.isfile(os.path.join(DUMP, "decrypted", title, "app0", "eboot.bin")):
        run([PY, "pipeline/vitarecomp.py", "add", os.path.abspath(a.game), "--no-build"] + (["--license", os.path.abspath(a.license)] if a.license else []), what=L("descifrar el juego", "decrypt the game"))
    else: out(f"{title}: already decrypted here, kept")

    wiiu = {"NATIV_TARGET": "wiiu"}
    made = []
    for k, _t, name, _note in games:
        workdir_for(k, title)
        step(f"{name}: " + L("importando", "importing")); run([PY, "pipeline/vitarecomp.py", "import", k], what=L("importar", "import"))
        step(f"{name}: " + L("analizando", "analyzing")); run([PY, "pipeline/vitarecomp.py", "analyze", k], env_add=wiiu, what=L("analizar", "analyze"))
        step(f"{name}: " + L("recompilando", "recompiling")); run([PY, "pipeline/vitarecomp.py", "recompile", k], env_add=wiiu, what=L("recompilar", "recompile"))
        step(f"{name}: " + L("compilando para Wii U (puede tardar 30 minutos o más)", "building for Wii U (may take 30 minutes or more)"))
        c = wiiu_game.settings(k)
        rpx = os.path.join(NWU, "build", c["_APP"] + ".rpx")
        if os.path.isfile(rpx): os.remove(rpx)
        run([PY, "tools/wiiu_game.py", k, "build"], {"NATIV_CONSOLE_LOCK": lock}, cwd=NWU, what=L("compilar para Wii U", "build for Wii U"))
        if not os.path.isfile(rpx): fail(f"{name}: " + L(f"la compilación no generó {rpx}", f"the build made no {rpx}"))
        run([PY, "tools/wiiu_game.py", k, "launch"], cwd=NWU, what=L("escribir launch.txt", "write launch.txt"))
        if c["WIIU_DATA_PREPARE"]:
            step(f"{name}: " + L("preparando datos para Wii U (videos, puede tardar)", "preparing data for Wii U (videos, may take a while)"))
            run([PY, os.path.join("tools", c["WIIU_DATA_PREPARE"])], cwd=NWU, what=L("preparar los datos", "prepare the data"))
        step(f"{name}: " + L("armando el canal", "assembling the channel"))
        tdir = os.path.join(NWU, "build", "wup", k + "_title")
        run([PY, "tools/wup/make_title.py", k, tdir, "--rpx", rpx], cwd=NWU, what=L("armar el canal", "assemble the channel"))
        step(f"{name}: " + L("empaquetando (WUP)", "packing (WUP)"))
        code = c["WIIU_CHANNEL_CODE"]
        wup = os.path.join(a.out, code)
        if os.path.isdir(wup): shutil.rmtree(wup)
        run([PY, "tools/wup/pack_gow.py", os.path.abspath(a.otp), tdir, wup], cwd=NWU, what=L("empaquetar el WUP", "pack the WUP"))
        step(f"{name}: " + L("listo", "done"))
        made.append((name, code, wup))
        if a.sd:
            step(f"{name}: " + L("copiando a la SD", "copying to the SD card"))
            n = copy_verified(wup, os.path.join(a.sd, "install", code))
            out(f"{name}: {n} files copied to {os.path.join(a.sd, 'install', code)} and checked")
    progress(100, L("Terminado", "Finished"))
    for name, code, wup in made: out(f"{name}: channel {code} in {wup}")
    out("@@DONE " + os.path.abspath(a.out))


if __name__ == "__main__":
    main()

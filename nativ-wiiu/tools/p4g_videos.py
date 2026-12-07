#!/usr/bin/env python3
"""p4g_videos.py [movie folder] [-o out folder]: Persona 4 Golden's (PCSE00120) movies re-encoded for the Wii U.

The game's .mp4 files (960x544) are too heavy to decode in real time on the console. They are made 640x368 H.264
Baseline without B-frames at 29.97 fps, the sound copied as it is: with these, 30 fps with the sound in step.

The originals are never written to. By default they are read from nativ/dump/decrypted/PCSE00120/app0/data/movie and
the new ones go to nativ/dump/decrypted/PCSE00120/movie_wiiu; copy those over the card's
nativ/PCSE00120/app0/data/movie. A file already converted is skipped, so an interrupted run can be started again.

Needs ffmpeg: --ffmpeg, else the FFMPEG environment variable, else the one on the PATH, else pip's imageio-ffmpeg.
"""
import argparse, os, shutil, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
GAME = os.path.normpath(os.path.join(HERE, "..", "..", "nativ", "dump", "decrypted", "PCSE00120"))
VIDEO = ["-vf", "scale=640:368,setsar=1", "-r", "30000/1001", "-c:v", "libx264", "-profile:v", "baseline",
         "-pix_fmt", "yuv420p", "-bf", "0", "-c:a", "copy"]


def find_ffmpeg(given):
    f = given or os.environ.get("FFMPEG") or shutil.which("ffmpeg")
    if f: return f
    try:
        import imageio_ffmpeg
        return imageio_ffmpeg.get_ffmpeg_exe()
    except ImportError:
        sys.exit("p4g_videos: no ffmpeg (put it on the PATH, give --ffmpeg, or: pip install imageio-ffmpeg)")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("src", nargs="?", default=os.path.join(GAME, "app0", "data", "movie"))
    ap.add_argument("-o", "--out", default=os.path.join(GAME, "movie_wiiu"))
    ap.add_argument("--ffmpeg")
    ap.add_argument("--only", help="one file's name, to try the settings")
    a = ap.parse_args()
    if not os.path.isdir(a.src): sys.exit(f"p4g_videos: no folder {a.src}")
    os.makedirs(a.out, exist_ok=True)
    if os.path.samefile(a.src, a.out): sys.exit("p4g_videos: the output folder is the originals' own")
    names = sorted(n for n in os.listdir(a.src) if n.lower().endswith(".mp4") and (not a.only or n == a.only))
    if not names: sys.exit(f"p4g_videos: no .mp4 to convert in {a.src}")
    ffmpeg, failed = find_ffmpeg(a.ffmpeg), []
    for i, n in enumerate(names, 1):
        dst = os.path.join(a.out, n)
        if os.path.isfile(dst):
            print(f"[{i}/{len(names)}] {n}: already there"); continue
        print(f"[{i}/{len(names)}] {n}", flush=True)
        part = dst + ".part"
        r = subprocess.call([ffmpeg, "-hide_banner", "-loglevel", "error", "-y", "-i", os.path.join(a.src, n)]
                            + VIDEO + ["-f", "mp4", part])
        if r == 0: os.replace(part, dst)
        else:
            failed.append(n)
            if os.path.isfile(part): os.remove(part)
    if failed: sys.exit(f"p4g_videos: {len(failed)} failed: {' '.join(failed)}")
    print(f"p4g_videos: {len(names)} in {a.out}")


if __name__ == "__main__":
    main()

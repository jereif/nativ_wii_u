#!/usr/bin/env python3
"""Builds a game's Wii U installable title folder (code / content / meta) from its pack, for pack_wup.py (2026-12-11; it
replaces the make_title_<game>.py scripts, one per game, that did the same with the names written in).

  make_title.py <title> <out title folder> [--rpx FILE] [--launch FILE]

The pack's [wiiu] table names the channel: CHANNEL_ID, CHANNEL_NAME, CHANNEL_CODE (packconf.py). content/ holds what the
game only READS: the recompiled images (recomp_wiiu/*.img), the game's data (app0, hard links: no extra disk) and launch.txt;
what it WRITES -- saves, the log, the shader cache -- stays on the SD card (/vol/content is read-only). A collection's game
takes its data from another work folder (DATA_FROM) and leaves the other game's out (DATA_SKIP): a channel can neither
switch to another program nor read another channel's files (tools/wup/relaunch_test). The XML field lists and
bootMovie.h264 come from shinyquagsire23's homebrew titles (woominstaller, LGPL-2.1), through template/."""
import argparse
import os
import re
import shutil
import struct

from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))   # nativ-wiiu/
import sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import wiiu_game  # noqa: E402

KEY = sys.argv.pop(1)   # the work folder's name (its recomp_wiiu_<variant>, and launch.txt's paths)
C = wiiu_game.settings(KEY)
SERIAL = KEY
NAME = C['WIIU_CHANNEL_NAME'] or C.get('NAME', KEY)
if not C['WIIU_CHANNEL_ID'] or not C['WIIU_CHANNEL_CODE']: sys.exit(f'make_title: {KEY}: its pack has no CHANNEL_ID / CHANNEL_CODE in [wiiu]')
TITLE_ID, PRODUCT, PUBLISHER, OS_VERSION = C['WIIU_CHANNEL_ID'].upper(), 'WUP-N-' + C['WIIU_CHANNEL_CODE'], 'Nativ', '000500101000400A'   # 10 = normal app
GROUP_ID = '0000' + TITLE_ID[-4:]
APP = C['_APP'] + '.rpx'

ap = argparse.ArgumentParser()
ap.add_argument('title')
ap.add_argument('--rpx', default=os.path.join(wiiu_game.NWU, 'build', APP))
DUMP = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..', 'nativ', 'dump', 'decrypted')
ap.add_argument('--game', default=os.path.join(DUMP, SERIAL))
ap.add_argument('--data', default=os.path.join(DUMP, C['WIIU_DATA_FROM'] or SERIAL, 'app0'), help="the game's app0")
ap.add_argument('--launch', default=os.path.join(wiiu_game.NWU, 'build', KEY, 'launch.txt'), help="wiiu_game.py launch's launch.txt: its paths are rewritten")
a = ap.parse_args()
title = os.path.abspath(a.title)
for d in ('code', 'content', 'meta'):
    shutil.rmtree(os.path.join(title, d), ignore_errors=True)
    os.makedirs(os.path.join(title, d))


def link(src, dst):
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    try:
        os.link(src, dst)
    except OSError:
        shutil.copyfile(src, dst)


# ---- code: the rpx and the two system XML files
for n in ('app.xml', 'cos.xml'):
    with open(os.path.join(HERE, 'template', 'code', n), encoding='utf8') as f:
        s = f.read()
    s = s.replace('0005000010334455', TITLE_ID).replace('00003344', GROUP_ID).replace('bench.rpx', APP).replace('>0A000000<', '>0E000000<')
    with open(os.path.join(title, 'code', n), 'w', encoding='utf8', newline='\n') as f:
        f.write(s)
shutil.copyfile(a.rpx, os.path.join(title, 'code', APP))
if 'NATIV_SHADER_RPL=1' in C['WIIU_BUILD_ENV'].split():   # (its shader compilers in a library: build.sh leaves it beside the rpx)
    rpl = os.path.join(os.path.dirname(os.path.abspath(a.rpx)), 'nativ_shaders.rpl')
    if not os.path.isfile(rpl): sys.exit(f'make_title: {KEY} builds with NATIV_SHADER_RPL=1 but there is no {rpl}')
    shutil.copyfile(rpl, os.path.join(title, 'code', 'nativ_shaders.rpl'))

# ---- meta: the menu's text and pictures (the game's own icon and background)
def tga(path, img, bpp):
    w, h = img.size
    img = img.convert('RGBA' if bpp == 32 else 'RGB')
    raw = bytearray()
    for y in range(h - 1, -1, -1):   # bottom-up, as the sample files are
        for x in range(w):
            p = img.getpixel((x, y))
            raw += bytes((p[2], p[1], p[0], p[3])) if bpp == 32 else bytes((p[2], p[1], p[0]))
    head = struct.pack('<BBBHHBHHHHBB', 0, 0, 2, 0, 0, 0, 0, 0, w, h, bpp, 8 if bpp == 32 else 0)
    data = head + bytes(raw) + bytes(8) + b'TRUEVISION-XFILE.\0' + (bytes(4) if bpp == 24 else b'')
    assert len(data) == {(128, 128, 32): 65580, (170, 42, 32): 28604, (854, 480, 24): 1229808, (1280, 720, 24): 2764848}[(w, h, bpp)], path
    with open(path, 'wb') as f:
        f.write(data)


sce = os.path.join(a.data, 'sce_sys')
icon = Image.open(os.path.join(sce, 'icon0.png')).convert('RGBA')
pic = os.path.join(sce, 'pic0.png')
back = Image.open(pic).convert('RGB') if os.path.exists(pic) else Image.new('RGB', (960, 544), (16, 16, 24))
meta = os.path.join(title, 'meta')
tga(os.path.join(meta, 'iconTex.tga'), icon.resize((128, 128), Image.LANCZOS), 32)
tga(os.path.join(meta, 'bootLogoTex.tga'), icon.resize((42, 42), Image.LANCZOS).convert('RGBA').transform((170, 42), Image.AFFINE, (1, 0, -64, 0, 1, 0), fillcolor=(0, 0, 0, 0)), 32)
for n, size in (('bootTvTex', (1280, 720)), ('bootDrcTex', (854, 480))):
    tga(os.path.join(meta, n + '.tga'), back.resize(size, Image.LANCZOS), 24)
with open(os.path.join(HERE, 'template', 'meta', 'meta.xml'), encoding='utf8') as f:
    m = f.read()
m = re.sub(r'(<(?:long|short)name_\w+[^>]*>)[^<]*', lambda g: g.group(1) + NAME, m)
m = re.sub(r'(<publisher_\w+[^>]*>)[^<]*', lambda g: g.group(1) + PUBLISHER, m)
for tag, value in (('product_code', PRODUCT), ('title_id', TITLE_ID), ('group_id', GROUP_ID), ('os_version', OS_VERSION), ('add_on_unique_id0', '00000000'), ('drc_use', '1')):
    m, n = re.subn(r'(<%s [^>]*>)[^<]*' % tag, lambda g: g.group(1) + value, m)
    assert n == 1, tag
assert 'Woom' not in m and '776D7900' not in m
with open(os.path.join(meta, 'meta.xml'), 'w', encoding='utf8', newline='\n') as f:
    f.write(m)
shutil.copyfile(os.path.join(HERE, 'template', 'meta', 'bootMovie.h264'), os.path.join(meta, 'bootMovie.h264'))

# ---- content: the images, the game's data, launch.txt
content = os.path.join(title, 'content', SERIAL)
for n in sorted(os.listdir(C['_OUT'])):
    if n.endswith('.img'):
        link(os.path.join(C['_OUT'], n), os.path.join(content, 'recomp_wiiu', n))
count = skipped = 0
other = tuple(o.lower() for o in C['WIIU_DATA_SKIP'].split())   # (a collection's other game's files)
over_dir, over_at = {}, ''   # DATA_OVERLAY "<work subfolder>=<app0 folder>": files made for the Wii U in place of the originals
if C['WIIU_DATA_OVERLAY']:
    sub, _, over_at = C['WIIU_DATA_OVERLAY'].partition('=')
    od = os.path.join(a.game, sub); over_at = over_at.strip('/').lower() + '/'
    if not os.path.isdir(od): sys.exit(f'make_title: {KEY}: no {od} (DATA_OVERLAY: its DATA_PREPARE makes it)')
    over_dir = {n.lower(): os.path.join(od, n) for n in os.listdir(od) if not n.endswith('.part')}
replaced = 0
for root, _, files in os.walk(a.data):
    for n in files:
        src = os.path.join(root, n)
        rel = os.path.relpath(src, a.data).replace(os.sep, '/')
        if other and rel.lower().startswith(other):
            skipped += os.path.getsize(src); continue
        low = rel.lower()
        if over_dir and low.startswith(over_at) and low[len(over_at):] in over_dir:
            src = over_dir[low[len(over_at):]]; replaced += 1
        link(src, os.path.join(content, 'app0', rel))
        count += 1
if skipped: print(f'left out {skipped / 2**30:.2f} GB (DATA_SKIP)')
if over_dir: print(f'{replaced} files from {C["WIIU_DATA_OVERLAY"]} (DATA_OVERLAY)')
SD = 'fs:/vol/external01/nativ/' + SERIAL + '/recomp_wiiu/'
CT = 'fs:/vol/content/' + SERIAL + '/recomp_wiiu/'
with open(a.launch, encoding='utf8') as f:
    lines = f.read().splitlines()
out = []
for l in lines:
    if l.startswith('RECOMP_FS='):
        if not any(x.startswith('NATIV_GX2_VFETCH=') for x in lines): out.append('NATIV_GX2_VFETCH=0')   # (the GPU's vertex fetch hung the console)
        out.append(l)   # (the SD's: the saves are written there)
        out.append('RECOMP_APP0=fs:/vol/content/' + SERIAL + '/app0')
    elif l.startswith('RECOMP_APP0='):
        continue
    elif l.startswith(('NATIV_IO_TRACE=', 'NATIV_GX2_FIRST=')):
        continue
    else:
        out.append(l.replace(SD + 'libc.img', CT + 'libc.img').replace(SD, CT) if not l.startswith('RECOMP_FS=') else l)
with open(os.path.join(title, 'content', 'launch.txt'), 'w', encoding='utf8', newline='\n') as f:
    f.write('\n'.join(out) + '\n')
tot = sum(os.path.getsize(os.path.join(r, n)) for r, _, fs in os.walk(title) for n in fs)
print(f'title folder {title}: {count} game files, {tot / 2**30:.2f} GB')

#!/usr/bin/env python3
"""Builds the title folder (code / content / meta) of God of War Collection's Wii U installable title, for pack_wup.py.

  make_title_gow.py <rpx> <out title folder> [--game <dump folder of PCSF00438>]

content/ holds what the game only READS: the recompiled images (recomp_wiiu/*.img), the game's data (app0, 7.8 GB, hard links: no
extra disk) and launch.txt. What it WRITES -- saves, the log, the shader cache -- stays on the SD card (/vol/content is read-only).
The XML field lists and bootMovie.h264 come from shinyquagsire23's homebrew titles (woominstaller, LGPL-2.1), through template/."""
import argparse
import os
import re
import shutil
import struct

from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))   # nativ-wiiu/
SERIAL, NAME, PRODUCT, PUBLISHER = 'PCSF00438', 'God of War Collection', 'WUP-N-GOWC', 'Nativ'
TITLE_ID, GROUP_ID, OS_VERSION = '000500001047474F', '0000474F', '000500101000400A'   # 10 = normal app; 474F = "GO"

ap = argparse.ArgumentParser()
ap.add_argument('rpx'); ap.add_argument('title')
ap.add_argument('--game', default=os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..', 'nativ', 'dump', 'decrypted', 'PCSF00438'))
ap.add_argument('--launch', default=os.path.join(ROOT, 'build', 'cemu', 'portable', 'sdcard', 'nativ', 'launch.txt'), help='the launch.txt the SD layout uses: its paths are rewritten')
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
    s = s.replace('0005000010334455', TITLE_ID).replace('00003344', GROUP_ID).replace('bench.rpx', 'gow.rpx').replace('>0A000000<', '>0E000000<')
    with open(os.path.join(title, 'code', n), 'w', encoding='utf8', newline='\n') as f:
        f.write(s)
shutil.copyfile(a.rpx, os.path.join(title, 'code', 'gow.rpx'))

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


sce = os.path.join(a.game, 'app0', 'sce_sys')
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
for n in sorted(os.listdir(os.path.join(a.game, 'recomp_wiiu'))):
    if n.endswith('.img'):
        link(os.path.join(a.game, 'recomp_wiiu', n), os.path.join(content, 'recomp_wiiu', n))
count = 0
for root, _, files in os.walk(os.path.join(a.game, 'app0')):
    for n in files:
        src = os.path.join(root, n)
        link(src, os.path.join(content, 'app0', os.path.relpath(src, os.path.join(a.game, 'app0'))))
        count += 1
SD = 'fs:/vol/external01/nativ/' + SERIAL + '/recomp_wiiu/'
CT = 'fs:/vol/content/' + SERIAL + '/recomp_wiiu/'
with open(a.launch, encoding='utf8') as f:
    lines = f.read().splitlines()
out = []
for l in lines:
    if l.startswith('RECOMP_FS='):
        out.append('NATIV_PROBE_TITLE=1047474f')   # (does this title read its own installed folder by path? platform_wiiu.c)
        if not any(x.startswith('NATIV_GX2_VFETCH=') for x in lines): out.append('NATIV_GX2_VFETCH=0')   # (the GPU's vertex fetch hung the console)
        out.append(l)   # (the SD's: the saves are written there)
        out.append('RECOMP_APP0=fs:/vol/content/' + SERIAL + '/app0')
    elif l.startswith(('NATIV_PROF=', 'NATIV_IO_TRACE=', 'NATIV_GX2_FIRST=')):
        continue
    else:
        out.append(l.replace(SD + 'libc.img', CT + 'libc.img').replace(SD, CT) if not l.startswith('RECOMP_FS=') else l)
with open(os.path.join(title, 'content', 'launch.txt'), 'w', encoding='utf8', newline='\n') as f:
    f.write('\n'.join(out) + '\n')
tot = sum(os.path.getsize(os.path.join(r, n)) for r, _, fs in os.walk(title) for n in fs)
print(f'title folder {title}: {count} game files, {tot / 2**30:.2f} GB')

#!/usr/bin/env python3
"""Packs the title folder make_title_gow.py made into the WUP folder WUP Installer GX2 installs: pack_gow.py <your otp.bin> [title folder] [out folder].

Needs YOUR console's otp.bin (1024 bytes, dumped from your own Wii U): the Wii U common key is read from it, only to encrypt the title key
in the ticket. The key goes to pack_wup.py over stdin: it is never in a file, an argument or the output. NEVER share, commit or upload otp.bin
(it holds your console's private keys); .gitignore must list it."""
import os
import subprocess
import sys

COMMON_KEY_OFFSET = 0xE0   # wiiubrew: the Wii U common key, in OTP bank 1
if len(sys.argv) < 2:
    sys.exit(__doc__)
otp = sys.argv[1]
if os.path.getsize(otp) != 1024:
    sys.exit('That is not a Wii U otp.bin: it should be exactly 1024 bytes.')
with open(otp, 'rb') as f:
    f.seek(COMMON_KEY_OFFSET)
    key = f.read(16)
if len(key) != 16 or len(set(key)) < 8:
    sys.exit('The common key slot in that file looks empty.')
here = os.path.dirname(os.path.abspath(__file__))
root = os.path.dirname(os.path.dirname(here))
title = sys.argv[2] if len(sys.argv) > 2 else os.path.join(root, 'build', 'wup', 'title')
out = sys.argv[3] if len(sys.argv) > 3 else os.path.join(root, 'build', 'wup', 'God_of_War_Collection')
run = subprocess.run([sys.executable, '-E', '-P', os.path.join(here, 'pack_wup.py'), title, out], input=key.hex(), capture_output=True, text=True, errors='replace')
output = run.stdout + run.stderr
if key.hex().lower() in output.lower():
    sys.exit('Refusing to show output: it contained the key.')
print(output)
sys.exit(run.returncode)

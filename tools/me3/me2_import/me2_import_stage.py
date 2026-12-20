#!/usr/bin/env python3
"""Stage a Mass Effect 2 PC career so ME3's New Game > Import ME2 Character lists it (ME3 port, 2026-12-18).

  python tools/me3/me2_import/me2_import_stage.py SOURCE USER_DATA [--name Shepard] [--level 30] [--all] [--force]

SOURCE: a folder of ME2 PC saves (*.pcsav, one career: Save_NNNN, AutoSave, ChapterSave, QuickSave).
USER_DATA: the port's user data root: out/pc_session_1216/user_data on the PC, or the SD card's
  switch/me3-nx/user_data (whatever --user_data_root the build uses). Its <xuid> folder is found by itself
  (the one holding 4541095D); --xuid overrides.

ME3 scans the ME2 title's saved games (title 454108CE, content type 1) for careers, so the career is written as
  <USER_DATA>/<xuid>/454108CE/00000001/<Name>_<level>_<Class>_<yymmdd>/<files>.xbsav
  <USER_DATA>/<xuid>/454108CE/Headers/00000001/<same name>.header
Default: only the newest save (by modification time), stored as Save_0001.xbsav. --all: every save, names kept.
Every PC save is converted to the Xbox 360 byte order (me2_save_convert.py, Gibbed's schema; the input checksum is
checked and the conversion is reversed and compared to the input). Nothing of an existing career is overwritten:
an existing folder of the same name stops the run unless --force. The ME3 careers (4541095D) are never touched.
"""
import argparse
import base64
import os
import re
import shutil
import struct
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import me2_save_convert as conv  # noqa: E402

ME2_TITLE = '454108CE'
ME3_TITLE = '4541095D'
CLASSES = ['Soldier', 'Adept', 'Engineer', 'Sentinel', 'Infiltrator', 'Vanguard']


def find_xuid(user_data):
    for x in sorted(os.listdir(user_data)):
        if os.path.isdir(os.path.join(user_data, x, ME3_TITLE, '00000001')) and re.fullmatch(r'[0-9A-F]{16}', x) \
                and x != '0' * 16:
            return x
    sys.exit(f'no <xuid>/{ME3_TITLE}/00000001 under {user_data}; pass --xuid')


def header(display, folder):
    h = bytearray(base64.b64decode(open(os.path.join(HERE, 'header_b64.txt')).read()))
    h[8:0x108] = display.encode('utf-16-be')[:0xFE].ljust(0x100, b'\0')
    h[0x108:0x138] = folder.encode('ascii')[:0x2F].ljust(0x30, b'\0')
    return bytes(h)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('source')
    ap.add_argument('user_data')
    ap.add_argument('--name', default='Shepard')
    ap.add_argument('--level', type=int, default=30)
    ap.add_argument('--xuid')
    ap.add_argument('--all', action='store_true')
    ap.add_argument('--no-swap', action='store_true', help='keep the first name bytes as a genuine Xbox save has them (ME3 draws squares)')
    ap.add_argument('--force', action='store_true')
    ap.add_argument('--keep-cyrillic', action='store_true', help='keep a Cyrillic first name (the Russian game; the English fonts draw squares)')
    a = ap.parse_args()
    saves = [f for f in os.listdir(a.source) if f.lower().endswith('.pcsav')]
    if not saves:
        sys.exit(f'no .pcsav in {a.source}')
    saves.sort(key=lambda f: os.path.getmtime(os.path.join(a.source, f)))
    chosen = saves if a.all else [saves[-1]]
    schema = conv.load_schema()
    out = {}
    for f in chosen:
        data = open(os.path.join(a.source, f), 'rb').read()
        res, version = conv.convert(data, '>', schema, swap=not a.no_swap)
        if conv.convert(conv.convert(data, '>', schema)[0], '<', schema)[0] != data:
            sys.exit(f'{f}: round trip differs')
        if not a.keep_cyrillic:
            latin, _ = conv.convert(data, '>', schema, latin=True, swap=not a.no_swap)
            if latin != res:
                conv.convert(conv.convert(data, '>', schema, latin=True)[0], '<', schema)  # must still parse and check out
                res = latin
                print('  first name written in Latin letters')
        out[f] = res
        print(f'converted {f} (version {version}, {len(data)} bytes)')
    newest = os.path.join(a.source, chosen[-1])
    cls = next((c for c in CLASSES if c.encode() in open(newest, 'rb').read()), 'Soldier')
    stamp = time.strftime('%y%m%d', time.localtime(os.path.getmtime(newest)))
    folder = f'{a.name}_{a.level}_{cls}_{stamp}'
    xuid = a.xuid or find_xuid(a.user_data)
    root = os.path.join(a.user_data, xuid, ME2_TITLE)
    car = os.path.join(root, '00000001', folder)
    if os.path.exists(car):
        if not a.force:
            sys.exit(f'{car} exists (use --force to replace)')
        shutil.rmtree(car)
    os.makedirs(car)
    for f, res in out.items():
        name = os.path.splitext(f)[0] + '.xbsav'
        if not a.all:
            name = 'Save_0001.xbsav'
        open(os.path.join(car, name), 'wb').write(res)
    hdir = os.path.join(root, 'Headers', '00000001')
    os.makedirs(hdir, exist_ok=True)
    open(os.path.join(hdir, folder + '.header'), 'wb').write(header(f'{a.name} - {cls} (ME2 import)', folder))
    print(f'staged {len(out)} save(s) -> {car}')


if __name__ == '__main__':
    main()

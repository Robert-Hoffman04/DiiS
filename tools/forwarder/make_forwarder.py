#!/usr/bin/env python3
"""A Homebrew Channel entry (apps/diis-<name>/) that starts DiiS straight into one game.

    make -C tools/forwarder
    python3 tools/forwarder/make_forwarder.py "sd:/ROMS/DS/My Game.nds" --out /media/me/CARD

GAME is the path as the Wii sees it (sd:/... or usb:/...). The folder's boot.dol is forwarder.dol with that path
written into it, so it needs no arguments: a channel made from it starts the game too.
"""
import argparse, os, re, shutil, sys, zlib
from xml.sax.saxutils import escape

HERE = os.path.dirname(os.path.abspath(__file__))
PATH_MAX = 512   # main.c


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('game', help='sd:/... or usb:/..., a .nds or .gba file')
    ap.add_argument('--name', help='title shown for it (default: the file name)')
    ap.add_argument('--icon', default=os.path.join(HERE, '..', '..', 'res', 'hbc', 'icon.png'), help='128x48 PNG')
    ap.add_argument('--dol', default=os.path.join(HERE, 'forwarder.dol'))
    ap.add_argument('--out', default='.', help='the root of the SD card or USB drive, or any folder (default: here)')
    a = ap.parse_args()

    game = a.game.replace('\\', '/')
    if not re.match(r'(sd|usb):/', game) or not game.lower().endswith(('.nds', '.gba')):
        sys.exit(f'GAME must start with sd:/ or usb:/ and end in .nds or .gba, got {game!r}')
    path = game.encode()
    if len(path) >= PATH_MAX:
        sys.exit(f'GAME is longer than {PATH_MAX - 1} bytes')
    name = a.name or os.path.splitext(game.rsplit('/', 1)[1])[0]
    slug = re.sub(r'[^a-z0-9]+', '-', name.lower()).strip('-')[:32] or '%08x' % zlib.crc32(path)

    if not os.path.exists(a.dol):
        sys.exit(f'{a.dol} not found: run "make -C {HERE}" first')
    dol = bytearray(open(a.dol, 'rb').read())
    at = dol.find(b'DIISFWD1')
    if at < 0 or dol.count(b'DIISFWD1') != 1:
        sys.exit(f'{a.dol} is not the DiiS forwarder')
    dol[at + 8:at + 8 + PATH_MAX] = path.ljust(PATH_MAX, b'\0')

    folder = os.path.join(a.out, 'apps', 'diis-' + slug)
    os.makedirs(folder, exist_ok=True)
    with open(os.path.join(folder, 'boot.dol'), 'wb') as f:
        f.write(dol)
    with open(os.path.join(folder, 'meta.xml'), 'w', encoding='utf-8') as f:
        f.write('<?xml version="1.0" encoding="UTF-8" standalone="yes"?>\n<app version="1">\n'
                f'\t<name>{escape(name)}</name>\n\t<coder>DiiS</coder>\n'
                f'\t<short_description>Starts in DiiS</short_description>\n'
                f'\t<long_description>{escape(game)}</long_description>\n</app>\n')
    shutil.copyfile(a.icon, os.path.join(folder, 'icon.png'))
    print(folder)


if __name__ == '__main__':
    main()

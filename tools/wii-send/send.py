#!/usr/bin/env python3
"""Copy files to the Wii's SD card over the network (a test tool, not part of DiiS).

  send.py GAME.nds [more files...] [--wii IP] [--to sd:/FOLDER]
  send.py --saves CODE        only fetch a game's saves (AZEE: Phantom Hourglass), for a bug report

The Wii has to be in the Homebrew Channel. .nds and .gba go to sd:/ROMS/DS, anything else needs --to.
A file of the same name is replaced; a DS ROM with a new header CRC takes its DiiS saves along. Before a DS ROM is
replaced, its save folders, the installed boot.dol and config.ini are copied to hw-runs/wii_saves/<time>/."""
import argparse, os, socket, subprocess, sys, time, zlib

HERE = os.path.dirname(os.path.abspath(__file__))

def crc_of(path):
    c = 0
    with open(path, 'rb') as f:
        while d := f.read(1 << 20):
            c = zlib.crc32(d, c)
    return c

def line(conn):
    b = b''
    while not b.endswith(b'\n'):
        c = conn.recv(1)
        if not c:
            sys.exit('the Wii closed the connection')
        b += c
    return b[:-1].decode('utf-8', 'replace')

def keep(conn, reply, into):
    """Takes the files the Wii sends before its answer; returns that answer."""
    n = 0
    while reply.startswith('KEEP '):
        _, size, name = reply.split(' ', 2)
        parts = [p for p in name.split('/') if p not in ('', '.', '..')]
        path = os.path.join(into, *parts)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        left = int(size)
        with open(path, 'wb') as f:
            while left:
                d = conn.recv(min(left, 65536))
                if not d:
                    sys.exit('the Wii closed the connection during the backup: nothing was replaced')
                f.write(d)
                left -= len(d)
        n += 1
        reply = line(conn)
    if n:
        print(f'  {n} files of yours saved to {os.path.relpath(into)}', flush=True)
    return reply

def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('files', nargs='*')
    p.add_argument('--saves', metavar='CODE')
    p.add_argument('--backups', default=os.path.join(HERE, '../../hw-runs/wii_saves'))
    p.add_argument('--wii', default=os.environ.get('WII_IP', '192.168.0.79'))
    p.add_argument('--to')
    p.add_argument('--port', type=int, default=4310)
    p.add_argument('--no-launch', action='store_true', help='the receiver is started by hand (Dolphin)')
    a = p.parse_args()
    if not a.files and not a.saves:
        p.error('nothing to do')
    into = os.path.abspath(os.path.join(a.backups, time.strftime('%Y%m%d_%H%M%S')))
    for f in a.files:
        if not os.path.isfile(f):
            sys.exit(f'no such file: {f}')
        if not a.to and not f.lower().endswith(('.nds', '.gba')):
            sys.exit(f'{f}: say where with --to sd:/FOLDER')
    dol = os.path.join(HERE, 'send.dol')
    if not a.no_launch and not os.path.isfile(dol):
        sys.exit('no send.dol: run build.sh')
    srv = socket.socket()
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(('0.0.0.0', a.port))
    srv.listen(1)
    if not a.no_launch:
        probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        probe.connect((a.wii, 9))
        pc = probe.getsockname()[0]
        wiiload = os.path.join(os.environ.get('DEVKITPRO', '/opt/devkitpro'), 'tools/bin/wiiload')
        if subprocess.run([wiiload, dol, pc, str(a.port)], env={**os.environ, 'WIILOAD': f'tcp:{a.wii}'},
                          stdout=subprocess.DEVNULL, timeout=60).returncode:
            sys.exit(f'could not reach the Homebrew Channel at {a.wii}')
    srv.settimeout(90)
    print('waiting for the Wii...', flush=True)
    try:
        conn, _ = srv.accept()
    except TimeoutError:
        sys.exit('the Wii never connected; nothing was changed on it. The TV and sd:/wiisend.txt say why.')
    conn.settimeout(120)
    failed = 0
    if a.saves:
        conn.sendall(f'SAVES {a.saves[:4]}\n'.encode())
        if keep(conn, line(conn), into) != 'KEPT' or not os.path.isdir(into):
            print('  nothing found to copy', flush=True)
    for f in a.files:
        name = os.path.basename(f)
        dest = (a.to or 'sd:/ROMS/DS').rstrip('/') + '/' + name
        size = os.path.getsize(f)
        print(f'{name} ({size / 1048576:.0f} MB) -> {dest}', flush=True)
        conn.sendall(f'FILE {size} {crc_of(f):08x} {dest}\n'.encode())
        reply = keep(conn, line(conn), into)
        if reply == 'SEND':
            with open(f, 'rb') as src:
                conn.sendfile(src)
            reply = line(conn)
        print('  ' + ('already on the card' if reply == 'HAVE' else reply), flush=True)
        failed += reply.startswith('ERR')
    conn.sendall(b'END\n')
    conn.close()
    return 1 if failed else 0

if __name__ == '__main__':
    sys.exit(main())

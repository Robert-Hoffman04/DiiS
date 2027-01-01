#!/usr/bin/env python3
"""The Wii from this PC (a test tool, not part of DiiS). The Wii has to be in the Homebrew Channel.

  wii.py put FILE...  [--to sd:/FOLDER]   .nds and .gba go to sd:/ROMS/DS. A DS ROM with a new header CRC takes its
                                          DiiS saves along; what it replaces has them copied to the PC first
  wii.py get sd:/PATH...                  files or whole folders, into hw-runs/wii_saves/<time>/ (or --into DIR)
  wii.py saves CODE                       a game's saves, the installed DiiS and config.ini (AZEE: Phantom Hourglass)
  wii.py ls [sd:/FOLDER]    df    rm [-r] sd:/PATH    mv sd:/FROM sd:/TO    mkdir sd:/FOLDER
  wii.py shell                            stays connected: the commands above, one per line on stdin (or a FIFO); exit ends
  wii.py run FILE.dol|.zip [args...]      send a program to run (a .zip installs an app)
  wii.py diis FOLDER                      a DiiS with its menus under remote control: tools/harness-control/remote
Options before the command: --wii IP (or $WII_IP), --port N, --no-launch (agent started by hand: Dolphin).
It ends when the PC is done; no button on the Wii stops it."""
import argparse, os, shlex, socket, subprocess, sys, time, zlib

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
WIILOAD = os.path.join(os.environ.get('DEVKITPRO', '/opt/devkitpro'), 'tools/bin/wiiload')

class Fail(Exception):
    pass

def crc_of(path):
    c = 0
    with open(path, 'rb') as f:
        while d := f.read(1 << 20):
            c = zlib.crc32(d, c)
    return c

def my_address(wii):
    probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    probe.connect((wii, 9))
    return probe.getsockname()[0]

def wiiload(wii, *args):
    if subprocess.run([WIILOAD, *args], env={**os.environ, 'WIILOAD': f'tcp:{wii}'}, stdout=subprocess.DEVNULL,
                      timeout=300).returncode:
        sys.exit(f'could not reach the Homebrew Channel at {wii}')

class Wii:
    def __init__(self, a):
        dol = os.path.join(HERE, 'agent.dol')
        if not a.no_launch and not os.path.isfile(dol):
            sys.exit('no agent.dol: run build.sh')
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(('0.0.0.0', a.port))
        srv.listen(1)
        if not a.no_launch:
            wiiload(a.wii, dol, my_address(a.wii), str(a.port))
        srv.settimeout(90)
        print('waiting for the Wii...', flush=True)
        try:
            self.c, _ = srv.accept()
        except TimeoutError:
            sys.exit('the Wii never connected; nothing was changed on it. The TV and sd:/wiisend.txt say why.')
        self.c.settimeout(120)
        self.listing = None
        self.into = a.into or os.path.join(ROOT, 'hw-runs/wii_saves', time.strftime('%Y%m%d_%H%M%S'))

    def line(self):
        b = b''
        while not b.endswith(b'\n'):
            c = self.c.recv(1)
            if not c:
                sys.exit('the Wii closed the connection')
            b += c
        return b[:-1].decode('utf-8', 'replace')

    def say(self, text):
        self.c.sendall(text.encode() + b'\n')

    def reply(self):
        """Takes the listing lines and files that come before an answer; returns the answer."""
        n = 0
        while True:
            r = self.line()
            if r.startswith('E '):
                _, kind, size, name = r.split(' ', 3)
                if self.listing is not None:
                    self.listing.append((kind, name))
                    continue
                print(f'{"" if kind == "d" else size:>12}  {name}{"/" if kind == "d" else ""}')
            elif r.startswith('KEEP '):
                _, size, name = r.split(' ', 2)
                self.take(int(size), name)
                n += 1
            else:
                break
        if n:
            print(f'  {n} files copied to {os.path.relpath(self.into)}', flush=True)
        return r

    def take(self, left, name):
        parts = [p for p in name.split('/') if p not in ('', '.', '..', 'sd:')] or ['sd']
        path = os.path.join(self.into, *parts)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, 'wb') as f:
            while left:
                d = self.c.recv(min(left, 65536))
                if not d:
                    sys.exit('the Wii closed the connection during a copy: nothing was replaced')
                f.write(d)
                left -= len(d)

    def put(self, f, to):
        if not os.path.isfile(f):
            raise Fail(f'no such file: {f}')
        if not to and not f.lower().endswith(('.nds', '.gba')):
            raise Fail(f'{f}: say where with --to sd:/FOLDER')
        name = os.path.basename(f)
        dest = (to or 'sd:/ROMS/DS').rstrip('/') + '/' + name
        size = os.path.getsize(f)
        print(f'{name} ({size / 1048576:.0f} MB) -> {dest}', flush=True)
        self.say(f'FILE {size} {crc_of(f):08x} {dest}')
        r = self.reply()
        if r == 'SEND':
            with open(f, 'rb') as src:
                self.c.sendfile(src)
            r = self.reply()
        print('  ' + ('already on the card' if r == 'HAVE' else r), flush=True)
        if r.startswith('ERR'):
            raise Fail(r)

    def ask(self, line):
        self.say(line)
        r = self.reply()
        if r.startswith('ERR'):
            print(f'  {line}: {r}', flush=True)
        return r

    def remove_tree(self, path):
        if not path.startswith('sd:/') or path.rstrip('/') in ('sd:', 'sd:/apps', 'sd:/DiiS', 'sd:/ROMS'):
            raise Fail(f'rm -r {path}: not a folder to remove whole')
        self.listing = []
        r = self.ask(f'LS {path}')
        entries, self.listing = self.listing, None
        if r.startswith('ERR'):
            return
        for kind, name in entries:
            if kind == 'd':
                self.remove_tree(f'{path}/{name}')
            else:
                self.ask(f'RM {path}/{name}')
        self.ask(f'RM {path}')

    def command(self, words):
        op, args = words[0], words[1:]
        if op == 'rm' and args[:1] == ['-r']:
            for a in args[1:]:
                self.remove_tree(a.rstrip('/'))
            return
        to = None
        if '--to' in args:
            i = args.index('--to')
            to = ''.join(args[i + 1:i + 2])
            args = args[:i] + args[i + 2:]
        if op == 'put' and args:
            for f in args:
                self.put(f, to)
            return
        one = {'ls': ('LS', args or ['sd:/']), 'get': ('GET', args), 'saves': ('SAVES', [a[:4] for a in args]),
               'rm': ('RM', args), 'mkdir': ('MKDIR', args), 'df': ('DF', [''])}
        if op == 'mv' and len(args) == 2:
            lines = [f'MV {args[0]}\t{args[1]}']
        elif op in one and one[op][1]:
            lines = [f'{one[op][0]} {a}'.rstrip() for a in one[op][1]]
        else:
            raise Fail('what? (wii.py --help)')
        for l in lines:
            self.say(l)
            r = self.reply()
            if r != 'OK':
                print('  ' + r.removeprefix('OK '), flush=True)
            if r.startswith('ERR'):
                raise Fail(r)

    def end(self):
        self.say('END')
        self.c.close()

def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--wii', default=os.environ.get('WII_IP', '192.168.0.79'))
    p.add_argument('--port', type=int, default=4310)
    p.add_argument('--into')
    p.add_argument('--no-launch', action='store_true')
    p.add_argument('command', nargs=argparse.REMAINDER)
    a = p.parse_args()
    if not a.command:
        p.error('no command')
    op, rest = a.command[0], a.command[1:]
    if op == 'run' and rest:
        wiiload(a.wii, os.path.abspath(rest[0]), *rest[1:])
        return 0
    if op == 'diis' and len(rest) == 1:
        remote = os.path.join(ROOT, 'tools/harness-control/remote')
        out = os.path.abspath(rest[0])
        os.makedirs(out, exist_ok=True)
        dol = os.path.join(out, 'remote.dol')
        subprocess.run([os.path.join(remote, 'build.sh'), dol, my_address(a.wii)], check=True)
        server = subprocess.Popen([sys.executable, os.path.join(remote, 'remote.py'), out])
        time.sleep(1)
        wiiload(a.wii, dol)
        print(f'commands: write lines to {out}/cmd (up down left right a b x y plus home, shot NAME, stop)', flush=True)
        return server.wait()
    wii = Wii(a)
    failed = 0
    try:
        if op == 'shell':
            for line in sys.stdin:
                words = shlex.split(line)
                if words[:1] in (['exit'], ['end']):
                    break
                if words:
                    try:
                        wii.command(words)
                    except Fail as e:
                        print(e, flush=True)
                    print('ready', flush=True)
        else:
            wii.command(a.command)
    except Fail as e:
        print(e)
        failed = 1
    wii.end()
    return failed

if __name__ == '__main__':
    sys.exit(main())

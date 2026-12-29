#!/usr/bin/env python3
"""Сборка iLook для очков XREAL One Pro. Нужен только zig (brew install zig).

  ./build.py            сервер ilook (статический) и клиент xreal_plex (glibc 2.25) -> dist/
  ./build.py --host     сервер под этот компьютер -> dist/ilook-host (для тестов)
  ./build.py --asan     то же с AddressSanitizer и UBSan
"""
import argparse
import concurrent.futures
import hashlib
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent
BEAR = ROOT / 'third_party/bearssl'
KBD = ROOT / 'third_party/xreal-kbd'
SERVER = [ROOT / 'server' / f for f in ('ilook.c', 'json.c', 'net.c', 'stream.c')]
CLIENT = [ROOT / 'client' / f for f in ('main.c', 'plex.c', 'ui.c', 'osd.c', 'keys.c')] + [KBD / 'kbd.c']
BEAR_SRC = sorted((BEAR / 'src').rglob('*.c'))
WARN = ['-Wall', '-Wextra', '-Werror']


def build(cc, sources, flags, link, out):
    """sources: (file, extra flags); compiled in parallel"""
    with tempfile.TemporaryDirectory() as td:
        def one(job):
            i, (src, extra) = job
            obj = Path(td) / f'{i}.o'
            subprocess.run([*cc, *flags, *extra, '-c', str(src), '-o', str(obj)], check=True)
            return str(obj)
        with concurrent.futures.ThreadPoolExecutor() as pool:
            objs = list(pool.map(one, enumerate(sources)))
        out.parent.mkdir(exist_ok=True)
        subprocess.run([*cc, *link[0], *objs, *link[1], '-o', str(out)], check=True)
    print(f'{out.relative_to(ROOT)}  {out.stat().st_size} bytes  md5 {hashlib.md5(out.read_bytes()).hexdigest()}')


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--host', action='store_true')
    p.add_argument('--asan', action='store_true')
    p.add_argument('--zig', default='zig')
    p.add_argument('--cc', default='cc', help='компилятор для --host и --asan')
    a = p.parse_args()
    base = ['-std=gnu17', '-O2', f'-I{BEAR}/inc', f'-DBUILD_EPOCH={int(time.time())}LL']
    bear = [(s, [f'-I{BEAR}/src', '-w']) for s in BEAR_SRC]
    server = [(s, WARN) for s in SERVER] + bear
    if a.host or a.asan:
        san = ['-g', '-O1', '-fsanitize=address,undefined', '-fno-omit-frame-pointer'] if a.asan else []
        build([a.cc], server, base + san, (san, ['-lpthread']), ROOT / 'dist' / ('ilook-asan' if a.asan else 'ilook-host'))
        return
    if not (KBD / 'kbd.c').exists():
        sys.exit('нет клавиатуры: git submodule update --init')
    build([a.zig, 'cc', '-target', 'aarch64-linux-musl', '-mcpu=cortex_a53'], server, base,
          (['-static', '-s'], ['-lpthread']), ROOT / 'dist/ilook')
    # очки: glibc 2.25; getentropy появился в ней же, поэтому только /dev/urandom
    build([a.zig, 'cc', '-target', 'aarch64-linux-gnu.2.25', '-mcpu=cortex_a53'],
          [(s, WARN + [f'-I{KBD}', f'-I{ROOT}/client', '-DBR_USE_GETENTROPY=0', '-DBR_USE_URANDOM=1']) for s in CLIENT] +
          [(s, f + ['-DBR_USE_GETENTROPY=0', '-DBR_USE_URANDOM=1']) for s, f in bear], base,
          (['-s', '-Wl,-rpath,/lib:/usr/lib'], ['-ldl', '-lm', '-lpthread']), ROOT / 'dist/xreal_plex')


if __name__ == '__main__':
    main()

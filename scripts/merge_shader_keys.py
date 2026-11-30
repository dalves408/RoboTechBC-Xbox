"""Grows the combiner shader key list shipped with the game (installer/shader_keys.bin) from players' logs and key files.

    python -I scripts/merge_shader_keys.py <run log, shader_keys_local.bin, folder or .zip> [...] [--base installer/shader_keys.bin] [--out <file>]

A folder is searched for .log, .txt and .bin files (a folder of downloaded RecompLauncher reports or issue
attachments); a .zip is read the same way without unpacking it.

The game keeps every combiner shader it meets as a key in shader_cache\\shader_keys_local.bin, builds the shipped list
and its own at startup (src/rbx_d3d11.c, rc_keys_start), and writes into its run log every key this PC has that the
shipped list lacks, one "[SHADER-KEY] RBK1 <base64>" line each. RecompLauncher attaches the run log to a report, so
those logs carry the shaders players met. This reads any number of logs and key files, drops duplicates and keys from
a build with another key layout, and writes the base list followed by the new keys in the order first seen.

To seed the list: delete shader_cache\\shader_keys_local.bin, play through the missions, then run this on that file.

A key is the register-combiner state a pixel shader is generated from (Nv2aCombiner, per-draw constants zeroed).
No paths, names or hardware details. Same idea as the Halo 2 and Hunter builds' shader key lists.
"""
import argparse
import base64
import io
import re
import struct
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
MAGIC = b'RBXSHKY1'
HEADER = struct.Struct('<8sII')  # magic, sizeof(Nv2aCombiner), reserved
LINE_TAG = '[SHADER-KEY] RBK1 '
# Written after the key lines at each start (src/rbx_d3d11.c, rc_keys_start).
SUMMARY = re.compile(r'\[SHADER-KEYS\] (\d+) shaders? built here .*\((\d+) in this log; key (\d+) bytes\)')


def read_list(path, data=None):
    """(key size, [key bytes]) from a key file."""
    data = path.read_bytes() if data is None else data
    if len(data) < HEADER.size or data[:8] != MAGIC:
        sys.exit(f'{path}: not a shader key list')
    _, size, _ = HEADER.unpack_from(data)
    if size == 0:
        sys.exit(f'{path}: damaged header')
    body = data[HEADER.size:]
    if len(body) % size:
        print(f'{path}: {len(body) % size} trailing bytes ignored (an interrupted write)')
    return size, [body[i:i + size] for i in range(0, len(body) - len(body) % size, size)]


def read_log(path, data=None):
    """The keys in a log's [SHADER-KEY] lines."""
    keys = []
    text = path.read_bytes() if data is None else data
    with io.StringIO(text.decode('utf-8', errors='replace')) as f:
        for line in f:
            m = SUMMARY.search(line)
            if m and int(m.group(1)) > int(m.group(2)):
                print(f'{path}: the log holds {m.group(2)} of the {m.group(1)} keys that PC has; '
                      'ask for its shader_cache/shader_keys_local.bin for the rest')
            at = line.find(LINE_TAG)
            if at < 0:
                continue
            try:
                raw = base64.b64decode(line[at + len(LINE_TAG):].strip(), validate=True)
            except ValueError:
                print(f'{path}: a damaged [SHADER-KEY] line skipped')
                continue
            if raw:
                keys.append(raw)
    return keys


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('inputs', nargs='+', type=Path, help='run logs (.log) and/or key files (.bin)')
    ap.add_argument('--base', type=Path, default=ROOT / 'installer' / 'shader_keys.bin',
                    help='the current list (default installer/shader_keys.bin); its keys come first')
    ap.add_argument('--out', type=Path, help='where to write (default: the base list)')
    args = ap.parse_args()

    def sources():
        """(name, suffix, bytes) for each input file, folders and zips opened."""
        for path in args.inputs:
            if path.is_dir():
                for f in sorted(path.rglob('*')):
                    if f.is_file() and f.suffix.lower() in ('.log', '.txt', '.bin', '.zip'):
                        yield from expand(f)
            else:
                yield from expand(path)

    def expand(path):
        if path.suffix.lower() != '.zip':
            yield path, path.suffix.lower(), path.read_bytes()
            return
        with zipfile.ZipFile(path) as z:
            for name in z.namelist():
                suffix = Path(name).suffix.lower()
                if suffix in ('.log', '.txt', '.bin'):
                    yield Path(f'{path}!{name}'), suffix, z.read(name)

    size, base = read_list(args.base) if args.base.is_file() else (None, [])
    merged, seen = [], set()
    for key in base:
        if key not in seen:
            seen.add(key)
            merged.append(key)
    print(f'{args.base}: {len(base)} keys' if base else f'{args.base}: none yet')

    added = 0
    for path, suffix, data in sources():
        if suffix == '.bin':
            if data[:8] != MAGIC:
                continue   # some other .bin in a report folder
            list_size, keys = read_list(path, data)
        else:
            keys = read_log(path, data)
            if not keys:
                continue
            list_size = len(keys[0]) if keys else size
        if size is None:
            size = list_size
        keys = [k for k in keys if len(k) == size]
        if list_size != size:
            print(f'{path}: from a build with another key layout, skipped')
            continue
        new = sum(1 for k in keys if k not in seen)
        for key in keys:
            if key not in seen:
                seen.add(key)
                merged.append(key)
        added += new
        print(f'{path}: {len(keys)} keys, {new} new')

    if size is None:
        sys.exit('no keys found, and no list to take the layout from')
    out = args.out or args.base
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(HEADER.pack(MAGIC, size, 0) + b''.join(merged))
    print(f'{out}: {len(merged)} keys ({added} new)')


if __name__ == '__main__':
    main()

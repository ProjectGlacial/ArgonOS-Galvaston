#!/usr/bin/env python3
"""Applies fixes.json to the libndk_translation 37.2 r08 files in a vendor folder.

    apply_ndk_fixes.py vendor/pc-ndk-local

For each library in fixes.json, the file in <folder>/system/lib64 must have either the
original sha256 (it is patched) or the patched sha256 (nothing to do). Any other content
stops the run before a single byte is written. The original is kept once as
<folder>/<library>.orig-37.2r08, outside system/ so the build never installs it.
"""
import hashlib
import json
import os
import sys
from pathlib import Path

TABLE = Path(__file__).with_name('fixes.json')
BACKUP_SUFFIX = '.orig-37.2r08'


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def build_patched(name, data, entry):
    patched = bytearray(data)
    for patch in entry['patches']:
        offset = patch['offset']
        old, new = bytes.fromhex(patch['old']), bytes.fromhex(patch['new'])
        found = bytes(patched[offset:offset + len(old)])
        if found != old:
            raise SystemExit('%s %#x (%s): expected %s, found %s' % (name, offset, patch['what'],
                                                                    old.hex(), found.hex()))
        patched[offset:offset + len(new)] = new
    if sha256(patched) != entry['sha256_out']:
        raise SystemExit('%s: the result does not have the expected sha256' % name)
    return bytes(patched)


def save_backup(folder, name, data, entry):
    backup = folder / (name + BACKUP_SUFFIX)
    if backup.exists():
        if sha256(backup.read_bytes()) != entry['sha256_in']:
            raise SystemExit('%s exists with other content' % backup)
        return
    backup.write_bytes(data)


def write_atomically(path, data):
    temporary = path.with_name(path.name + '.tmp')
    temporary.write_bytes(data)
    os.chmod(temporary, path.stat().st_mode)
    os.replace(temporary, path)


def plan_library(folder, name, entry):
    path = folder / 'system' / 'lib64' / name
    if not path.exists():
        raise SystemExit('%s is missing' % path)
    data = path.read_bytes()
    current = sha256(data)
    if current == entry['sha256_out']:
        return None
    if current != entry['sha256_in']:
        raise SystemExit('%s: unknown sha256 %s (this table is for 37.2 r08)' % (path, current))
    return path, data, build_patched(name, data, entry)


def main():
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    folder = Path(sys.argv[1])
    table = json.loads(TABLE.read_text())
    # Check every library first, so a bad one leaves the folder untouched.
    plans = {name: plan_library(folder, name, entry) for name, entry in table.items()}
    for name, plan in plans.items():
        if plan is None:
            print('%s: already patched' % name)
            continue
        path, data, patched = plan
        save_backup(folder, name, data, table[name])
        write_atomically(path, patched)
        print('%s: %d patches, sha256 %s' % (name, len(table[name]['patches']), table[name]['sha256_out']))


if __name__ == '__main__':
    main()

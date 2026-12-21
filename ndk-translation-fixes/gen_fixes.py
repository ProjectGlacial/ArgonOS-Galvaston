#!/usr/bin/env python3
"""Builds fixes.json: the byte patches for two bugs in libndk_translation 37.2 r08.

Run it on the untouched binaries (it needs objdump):

    gen_fixes.py vendor/pc-ndk-local/system/lib64 > fixes.json

Fix 1, narrow-return: the JNI and proxy trampolines store a jboolean/jbyte/jchar/jshort (or a C
bool/uint8/int16/uint16) result with a 1- or 2-byte store into the guest's x0 slot, so bits 8..63
(or 16..63) keep the JNIEnv* the guest passed in x0. Each store is replaced by a short jump into
the int3 padding between functions, where a cave extends the value to 64 bits (zero-extension for
unsigned types, sign-extension for jbyte/jshort/GLshort), stores all of x0 and jumps back. When no
padding is within reach of a rel8 jump, a rel32 detour also carries the instructions it overwrote.

Fix 2, shrl-fold: x86_64::InsnFolding::NewInsnFromTwoImmediatesOperation folds a 32-bit SHRL of two
constants as uint32(imm1 >> n) instead of uint32(imm1) >> n. One 64-bit shr becomes a 32-bit one.
"""
import hashlib
import json
import re
import struct
import subprocess
import sys
from pathlib import Path

BRIDGE = 'libndk_translation.so'

# JNIEnv vtable slot -> (function, extension). The trampolines of Call<T>Method and Call<T>MethodV
# go through Call<T>MethodA, so the A slots cover all three.
JNI_SLOTS = {0x58: ('IsAssignableFrom', 'z8'), 0xc0: ('IsSameObject', 'z8'),
             0x100: ('IsInstanceOf', 'z8'), 0x720: ('ExceptionCheck', 'z8')}
NARROW_TYPES = (('Boolean', 'z8'), ('Byte', 's8'), ('Char', 'z16'), ('Short', 's16'))
for first_slot, pattern in ((0x128, 'Call%sMethodA'), (0x218, 'CallNonvirtual%sMethodA'),
                            (0x3a8, 'CallStatic%sMethodA')):
    for index, (type_name, ext) in enumerate(NARROW_TYPES):
        JNI_SLOTS[first_slot + 0x18 * index + 0x10] = (pattern % type_name, ext)
for index, (type_name, ext) in enumerate(NARROW_TYPES):
    JNI_SLOTS[0x300 + 8 * index] = ('Get%sField' % type_name, ext)
    JNI_SLOTS[0x490 + 8 * index] = ('GetStatic%sField' % type_name, ext)

# Proxy functions whose narrow result is not an unsigned 8-bit type.
PROXY_EXT = {'AFont_getWeight': 'z16', 'glGetStageIndexNV': 's16'}

EXTEND = {'z8': b'\x0f\xb6\xc0',        # movzbl %al,%eax
          's8': b'\x48\x0f\xbe\xc0',    # movsbq %al,%rax
          'z16': b'\x0f\xb7\xc0',       # movzwl %ax,%eax
          's16': b'\x48\x0f\xbf\xc0'}   # movswq %ax,%rax
STORE_X0 = b'\x48\x89\x03'              # mov %rax,(%rbx)
NARROW_STORE = {8: b'\x88\x03', 16: b'\x66\x89\x03'}
NORETURN = ('__stack_chk_fail', 'abort', '__android_log_assert')

SHRL_FOLD = dict(offset=0x45945f, old='48d3ea', new='d3ea90',
                 what='InsnFolding::NewInsnFromTwoImmediatesOperation, case Shrl: shr %cl,%rdx -> shr %cl,%edx')
SHRL_FOLD_CONTEXT = (0x45945c, '80e11f48d3ea')  # and $0x1f,%cl; shr %cl,%rdx


def disassemble(path):
    out = subprocess.run(['objdump', '-d', '-w', str(path)], capture_output=True, text=True,
                         check=True).stdout
    insns = []
    for line in out.splitlines():
        match = re.match(r'\s+([0-9a-f]+):\t([0-9a-f ]+)\t(.*)', line)
        if match:
            size = len(match.group(2).split())
            insns.append((int(match.group(1), 16), size, re.sub(r'\s+', ' ', match.group(3).strip())))
    return insns


def find_branch_targets(insns):
    targets = set()
    for _, _, text in insns:
        match = re.match(r'(?:j\w+|call|loop\w*) ([0-9a-f]+)\b', text)
        if match:
            targets.add(int(match.group(1), 16))
    return targets


def find_padding(insns):
    """int3 runs after an instruction that never falls through: free space for caves."""
    gaps = []
    index = 1
    while index < len(insns):
        if insns[index][2] != 'int3':
            index += 1
            continue
        previous = insns[index - 1][2]
        end = index
        while end < len(insns) and insns[end][2] == 'int3':
            end += 1
        ends_flow = previous.startswith(('ret', 'jmp ', 'ud2')) or (
            previous.startswith('call ') and any(name in previous for name in NORETURN))
        if ends_flow:
            gaps.append([insns[index][0], insns[end - 1][0] + 1])
        index = end
    return gaps


def find_section(path, name):
    out = subprocess.run(['readelf', '-SW', str(path)], capture_output=True, text=True, check=True).stdout
    for match in re.finditer(r'\]\s+(\S+)\s+\S+\s+([0-9a-f]+)\s+([0-9a-f]+)\s+([0-9a-f]+)', out):
        if match.group(1) == name:
            return int(match.group(3), 16), int(match.group(4), 16)
    raise SystemExit('%s: no %s' % (path, name))


def find_function_start(data, address):
    while data[address - 1] != 0xcc:
        address -= 1
    return address


def find_proxy_name(path, data, function):
    """The proxy libraries list (name, thunk) pairs in .data.rel.ro."""
    offset, size = find_section(path, '.data.rel.ro')
    words = [struct.unpack_from('<Q', data, offset + i)[0] for i in range(0, size, 8)]
    for index, word in enumerate(words):
        if word != function:
            continue
        for near in (index - 1, index + 1):
            if 0 <= near < len(words) and 0 < words[near] < len(data):
                name = data[words[near]:data.find(b'\0', words[near])].decode(errors='replace')
                if re.fullmatch(r'[A-Za-z_]\w{2,}', name):
                    return name
    raise SystemExit('%s: no name for the thunk at %#x' % (path, function))


def find_narrow_returns(path, data, insns):
    by_address = {address: (size, text) for address, size, text in insns}
    sites = []
    for index, (address, _, text) in enumerate(insns[:-1]):
        if not text.startswith('call'):
            continue
        site, _, store = insns[index + 1]
        match = re.match(r'mov %(al|ax),\(%rbx\)$', store)
        if not match:
            continue
        width = 8 if match.group(1) == 'al' else 16
        function = find_function_start(data, site)
        prologue = [by_address[a][1] for a in sorted(by_address) if function <= a < site]
        if 'mov %rsi,%rbx' not in prologue:
            raise SystemExit('%s %#x: %%rbx is not the guest register file' % (path.name, site))
        slot = re.match(r'call \*(0x[0-9a-f]+)\(%r\w+\)$', text)
        if slot:
            name, ext = JNI_SLOTS[int(slot.group(1), 16)]
        else:
            name = find_proxy_name(path, data, function)
            ext = PROXY_EXT.get(name, 'z8')
        if (width == 8) != (ext in ('z8', 's8')):
            raise SystemExit('%s %#x: %s stores %d bits, extension %s' % (path.name, site, name, width, ext))
        sites.append(dict(site=site, width=width, name=name, ext=ext))
    return sites


def fits_rel8(distance):
    return -128 <= distance <= 127


def take(gap, size):
    start = gap[0]
    gap[0] += size
    return start


def plan_near(gaps, site, back, pieces):
    """rel8 path: everything in one gap, or one piece per gap chained by rel8 jumps."""
    nearest = sorted(gaps, key=lambda gap: abs(gap[0] - site))[:60]
    whole = b''.join(pieces)
    for gap in nearest:
        size = len(whole) + 2
        if gap[1] - gap[0] >= size and fits_rel8(gap[0] - (site + 2)) and fits_rel8(back - (gap[0] + size)):
            return [(take(gap, size), whole)]
    first, second = len(pieces[0]) + 2, len(pieces[1]) + 2
    for gap_a in nearest:
        if gap_a[1] - gap_a[0] < first or not fits_rel8(gap_a[0] - (site + 2)):
            continue
        for gap_b in nearest:
            if gap_b is gap_a or gap_b[1] - gap_b[0] < second:
                continue
            if fits_rel8(gap_b[0] - (gap_a[0] + first)) and fits_rel8(back - (gap_b[0] + second)):
                return [(take(gap_a, first), pieces[0]), (take(gap_b, second), pieces[1])]
    return None


def write_near(data, original, site, old_size, back, plan):
    patches = []
    for index, (cave, code) in enumerate(plan):
        target = plan[index + 1][0] if index + 1 < len(plan) else back
        blob = code + b'\xeb' + (target - (cave + len(code) + 2)).to_bytes(1, 'little', signed=True)
        patches.append((cave, blob))
    jump = b'\xeb' + (plan[0][0] - (site + 2)).to_bytes(1, 'little', signed=True)
    patches.append((site, jump + b'\x90' * (old_size - 2)))
    return patches


def plan_detour(gaps, targets, insns_at, site, old_size, pieces, name):
    """rel32 path: the store plus the next instructions (5 bytes or more) move into the caves."""
    moved = []
    covered = old_size
    address = site + old_size
    ends_flow = False
    while covered < 5:
        size, text = insns_at[address]
        relative = re.match(r'(?:j\w+|call|loop\w*) [0-9a-f]+\b', text)
        if address in targets or '%rip' in text or relative or text.startswith('call'):
            raise SystemExit('%s %#x: cannot move "%s"' % (name, address, text))
        moved.append((address, size))
        covered += size
        address += size
        if text.startswith('ret') or text.startswith('jmp *%'):
            ends_flow = True
            break
    return moved, covered, ends_flow


def write_detour(data, original, gaps, site, covered, chunks, ends_flow):
    tail = 0 if ends_flow else 5
    back = site + covered
    nearest = sorted(gaps, key=lambda gap: abs(gap[0] - site))
    whole = b''.join(chunks)
    single = next((gap for gap in nearest if gap[1] - gap[0] >= len(whole) + tail), None)
    pieces = [(single, whole)] if single else []
    if not single:
        used = set()
        for index, chunk in enumerate(chunks):
            need = len(chunk) + (tail if index == len(chunks) - 1 else 5)
            gap = next((g for g in nearest if id(g) not in used and g[1] - g[0] >= need), None)
            if gap is None:
                raise SystemExit('%#x: no padding left for the detour' % site)
            used.add(id(gap))
            pieces.append((gap, chunk))
    starts = [gap[0] for gap, _ in pieces]
    patches = []
    for index, (gap, chunk) in enumerate(pieces):
        last = index == len(pieces) - 1
        cave = gap[0]
        if last and ends_flow:
            blob = chunk
        else:
            target = back if last else starts[index + 1]
            blob = chunk + b'\xe9' + (target - (cave + len(chunk) + 5)).to_bytes(4, 'little', signed=True)
        take(gap, len(blob))
        patches.append((cave, blob))
    jump = b'\xe9' + (starts[0] - (site + 5)).to_bytes(4, 'little', signed=True)
    patches.append((site, jump + b'\x90' * (covered - 5)))
    return patches


def build_narrow_returns(path, data):
    original = bytes(data)
    insns = disassemble(path)
    insns_at = {address: (size, text) for address, size, text in insns}
    gaps = find_padding(insns)
    targets = find_branch_targets(insns)
    patches = []
    for site in find_narrow_returns(path, original, insns):
        address = site['site']
        old_size = len(NARROW_STORE[site['width']])
        if original[address:address + old_size] != NARROW_STORE[site['width']]:
            raise SystemExit('%s %#x: unexpected store bytes' % (path.name, address))
        pieces = [EXTEND[site['ext']], STORE_X0]
        plan = plan_near(gaps, address, address + old_size, pieces)
        if plan:
            written = write_near(data, original, address, old_size, address + old_size, plan)
        else:
            moved, covered, ends_flow = plan_detour(gaps, targets, insns_at, address, old_size, pieces,
                                                    site['name'])
            chunks = pieces + [original[a:a + s] for a, s in moved]
            written = write_detour(data, original, gaps, address, covered, chunks, ends_flow)
        what = '%s (%s) store at %#x' % (site['name'], site['ext'], address)
        for offset, blob in written:
            if offset != address and original[offset:offset + len(blob)] != b'\xcc' * len(blob):
                raise SystemExit('%s %#x: cave is not padding' % (path.name, offset))
            data[offset:offset + len(blob)] = blob
            patches.append(dict(fix='narrow-return', offset=offset, old=original[offset:offset + len(blob)].hex(),
                                new=blob.hex(), what=what if offset == address else 'cave for ' + what))
    return patches


def build_shrl_fold(data):
    start, context = SHRL_FOLD_CONTEXT
    if bytes(data[start:start + len(context) // 2]).hex() != context:
        raise SystemExit('%s: the Shrl fold is not where 37.2 r08 has it' % BRIDGE)
    offset = SHRL_FOLD['offset']
    data[offset:offset + 3] = bytes.fromhex(SHRL_FOLD['new'])
    return [dict(fix='shrl-fold', **SHRL_FOLD)]


def main():
    folder = Path(sys.argv[1])
    table = {}
    for path in sorted(folder.glob('*.so')):
        original = path.read_bytes()
        data = bytearray(original)
        patches = build_narrow_returns(path, data)
        if path.name == BRIDGE:
            patches += build_shrl_fold(data)
        if not patches:
            continue
        table[path.name] = dict(sha256_in=hashlib.sha256(original).hexdigest(),
                                sha256_out=hashlib.sha256(data).hexdigest(),
                                patches=sorted(patches, key=lambda patch: patch['offset']))
    json.dump(table, sys.stdout, indent=1)
    sys.stdout.write('\n')


if __name__ == '__main__':
    main()

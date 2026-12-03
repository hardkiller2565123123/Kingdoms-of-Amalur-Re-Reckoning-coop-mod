"""Execute native objective readers; script VM/resource/string services are mocked.

Does not launch the game, mutate saves, or validate actual quest script execution.
"""
import hashlib
import struct
from pathlib import Path
import pefile
from unicorn import Uc, UC_ARCH_X86, UC_MODE_32, UC_HOOK_CODE
from unicorn.x86_const import *

exe = Path('D:/SteamLibrary/steamapps/common/Kingdoms of Amalur Re-Reckoning/koa.exe')
assert hashlib.sha256(exe.read_bytes()).hexdigest() == '16a400f6e8fc10dbe446a9e57717de9fbe975ef17c004f4ca405e2e4e09cb314'
u = Uc(UC_ARCH_X86, UC_MODE_32)
u.mem_map(0x400000, 0x2000000)
u.mem_write(0x400000, pefile.PE(str(exe)).get_memory_mapped_image())
u.mem_map(0x4000000, 0x40000)
stage, tasks, scope, manager, vtable = (0x4000000, 0x4001000, 0x4002000, 0x4003000, 0x4004000)
stack, stop = 0x403f000, 0x4010000
names, reads, results, references = {}, [], {}, []

def w(a, v): u.mem_write(a, struct.pack('<I', v & 0xffffffff))
def r(a): return struct.unpack('<I', u.mem_read(a, 4))[0]
def ret(pop=0, value=0):
    sp = u.reg_read(UC_X86_REG_ESP)
    u.reg_write(UC_X86_REG_EAX, value & 0xffffffff)
    u.reg_write(UC_X86_REG_EIP, r(sp))
    u.reg_write(UC_X86_REG_ESP, sp + 4 + pop)
def string(a):
    b = bytearray()
    while u.mem_read(a, 1) != b'\0':
        b.extend(u.mem_read(a, 1)); a += 1
    return b.decode('ascii')
def hook(uc, address, size, data):
    sp, cx = u.reg_read(UC_X86_REG_ESP), u.reg_read(UC_X86_REG_ECX)
    if address in (0x4011000, 0x4011010):
        assert r(sp + 4) == 12
        references.append(1 if address == 0x4011000 else -1)
        ret(4)
    elif address == 0xAB47E0:
        # This is a VM accessor with RET 0: the three stacked arguments
        # belong to the following AB3440 call, not to this function.
        ret(0, 0x4006000)
    elif address == 0xAB3440:
        assert cx == 0x4006000 and r(r(sp + 8)) == 12
        name = names[r(sp + 12)]
        reads.append(name)
        value = results.get(name)
        if value is not None: w(r(sp + 4), value)
        ret(12, 1 if value is None else 0)  # zero means successful lookup
    elif address == 0xAF4D70:
        names[cx] = string(r(sp + 4)); ret(16, cx)
    elif address == 0xAF3640:
        out, left, right = r(sp + 4), r(sp + 8), r(sp + 12)
        names[out] = names[left] + names[right]; ret(0, out)
    elif address == 0xAF2060: ret()
u.hook_add(UC_HOOK_CODE, hook)

def call(address, index):
    w(stack, stop); w(stack + 4, index)
    u.reg_write(UC_X86_REG_ESP, stack); u.reg_write(UC_X86_REG_ECX, stage)
    u.emu_start(address, stop, count=10000)
    assert u.reg_read(UC_X86_REG_EIP) == stop
    assert u.reg_read(UC_X86_REG_ESP) == stack + 8
    return u.reg_read(UC_X86_REG_EAX)

w(stage + 0x34, 2); w(stage + 0x38, tasks); w(stage + 0x44, scope)
w(scope + 8, 12); w(0x19f4d34, manager); w(manager, vtable)
w(vtable + 0xa4, 0x4011000); w(vtable + 0xa8, 0x4011010)
w(0x19fb9c0, 0x4005000); w(0x4005000 + 0xc, 0x4006000)
names[tasks + 8], names[tasks + 0x18 + 8] = 'wolves', 'relics'
w(tasks + 0x14, 3); w(tasks + 0x18 + 0x14, 7)
assert string(0x172f03c) == 'current_state.'

for index, needed in [(0, 3), (1, 7), (2, 0), (-1, 0)]:
    assert call(0xFAF010, index) == needed
for values, expected, expected_reads in [
    ({'wolves': 0, 'current_state.wolves': 8}, 0, ['wolves']),
    ({'wolves': 2}, 2, ['wolves']),
    ({'current_state.wolves': 4}, 4, ['wolves', 'current_state.wolves']),
    ({}, 0, ['wolves', 'current_state.wolves']),
]:
    results.clear(); results.update(values); reads.clear(); references.clear()
    assert call(0xFC3F70, 0) == expected
    assert reads == expected_reads and references == [1, -1]
for value, complete in [(0, False), (2, False), (3, True), (9, True), (-1, False)]:
    results.clear(); results['wolves'] = value
    assert bool(call(0xFC40B0, 0) & 255) == complete
for index in (-1, 2):
    reads.clear(); references.clear()
    assert call(0xFC3F70, index) == 0
    assert call(0xFC40B0, index) & 255 == 1
    assert not reads and not references
results.clear(); results['relics'] = 6
assert call(0xFC3F70, 1) == 6
assert not (call(0xFC40B0, 1) & 255)
print('PASS native objective readers: 0x18 stride, required counts, direct/fallback script lookup, successful zero, missing variables, signed completion, bounds, balanced scope refs and RET 4')
print('Script VM, strings and resource services mocked; no objective writes or live gameplay tested.')

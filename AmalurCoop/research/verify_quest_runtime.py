"""Read-only native quest binding/list ABI research; engine services mocked."""
import hashlib
import struct
from pathlib import Path
import pefile
from unicorn import Uc, UC_ARCH_X86, UC_MODE_32, UC_HOOK_CODE
from unicorn.x86_const import *

exe = Path('D:/SteamLibrary/steamapps/common/Kingdoms of Amalur Re-Reckoning/koa.exe')
assert hashlib.sha256(exe.read_bytes()).hexdigest() == '16a400f6e8fc10dbe446a9e57717de9fbe975ef17c004f4ca405e2e4e09cb314'
u = Uc(UC_ARCH_X86, UC_MODE_32); u.mem_map(0x400000, 0x2000000)
u.mem_write(0x400000, pefile.PE(str(exe)).get_memory_mapped_image())
u.mem_map(0x4000000, 0x40000)
manager, active, completed, out, handleptr = 0x4000000, 0x4002000, 0x4003000, 0x4004000, 0x4005000
stack, stop = 0x403f000, 0x4010000
names, bindings = {}, {}
refs = {12:1,87:0}
refresh = []

def w(a, v): u.mem_write(a, struct.pack('<I', v & 0xffffffff))
def r(a): return struct.unpack('<I', u.mem_read(a, 4))[0]
def ret(pop=0, value=0):
    sp = u.reg_read(UC_X86_REG_ESP)
    u.reg_write(UC_X86_REG_EAX, value & 0xffffffff)
    u.reg_write(UC_X86_REG_EIP, r(sp)); u.reg_write(UC_X86_REG_ESP, sp + 4 + pop)
def string(a):
    b = bytearray()
    while u.mem_read(a, 1) != b'\0': b.extend(u.mem_read(a, 1)); a += 1
    return b.decode('ascii')
def hook(uc, address, size, data):
    sp, cx = u.reg_read(UC_X86_REG_ESP), u.reg_read(UC_X86_REG_ECX)
    if address == 0xAF4D70: names[cx] = string(r(sp + 4)); ret(16, cx)
    elif address == 0xAA8540:
        desc = r(sp + 4)
        assert r(sp + 8) == r(desc + 12)
        bindings[names[desc]] = r(desc + 12); ret(12)
    elif address == 0xAB0460: ret(4)
    elif address in (0xAF2060, 0x11BD91A): ret()
    elif address == 0xA71E80:
        handle = r(sp + 4)
        ret(8, {12:0x4006000,87:0x4007000}.get(handle,0))
    elif address in (0x4011000,0x4011010):
        handle = r(sp + 4)
        refs[handle] += 1 if address == 0x4011000 else -1
        ret(4)
    elif address in (0xFE75E0,0xFECD60): refresh.append((address,cx)); ret()
u.hook_add(UC_HOOK_CODE, hook)
def call(address, this, args=()):
    w(stack, stop)
    for i, v in enumerate(args): w(stack + 4 + i * 4, v)
    u.reg_write(UC_X86_REG_ESP, stack); u.reg_write(UC_X86_REG_ECX, this)
    u.emu_start(address, stop, count=10000)
    assert u.reg_read(UC_X86_REG_EIP) == stop
    assert u.reg_read(UC_X86_REG_ESP) == stack + 4 + len(args) * 4
    return u.reg_read(UC_X86_REG_EAX)

call(0xEBF8D0, manager)
for name in ('can_start_quest','is_quest_active','load_quest','start_quest','stop_quest',
             'get_num_active_quests','get_num_completed_quests','get_active_id','get_completed_id',
             'is_quest_completed','get_current_quest','set_current_quest','set_no_current_quest'):
    print(f'{name}: {bindings[name]:08X}')
assert bindings['is_quest_active'] == 0xE681D0
assert bindings['is_quest_completed'] == 0xE69540
assert bindings['start_quest'] == 0xE68EA0
assert bindings['get_current_quest'] == 0xE9CB30
assert bindings['set_current_quest'] == 0xE69980
assert bindings['get_stage'] == 0xE65610 and bindings['set_stage'] == 0xE65A60
w(manager + 0xb8, active); w(manager + 0xbc, 2)
w(manager + 0xe8, completed); w(manager + 0xec, 1)
w(active, 12); w(active + 4, 87); w(completed, 93)
assert call(0xFAEF00, manager) == 2 and call(0xFAEF10, manager) == 1
for function, expected in [(0xFB81D0,[12,87,0]),(0xFB8200,[93,0,0])]:
    for i, value in enumerate(expected):
        assert call(function, manager, (out,i)) == out and r(out) == value
    call(function, manager, (out,0xffffffff)); assert r(out) == 0
for handle in (0,12,87,93,99):
    w(handleptr,handle)
    assert bool(call(0xFC39E0,manager,(handleptr,)) & 255) == (handle in (12,87))
    assert bool(call(0xFC3A20,manager,(handleptr,)) & 255) == (handle == 93)
print('PASS native quest registration, active/completed counts, bounds, membership, RET 4/8; no quest mutations')
w(0x19F4E14,manager); w(manager,0x4008000)
w(0x4008000+0xa4,0x4011000); w(0x4008000+0xa8,0x4011010)
w(manager+0x13c,12); w(handleptr,87)
assert bytes(u.mem_read(0xFED340,11)) == bytes.fromhex('5355568bf18b863c010000')
call(0xFED340,manager,(handleptr,))
assert r(manager+0x13c) == 87 and refs == {12:0,87:1}
assert refresh == [(0xFE75E0,0x4006000),(0xFECD60,0x4006000),(0xFE75E0,0x4007000),(0xFECD60,0x4007000)]
refresh.clear(); w(handleptr,0); call(0xFED340,manager,(handleptr,))
assert r(manager+0x13c) == 0 and refs == {12:0,87:0}
assert refresh == [(0xFE75E0,0x4007000),(0xFECD60,0x4007000)]
print('PASS native tracked-quest replacement/clear: balanced resource references, old/new refresh calls and RET 4; callbacks mocked')
w(0x4006000+0x38,2); w(0x4006000+0x3c,0x4009000)
w(0x4009000+0x24,3); w(0x4009000+0x48+0x24,9); w(handleptr,12)
assert bytes(u.mem_read(0xFAEEA0,9)) == bytes.fromhex('8b4424048b0083f802')
for index, expected in [(0,3),(1,9),(2,0xffffffff),(0xffffffff,0xffffffff)]:
    w(0x4006000+0x78,index)
    assert call(0xFAEEA0,manager,(handleptr,)) == expected
w(handleptr,99); assert call(0xFAEEA0,manager,(handleptr,)) == 0xffffffff
w(handleptr,0); assert call(0xFAEEA0,manager,(handleptr,)) == 0xffffffff
print('PASS native quest stage ID: index bounds, 0x48 stage stride, +24 authored ID, missing/unloaded -> -1; RET 4')

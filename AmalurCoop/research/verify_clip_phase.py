"""Execute native clip seek/loop bookkeeping, with catalog/frame lookup mocked.

Stops before bone sampling; does not run C++ hooks or change the installed game.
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
u.mem_map(0x4000000, 0x20000)
clip, metadata, stack, stop = 0x4000000, 0x4001000, 0x401f000, 0x4010000

def w(a, v): u.mem_write(a, struct.pack('<I', v & 0xffffffff))
def r(a): return struct.unpack('<I', u.mem_read(a, 4))[0]
def ret(value, pop=0):
    sp = u.reg_read(UC_X86_REG_ESP)
    u.reg_write(UC_X86_REG_EAX, value)
    u.reg_write(UC_X86_REG_EIP, r(sp))
    u.reg_write(UC_X86_REG_ESP, sp + 4 + pop)

def hook(uc, address, size, data):
    if address == 0xC63940: ret(metadata)
    elif address == 0xC639E0: ret(1000)
    elif address == 0xC3B600: ret(7, 8)  # frame lookup; phase math is native
    elif address == 0xCE6D48: u.emu_stop()  # stop before bone sampling

u.hook_add(UC_HOOK_CODE, hook)
for looping, seek, onset, elapsed, offset, expected_phase, expected_loops in [
    (True, True, 10000, 250, 0, 250, 0),
    (True, True, 10000, 2250, 0, 250, 2),
    (True, True, 10000, 250, 200, 450, 0),
    (True, True, 10000, 2250, 200, 250, 2),
    (True, True, 0xfffffff0, 2250, 0, 250, 2),
    (False, False, 10000, 2250, 0, 1000, 0),
    # Seek mode recomputes the loop origin even for a non-looping clip.
    # It is not a general-purpose clamp-to-host-age operation for one-shots.
    (False, True, 10000, 2250, 0, 250, 0),
]:
    u.mem_write(clip, bytes(0x100))
    w(metadata + 0x78, 1000)
    w(clip + 0x34, 2); w(clip + 0x60, 0)
    w(clip + 0x48, onset); w(clip + 0x44, onset)
    w(clip + 0x50, offset); w(clip + 0x54, onset - offset)
    w(clip + 0x58, 1000); w(clip + 0x80, 8 if looping else 0)
    w(stack, stop); w(stack + 4, onset + elapsed)
    w(stack + 8, int(seek)); w(stack + 12, 0)
    u.reg_write(UC_X86_REG_ESP, stack); u.reg_write(UC_X86_REG_ECX, clip)
    u.emu_start(0xCE6B70, stop, count=10000)
    assert u.reg_read(UC_X86_REG_EIP) == 0xCE6D48
    assert (r(clip + 0x44) - r(clip + 0x54)) & 0xffffffff == expected_phase, (looping, onset, elapsed, offset, hex(r(clip+0x44)), hex(r(clip+0x54)))
    assert struct.unpack('<H', u.mem_read(clip + 0x7c, 2))[0] == expected_loops
    assert r(clip + 0x48) == onset
print('PASS native CE6B70 seek: loop phase/count, start offset, clock wrap, one-shot clamp; bone sampling not executed')

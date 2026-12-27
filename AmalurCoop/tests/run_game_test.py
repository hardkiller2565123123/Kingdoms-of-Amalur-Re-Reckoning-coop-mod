"""Run real koa.exe instances unattended on a separate, never-shown Windows desktop.

Nothing appears on the user's screen and focus is never taken. Saves are copied
first and compared afterwards. Only processes started here are ever stopped.
"""
import argparse, ctypes, ctypes.wintypes as w, hashlib, os, pathlib, shutil, sys, time
k = ctypes.WinDLL('kernel32', use_last_error=True); u = ctypes.WinDLL('user32', use_last_error=True)

class SI(ctypes.Structure):
    _fields_ = [('cb', w.DWORD), ('r', w.LPWSTR), ('desktop', w.LPWSTR), ('title', w.LPWSTR)] + \
        [(n, w.DWORD) for n in ('x', 'y', 'xs', 'ys', 'xc', 'yc', 'fill', 'flags')] + \
        [('show', w.WORD), ('cb2', w.WORD), ('r2', ctypes.c_void_p), ('i', w.HANDLE), ('o', w.HANDLE), ('e', w.HANDLE)]
class PI(ctypes.Structure):
    _fields_ = [('process', w.HANDLE), ('thread', w.HANDLE), ('pid', w.DWORD), ('tid', w.DWORD)]
u.CreateDesktopW.restype = w.HANDLE
u.CreateDesktopW.argtypes = [w.LPCWSTR, w.LPCWSTR, ctypes.c_void_p, w.DWORD, w.DWORD, ctypes.c_void_p]
k.CreateProcessW.argtypes = [w.LPCWSTR, w.LPWSTR, ctypes.c_void_p, ctypes.c_void_p, w.BOOL, w.DWORD,
                             ctypes.c_void_p, w.LPCWSTR, ctypes.POINTER(SI), ctypes.POINTER(PI)]
k.WaitForSingleObject.argtypes = [w.HANDLE, w.DWORD]; k.TerminateProcess.argtypes = [w.HANDLE, w.UINT]
k.GetExitCodeProcess.argtypes = [w.HANDLE, ctypes.POINTER(w.DWORD)]

def snapshot(folder):
    return {str(p.relative_to(folder)): hashlib.sha256(p.read_bytes()).hexdigest() for p in folder.rglob('*') if p.is_file()}

def launch(game, desktop, extra):
    env = {**os.environ, **extra}
    block = ctypes.create_unicode_buffer(''.join(f'{a}={b}\0' for a, b in sorted(env.items(), key=lambda e: e[0].upper())) + '\0')
    si = SI(); si.cb = ctypes.sizeof(si); si.desktop = desktop; pi = PI()
    exe = str(game / 'koa.exe')
    # unicode environment | below-normal priority, so the PC stays usable
    if not k.CreateProcessW(exe, ctypes.create_unicode_buffer(f'"{exe}"'), None, None, False, 0x400 | 0x4000,
                            block, str(game), ctypes.byref(si), ctypes.byref(pi)):
        raise ctypes.WinError(ctypes.get_last_error())
    return pi

def main():
    a = argparse.ArgumentParser()
    a.add_argument('--game', type=pathlib.Path, required=True)
    a.add_argument('--saves', type=pathlib.Path, required=True)
    a.add_argument('--backup', type=pathlib.Path, required=True, help='new folder for the save copy')
    a.add_argument('--roles', nargs='+', default=['host', 'join'])
    a.add_argument('--seconds', type=int, default=150)
    a.add_argument('--stagger', type=int, default=15)
    a.add_argument('--dump')
    a.add_argument('--slot', help='save slot id to load instead of the most recent')
    a.add_argument('--console', type=pathlib.Path, help='folder polled for <role>.lua commands; create <folder>/stop to end')
    a.add_argument('--scenario', action='store_true', help='run the built-in spawn/hit/kill scenario')
    a.add_argument('--until', help='stop early once every log contains this text')
    o = a.parse_args()
    shutil.copytree(o.saves, o.backup)
    before = snapshot(o.saves); assert before == snapshot(o.backup), 'save backup mismatch'
    name = f'AmalurCoopTest{os.getpid()}'
    desktop = u.CreateDesktopW(name, None, None, 0, 0x10000000, None)
    if not desktop: raise ctypes.WinError(ctypes.get_last_error())
    running = []
    try:
        for index, role in enumerate(o.roles):
            extra = {'AMALURCOOP_AUTOTEST': role}
            if o.console: extra['AMALURCOOP_TEST_DIR'] = str(o.console)
            if o.scenario: extra['AMALURCOOP_TEST_SCENARIO'] = '1'
            if o.slot: extra['AMALURCOOP_TEST_SLOT'] = o.slot
            if o.dump: extra['AMALURCOOP_TEST_DUMP'] = o.dump
            pi = launch(o.game, name, extra); running.append((role, pi, o.game / f'AmalurCoop-{pi.pid}.log'))
            print(f'{role} pid={pi.pid} log={running[-1][2]}', flush=True)
            if index + 1 < len(o.roles): time.sleep(o.stagger)
        end = time.monotonic() + o.seconds
        while time.monotonic() < end:
            time.sleep(1)
            if o.console and (o.console / 'stop').exists(): (o.console / 'stop').unlink(); break
            if any(k.WaitForSingleObject(p.process, 0) == 0 for _, p, _ in running): break
            if o.until and all(l.exists() and o.until in l.read_text('utf8', 'replace') for _, _, l in running): break
    finally:
        for role, pi, _ in running:
            code = w.DWORD(); k.GetExitCodeProcess(pi.process, ctypes.byref(code))
            if code.value == 259: k.TerminateProcess(pi.process, 0); print(f'{role}: still running at the end, stopped')
            else: print(f'{role}: EXITED EARLY code={code.value:#x}')
        for _, pi, _ in running: k.WaitForSingleObject(pi.process, 5000)
        after = snapshot(o.saves)
        changed = [n for n in set(before) | set(after) if before.get(n) != after.get(n)]
        for n in changed: # only what these processes wrote: put the originals back
            if n in before: shutil.copy2(o.backup / n, o.saves / n)
        assert all(snapshot(o.saves).get(n) == before[n] for n in before), f'restore saves by hand from {o.backup}'
        print('saves unchanged' if not changed else f'SAVES CHANGED AND RESTORED: {changed}; originals in {o.backup}')
main()

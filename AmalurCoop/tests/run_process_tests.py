"""Hidden two-process production UDP tests, optionally through an impaired relay.
Game services are fixture data. This does not launch koa.exe or verify gameplay.
"""
from pathlib import Path
import argparse, heapq, json, os, socket, subprocess, tempfile, threading, time

args = argparse.ArgumentParser()
args.add_argument('--impaired', action='store_true')
args.add_argument('--abrupt', action='store_true')
args.add_argument('--build-only', action='store_true')
args.add_argument('--no-build', action='store_true', help='reuse the executable, so modes can run in parallel')
options = args.parse_args()
root = Path(__file__).resolve().parents[1]
build = root / 'build/tests'
build.mkdir(parents=True, exist_ok=True)
if not options.no_build:
    vswhere = Path(os.environ['ProgramFiles(x86)'])/'Microsoft Visual Studio/Installer/vswhere.exe'
    installs = subprocess.run([str(vswhere), '-all', '-prerelease', '-products', '*', '-property', 'installationPath'],
        capture_output=True, text=True, check=True).stdout.splitlines()
    vcvars = [p for p in (Path(i)/'VC/Auxiliary/Build/vcvars32.bat' for i in installs) if p.exists()]
    if not vcvars: raise RuntimeError('No MSVC x86 toolchain found')
    compile_script = build / 'compile_process_tests.cmd'
    compile_script.write_text('@echo off\ncall "'+str(vcvars[0])+'" >nul\n'
        'cl /nologo /std:c++20 /EHsc /DWIN32_LEAN_AND_MEAN /DNOMINMAX /I../../src ../../tests/NetworkProcessTests.cpp /Fe:NetworkProcessTests.exe\n')
    subprocess.run(['cmd', '/c', str(compile_script)], cwd=build, check=True,
                   creationflags=subprocess.CREATE_NO_WINDOW)
if options.build_only: raise SystemExit(0)
run_dir = Path(tempfile.mkdtemp(prefix='amalur-process-test-'))
print('Results:', run_dir, flush=True)
host = subprocess.Popen([str(build/'NetworkProcessTests.exe'), 'host', str(run_dir)],
    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, creationflags=subprocess.CREATE_NO_WINDOW)
stop = threading.Event()
relay = None
thread = None
stats = dict(received=0, dropped=0, duplicated=0, delayed=0)
relay_errors = []
try:
    deadline = time.monotonic()+5
    while time.monotonic()<deadline:
        port_file = run_dir/'port.txt'
        if port_file.exists() and port_file.stat().st_size:
            port = int(port_file.read_text()); break
        if host.poll() is not None: raise RuntimeError('Host exited before binding')
        time.sleep(.02)
    else: raise TimeoutError('Host did not publish its port')
    client_port = port
    if options.impaired:
        relay = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        relay.bind(('127.0.0.1', 0)); relay.settimeout(.005)
        client_port = relay.getsockname()[1]
        def forward():
            client_address = None
            pending = []
            try:
                while not stop.is_set():
                    now = time.monotonic()
                    while pending and pending[0][0]<=now:
                        _, _, payload, target = heapq.heappop(pending)
                        relay.sendto(payload, target)
                    try: data, source = relay.recvfrom(65535)
                    except (socket.timeout, ConnectionResetError):
                        # Windows reports ICMP port-unreachable after the client
                        # closes its old socket during reconnect. Keep relaying.
                        continue
                    stats['received'] += 1
                    serial = stats['received']
                    if source == ('127.0.0.1', port): target = client_address
                    else:
                        client_address = source
                        target = ('127.0.0.1', port)
                    if target is None: continue
                    if serial % 7 == 0:
                        stats['dropped'] += 1; continue
                    if serial % 5 == 0:
                        heapq.heappush(pending, (now+.075, serial, data, target))
                        stats['delayed'] += 1
                    else: relay.sendto(data, target)
                    if serial % 11 == 0:
                        relay.sendto(data, target); stats['duplicated'] += 1
            except Exception as error: relay_errors.append(repr(error))
        thread = threading.Thread(target=forward)
        thread.start()
    client = subprocess.run([str(build/'NetworkProcessTests.exe'), 'client', str(run_dir), str(client_port)]+(['abrupt'] if options.abrupt else []),
        capture_output=True, text=True, timeout=45, creationflags=subprocess.CREATE_NO_WINDOW)
    host_output = host.communicate(timeout=45)[0].decode(errors='replace')
    result = dict(impaired=options.impaired, abrupt=options.abrupt, relay=stats, relay_errors=relay_errors,
                  client_exit=client.returncode, host_exit=host.returncode,
                  client_output=client.stdout+client.stderr, host_output=host_output)
    (run_dir/'results.json').write_text(json.dumps(result, indent=2))
    print(json.dumps(result, indent=2), flush=True)
    assert not relay_errors and client.returncode==0 and host.returncode==0
finally:
    stop.set()
    if thread: thread.join(timeout=2)
    if relay: relay.close()
    if host.poll() is None: host.terminate(); host.wait(timeout=5)

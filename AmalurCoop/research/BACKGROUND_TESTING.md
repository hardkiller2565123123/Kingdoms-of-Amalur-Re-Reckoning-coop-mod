# Background testing — 2026-10-29

Two separate Windows processes execute the production NetworkManager.cpp against real loopback UDP sockets. Game services are replaced by test data; koa.exe is not launched. Both processes run without visible windows or audio.

Run `python tests/run_process_tests.py` for the normal path, or append `--impaired` for a relay that drops every seventh datagram, duplicates every eleventh eligible datagram, and delays every fifth eligible datagram by 75ms, permitting reordering. Both runs build their test executable. Visual Studio 18 Insiders and Python are required by the current runner.

Both modes passed player transform, health/name snapshot, material-bearing appearance archive, and animation-message transfer in both directions. Client checks also passed NPC position/health/animation observations and a 121-record multipart quest journal. The client disconnects and reconnects; all client checks must pass again. Host verifies two distinct peer IDs and eventual removal after the final departure.

The successful impaired run processed 622 datagrams: 88 dropped, 48 duplicated, 107 delayed. Its relay recorded no errors. Raw results are in test-results/2026-10-29. An initial relay-only failure on Windows ICMP port-unreachable after client socket closure was corrected by allowing receive-side ConnectionResetError during reconnect. No production transport defect was identified by this pass.

Installed DLL matches the existing Release build: BC501635DDB6CC89E0602CFE54D02C97817976537F80783C0B3CA593AC125DC1. This pass changes tests, not the installed runtime.

Limits: successful packet exchange is not proof of live game rendering, all animation blends, NPC behavior, FPS, HUD placement, save loading, or quest completion/rewards. Quest journals are transported; general objective/reward progression is not implemented. Existing native/Lua fixtures use mocked services. Full two-instance gameplay verification remains outstanding because the available desktop input tool foregrounds its target, conflicting with the requested hidden testing.

Update 2026-12-26: hidden two-instance testing of the real game now works. See INSTANCE_AND_COMBAT_SYNC.md.

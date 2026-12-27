# Contributing

Testing, bug reports and pull requests are welcome.

## Building

You need Visual Studio 2026 with *Desktop development with C++*, the MSVC v145 toolset and a Windows SDK.

1. Open `AmalurCoop/AmalurCoop.sln`.
2. Select `Release | Win32`. The game is 32-bit, so x64 does not work.
3. Build. The first build downloads MinHook with `setup_dependencies.ps1`.
4. Copy `AmalurCoop/build/Release/DINPUT8.dll` next to `koa.exe`.

## Tests

Run these from the `AmalurCoop` folder. They do not start the game.

```
tests\run_tests.cmd
python tests\run_process_tests.py
python tests\run_process_tests.py --impaired
```

`tests/run_game_test.py` starts real copies of the game on a hidden desktop. Its test commands exist only in builds made with `AMALUR_TEST_HOOKS` defined. Never release such a build.

## Where things are

Everything is inside the `AmalurCoop` folder.

| Folder | Contents |
|---|---|
| `src/core` | Start-up, settings, logging and paths |
| `src/proxy` | The `DINPUT8.dll` stand-in the game loads |
| `src/engine` | Calls into the game and the per-frame hook |
| `src/network` | Connections, messages and the protocol |
| `src/player` | Finding, creating and updating players |
| `src/visual` | Appearance and animation sync |
| `src/world` | Enemies, villagers, doors and quests |
| `src/menu` | Main menu, pause menu and session features |
| `src/testing` | Test-only code, never in a release |
| `tests` | Automated tests |
| `research` | Notes and scripts from mapping the game |

## Code guidelines

- Keep changes focused, and keep existing features working.
- Name game addresses clearly, and note which game version you tested.
- Separate confirmed behaviour from guesses in the research notes.
- Check pointers before using them, and log around new game calls.
- Never call game functions from the network thread. Queue the work for the game thread.
- Raise the protocol version when a network message changes.

## Reports and pull requests

Include the game version, how many PCs and players were involved, who hosted, what you expected, what happened, and the relevant part of the `AmalurCoop-<number>.log` file.

Do not include game files, saves, compiled DLLs, IP addresses or account details.

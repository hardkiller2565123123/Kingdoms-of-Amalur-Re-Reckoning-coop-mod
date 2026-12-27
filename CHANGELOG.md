# Changelog

## Unreleased - Source clean-up

- Remove developer leftovers that did nothing in the released mod: debug console, memory scanner, research lab, record inspector and the unused combat scaler.
- Remove the `[Scaling]` settings and `AutoScanOnStartup` from `config.ini`. They never had any effect.
- Sort the source code into folders under `AmalurCoop/src`.
- Merge the duplicate documents and move the research notes into `AmalurCoop/research`.

## v0.2.0-beta - Four players, PvP and the host menu (protocol 26, 2026-12-27)

Every player needs this build; older versions are refused.

- Run with up to four players. Creating players and applying hits happened on the render thread while the game ran its scripts on another; with more than two players that corrupted the script engine and crashed the game within a minute. All of it now runs at the end of the main loop.
- PvP: the host can switch it on and off while playing (`[Session] PvP`, off by default). Works between host and guests and between two guests. Whoever is defeated gets up again after five seconds; wins are counted.
- Multiplayer entry at the top of the host's pause menu: player list with health, Go to, Bring Here, Kick, PvP, Player Names, Messages, Stop Hosting. Guests do not get it.
- Multiplayer is also the first entry of the main menu, and Host and Join offer New Character, Existing Character and Continue Last Save. A new character is connected from the start; the host can bring them over once they have a name.
- Respawn on the death screen, without loading a save.
- Travel to a player in any area, or bring them over.
- Messages when somebody joins, leaves, falls or is defeated.
- Friends no longer get the game's enemy label, stealth or finisher prompts. They show on the compass and the map with the game's own player arrow.
- Remember memory region checks for longer; they were repeated every frame.
- Fix friends turning invisible after travelling. Their physics body stayed where they first appeared, and the game pulled them back to it every frame.
- Fix being stuck on the ground with full health after a defeat. The mod now waits for the death screen before getting you up.
- Keep a friend hidden until their gear is on, so they no longer appear as a plain purple body for a moment.
- Bring Here inside the same area now puts players exactly next to you.
- Going to a friend, or being brought to one, now waits until your own area has completely loaded. Leaving Ysa a few seconds after arriving crashed the game.
- Fix a crash after many loading screens; the game only had room for two loading pictures at a time.
- Playing over the internet or a virtual LAN such as Radmin VPN: automatic search now asks on every network adapter, and the main menu has Friend's Address to type an address in. The host's pause menu shows Your Address.
- Tell a guest why they could not join: the game is full, or the versions differ.
- Friends and creatures move evenly on uneven connections. Movement is timed by the sender's clock and played back from a short buffer.
- Fix friends flickering for a frame between two animations.
- Fix friends flickering or going dark when they draw or put away a weapon. The mod rebuilt the whole body each time; it now moves the weapon. The change also shows up sooner.
- Send much less data for enemies and villagers.
- Wait 25 seconds after arriving somewhere before Go to or Bring Here leaves again. The game can crash when it has to leave an area earlier than that.

## World, enemy and combat sync (protocol 24)

Both players need this build; older versions are refused.

- Sync every spawned enemy on its own. Packs of the same enemy type used to be discarded as duplicates.
- Create creatures that only exist on the host in the client's world, and remove them again when the host's copy goes or the session ends. `[World] SpawnMissingEnemies=0` turns this off.
- Send client hits and kills to the host, so an enemy's health is shared both ways. Resent until acknowledged and applied once.
- Send doors and gates the client opens to the host.
- Stop a remote layered animation when it ends for its owner.
- Hold the client's local movement for host-driven creatures. They used to jump up to 1,500 units onto a local path for several seconds.
- Show a name and health bar above the other player.
- Apply damage a creature deals to the other player's copy to the real player.
- Give both players experience when either of them kills a creature. Each player rolls their own loot.
- Let the joining player follow the host's quest start, stage and completion, when both were at the same point before the change. Saves that differ are left alone.
- Keep the other player's copy when they walk out of range or rejoin, instead of creating a new one.
- Wait for the loading screen to finish before adding the other player, creatures or quest changes. Doing it earlier could leave the game stuck on "Loading...".
- Show armour the other player puts on. The new parts were attached without the use counts and scene the old ones had, so a player who changed gear lost everything but their head. Models neither game had loaded are now requested and kept until they are in use.
- Let a dead creature fall. The mod kept holding it, so enemies the host killed stayed standing for the other player with no health.
- Keep the physics body of a held creature where it is shown. It fell through the world meanwhile, which later pulled villagers out of the world and threw bodies thousands of units away.
- Stop counting bodies towards the limit of 24 created enemies.
- Send the leave message three times, so one lost packet no longer leaves a ghost player until the timeout.
- Add an unattended two-instance game test that runs hidden and cannot write saves.

Known limits: quests follow the host only, objective counters are not shared, and dialogue and area changes are not synced.

## 0.1.0 - Visible proxy prototype

- Added UDP host/client session support.
- Added local transform replication.
- Added direct remote proxy actor creation.
- Added visible remote position updates.
- Added F1 diagnostics and session controls.
- Published the project source with a clean repository layout.

## 0.2.5-player-context-snapshot — 2026-09-26

- Bumped the UDP protocol to v4 and added `PeerJoined` plus `PlayerSnapshot` packets.
- Clients now create Player 1 (the host) immediately after `Welcome`; the host immediately sends its latest transform/snapshot and the current peer roster to a joining client.
- Existing clients receive a roster event as soon as a new peer joins instead of waiting for later transform traffic.
- Added compact per-player snapshot state: definition handle, player setup value, component-presence flags, and revision. Raw process pointers are never serialized.
- Added stable per-peer engine Player-slot assignment independent of network player IDs.
- Added `PlayerContextRuntime`: it binds/activates a remote actor only when the game's `Player_Manager` already provides a safe non-local Player context and refuses to overwrite an occupied context.
- Corrected the earlier `F7A270` interpretation from the raw `DD15C0` assembly: `ECX` is the spawned actor runtime object after `playerContext+0x1EC` is resolved, while the one stack argument is `playerContext+0x2BC`. Remote proxies now replay that verified actor-runtime stage.
- Preserved the motion-freeze hotfix: no full actor-state/controller scans were reintroduced into the `D1D840` path.
- Added F1 diagnostics for snapshot revision, engine Player slot, Player-context binding, and `F7A270` state.
- Equipment/customization serialization remains disabled until the native equipment/appearance structures and signatures are proven.

## 0.2.4-motion-freeze-hotfix — 2026-09-26

- Removed every full actor-state/controller scan from the `sub_D1D840` motion hook path.
- Removed the unsafe `Local actor-state motion controller inferred` fallback that could adopt an unrelated controller and scan thousands of actor-state entries on the game thread.
- Local controller discovery now happens outside the hook through the verified Component 7 `+0x9C` handle path and is cached for constant-time pointer comparison.
- Moved motion network sends out of the hook into a bounded preallocated queue so the hook no longer waits on the network mutex or allocates memory.
- Limited incoming/outgoing motion processing per frame to prevent packet bursts from stalling rendering.
- Remote controller resolution now uses only Component 7 `+0x9C`; full-table fallback scanning is disabled.

## 0.2.3-full-dump-alignment — 2026-09-26

- Rechecked the project against the previously supplied complete IDA dump instead of treating the latest small paste as the only source.
- Removed speculative actor-state activation calls to `CCC6C0`, `CCC7A0`, and `F57E10`; those were not proven as the player-proxy activation sequence. The verified engine registration path through `FC6170 -> F86E20 -> FD66F0 -> FD5ED0` remains intact.
- Renamed the runtime diagnostic from actor-state "activation" to actor-state "resolved" so the UI reports only what is actually verified.
- Updated research notes: no repeat IDA/F5 export is currently required because the earlier dump set already covers the relevant executable code.

## 0.2.2-assembly-fix — 2026-09-26

> Historical note: the `F7A270` interpretation in this section was superseded by 0.2.5 after the exact `DD15C0` resolve-and-call sequence was recovered.

- Corrected the proxy post-spawn path from the supplied raw IDA assembly.
- Removed the invalid `F7A270(proxyRuntimeObject, setupValue)` call. `F7A270` expects a player-context-owned object layout after the real local-player binding vtable calls, not a generic actor runtime pointer.
- Kept the verified `FC6170` spawn, Component 6 `F6A660`, Component 7 vtable `+0x34` initialization, and actor-state diagnostics.
- Reclassified Component 15 as a candidate visual component until the remaining constructor/finalizer assembly proves its role.
- Documented the exact remaining raw-disassembly targets; F5 pseudocode is not required.

## 0.2.1-cleanup — 2026-09-26

- Removed duplicate legacy project copies, Visual Studio cache files, user files, and old build output.
- Removed the obsolete `AmalurCoopServer.exe` project and moved hosting into `NetworkManager` so the F1 **Host session** button hosts directly inside the game.
- Kept automatic LAN discovery and direct IP joining on the same UDP protocol.
- Added host-side player assignment, packet relay, timeout handling, transforms, motion events, and ping handling.
- Rate-limited failed automatic proxy spawning to prevent repeated actor creation from hammering the game.
- Cached remote motion controllers and throttled the expensive fallback actor-state scan.
- Changed the runtime-record inspector to refresh only when requested instead of rescanning every second.
- Reduced the solution to the active Win32 `DINPUT8` project and removed stale hard-coded build paths.
- Updated project files for Visual Studio 2026 / MSVC v145.

The bright purple/magenta proxy is still an appearance-initialization research issue, not considered solved by this cleanup.

## 0.2.0-research — 2026-09-25

- Replaced remote-player creation through `sub_FC6220` with the verified player-style `sub_FC6170 -> sub_F86E20` spawn path.
- Added player definition/descriptor resolution from the live local player.
- Mirrored the player path's separate persistent actor handle (`B4C080 -> A70B80`) instead of passing zero into `FC6170`.
- Added remote-safe player post-spawn setup through Component 6, Component 7, `sub_F6A660`, and `sub_F7A270`.
- Added actor-state activation using Component 7 `+0x9C` and the verified actor-state manager path.
- Changed motion-controller resolution to use the verified actor-state table index first, with the older memory scan retained as a fallback.
- Added controller diagnostics for queue `+0x14` and values at `+0xA8`, `+0xAC`, and `+0xB4`.
- Added Component 7/15, actor-state, definition, and player-setup diagnostics to the F1 interface.
- Added `EngineRuntime` and `PlayerProxySpawner` modules and documented the verified proxy-spawn research.
- Expanded the Research Lab catalog with the newly identified player, actor-state, and motion functions.
- Restored the active D3D11 ImGui/Present game-thread pump in the Win32 project so queued proxy spawns and motion replay actually execute on the render thread.

The new path intentionally does not bind a remote actor into the real local player object. Per-peer equipment/customization replication is still future work.

## 0.1.0-prototype — 2026-07-17

- Added a Win32 `DINPUT8.dll` proxy loader.
- Added a Direct3D 11 ImGui interface toggled with F1.
- Added UDP host/join session support and transform exchange.
- Added verified local-player actor and Component 6 transform tracking.
- Added direct remote proxy actor creation from the local actor handle.
- Added network-driven proxy position updates through the game's transform setter.
- Added runtime, scanner, research, networking, and debugging panels.
- Published the first GitHub-ready open-source source package.

Known issue: the directly created proxy can render with bright magenta placeholder materials until appearance initialization is fully understood.

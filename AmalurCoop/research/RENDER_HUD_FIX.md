# Remote rendering and HUD bootstrap — 2026-10-25

The saved client log (26056) records one proxy spawn and continuing replication, not a repeated despawn loop. Visual flicker is not proven resolved by these logs.

RemotePlayerManager now publishes a copy of the corrected native C6 transform after frame-thread movement. F116B0 render callbacks can consume that copy on any thread; they no longer require the Present thread or invoke actor-position/rotation setters. Copies are guarded by the proxy mutex, stored in thread-local memory for the synchronous native consumer, and rejected for stale, disconnected, local, or reused actor identities. Native AC5560 copies through byte +2C, confirming a 0x30-byte transform value including flags. Native actor movement remains in the existing frame update.

Nameplate installation now retries from the naturally loaded player_hud_bars update callback. Main-menu updates can cease before gameplay UI initializes. The bootstrap leaves the original HUD update intact, requires no modules early, and waits for the existing installer readiness checks. Exact HUD chunk fingerprints: 20671 bytes / 8B74CBB3, or the packaged 20679 bytes / 40D16750. Original 15 child functions are preserved. Existing nameplate logic and ownership are retained.

Validation: Release Win32 build passed. Lua nameplate tests pass with no main-menu ticks after loading, including text, health, disconnect cleanup, and failure handling. HKS structure checks preserve the menu's 67 children and the HUD's 15 children. A compiled harness extracted the actual PrepareRenderMatrix implementation and verified main/worker threads, copy lifetime, stale/disconnected/local/reused identities with engine reads mocked. No live visual validation was performed in this pass; neither game process was running, and no windows were opened or foregrounded.

Installed DLL SHA256: EC4551516E3A8BCB01CADB0A39BAF1E2A3CEFBB494DADF888CB48B7BBD0F29E4. Previous DLL retained in test-backups/20261025-render-hud/DINPUT8-before.dll.

Remaining runtime checks: both sides retain visible proxies during movement and focus changes; HUD bootstrap loads the verified chunk; names and health display correctly; no loading/input regression. These changes do not establish complete animation, NPC, or quest synchronization.

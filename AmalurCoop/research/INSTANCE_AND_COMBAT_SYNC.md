# Spawned instances, combat and movement authority - 2026-12-26

Protocol 24. Verified with two real `koa.exe` instances (host + join over 127.0.0.1), not only fixtures.

## Native findings (IDA base 0x400000)

- Runtime object `+30` is the actor **type** key, not a unique name (`E35290` get_actor_sim_type). Every member of a pack shares it. The host names an instance with a hash of (type, handle); the client pairs by type + rig + distance and keeps the pair.
- `E423B0` create_actor: `stdcall (uint32* out, const uint32* type, float x, y, z, uint32 referenceHandle)`, RET 18h; yields 0 for an unknown type.
- `F32170` (thiscall on root+2238: handle, true): deferred destroy.
- `D24C80` (thiscall on actorState = controller-44: group, finish): stop a clip group.
- `FA5560` PartMotion::update, vtable+34, RET 4, runs on a **worker thread**. It keeps integrating movement queued before PartBehavior was held. Found with a hardware write watchpoint on location+24. It is now held under the same lease as PartBehavior.
- Saves go through ISteamRemoteStorage::FileWrite, so steam.exe writes the file. Loading a save can trigger an autosave (slot file `svd_fmt_2_0.sav`) seconds later.
- Title screen input queries: `EFAE00`, `EFAE10`. Continue: `main_menu.continue_last_save()`.
- Components: 1 combat/health, 4 animation, 6 location, 7 rendering, 10 item, 13 blocking (gate), 14 behavior, 15 physics.

## Live result (Dalentarth save, 60 synced actors, 34 spawned)

| Check | Result |
|---|---|
| Health samples equal on both sides | 3,182 of 3,182 |
| Base animation equal | 3,100 of 3,182 (differences are clip changes between samples) |
| Largest position gap, wandering creatures | 84 units (1,512 before the PartMotion hold) |
| Host-only creatures created on client | 2 of 2 |
| Client hit and kill applied on host | 2 of 2 |

The hit and kill in this first run were scripted through the native health calls. Real weapon swings were tested later, below.

## Later live results (protocol 24, same day)

| Check | Result |
|---|---|
| Joiner kills a wolf with real swings | same health on both sides at every sample; both players 500 to 510 XP |
| Host kills a bandit | both players 510 to 520 XP |
| Eight bandits killed by the host | dead on both sides; lootable: 1 for the host, 3 for the joiner (separate rolls) |
| Boss troll | 483 to 0 health on both sides |
| 52 shared villagers, animals and creatures | no health mismatch; median distance 0.0, largest 0.1 units |
| Walking, other player's copy vs. real position | mean error 4.1 and 6.0 units, largest 22.5 and 26.7; base clips always equal |
| Host quest stage 10 to 20 | joiner's journal, on-screen update and map marker followed |
| Leave and rejoin | both players visible again, health kept |
| Crates smashed by the host | gone for the joiner too |

## How it works

- XP is awarded only by the game script `check_for_xp(victim, killer)`. A death that arrives over the network has no local killer, so `ApplySharedDeath` reads `E39E80` (stdcall actor, player) and the HUD hook passes the value to the game's own XP functions.
- Loot flags, used by the test build only (stdcall handle): `E37C10` lootable, `E53C60` has loot, `E37B70` ready.
- `QuestFollow.h` decides which quest step to repeat, without touching the game. See QUEST_SYNC_MAPPING.md.

## Not verified or not done

- Gates in the live game (covered by fixtures).
- Quest start and completion in the live game (covered by unit tests; only a stage change was done live).
- The first time a creature type is met, it can appear 3 to 4 seconds late for the joiner while its files load.
- The layered-animation stop has not been observed live.
- Quest objective counters, quest progress made by the joiner, inventory, dialogue and area changes are not synced.

## Running the live test

Build with the test hooks (they are compiled out of a normal build), install that DLL, then:

    set CL=-DAMALUR_TEST_HOOKS
    MSBuild DINPUT8.vcxproj -p:Configuration=Release -p:Platform=Win32 -nr:false -p:OutDir=<folder>\\ -p:IntDir=<folder>\\
    python tests/run_game_test.py --game <game folder> --saves <save folder> --backup <new folder> --slot 1 --seconds 90
    python tests/compare_world_state.py <host log> <client log>

`-nr:false` matters: reused MSBuild nodes keep the old environment. The games run on a separate Windows desktop that is never shown. Reinstall the normal release DLL afterwards.

The test build can also record the game picture: write `<path>.mp4|<seconds>` to `<test folder>\host.rec` or `join.rec` (`TestRecorder.h`, no sound). None of this is in a normal build.

## Later findings from two-instance runs 43 to 48

- **Changed gear.** A replacement render part needs its use counts (`CCC6C0`/`CCC7A0`, +1D5/+1D6) and scene (`D70180`, +214). Without them it exists but is never drawn. Hold references to models that are already loaded too, or replacing the old tree unloads the ones both trees share.
- **Dead creatures.** Following has to stop at zero health on either side; otherwise the hold keeps the body standing. Bodies then fall locally, so their resting place can differ between players.
- **Physics body of a held creature.** `FA5560` -> `FA41D0` -> `F5E0B0`/`F5E310` copies the physics position (component 15, +1E0) back to the transform. The body kept falling while the update was held, so the first update after release moved villagers to z = -498500 and the game unloaded them. PartMotion's own suspension marks bit 0 of +68 and, on resume, calls `F3CC60(physics, transform+24)`. The hold now sets that mark and calls the same function each held update.
- Check: two fights beside the villagers, a troll fight and two clock jumps gave no drops on either side. Before the change the trap recorded several in one run.
- **Not explained:** in run 45 one breakable was broken only for the client and another only for the host.
- `TestCamera.h` (test builds only) places the camera for filming.

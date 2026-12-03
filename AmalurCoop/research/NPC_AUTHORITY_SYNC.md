# NPC animation and behavior authority, 2026-10-17

Source-only change. No DLL build, deployment, injection, or live gameplay test
was performed. Both peers need protocol **18**; packet size remains 1148 bytes.
See QUEST_SYNC_MAPPING.md for journal transport/shared tracking and its limits.

## Host replication roster (protocol 17)

The host now broadcasts its full selected persistent-actor set every 250 ms,
including an empty set. The list contains at most 128 nonzero unique stable
entity keys and is authenticated with the existing endpoint/session/connection
checks. It is an interest/authority roster, not proof of an actor's death.

Clients immediately discard older observations excluded by the roster. A late
actor update older than that roster cannot resurrect a removed entry. A newer
actor update survives an older reordered roster, and newer actor updates may
arrive before the next roster. Roster ordering uses the host's global sequence,
including wraparound and across spaces. All roster state resets on session
reset, host goodbye and timeout. Wrong-space lists are rejected.

On the frame thread, removal or expiry releases both behavior and render
leases. Rebinding an entity to a different local actor handle also releases
the old handle's leases. No original game NPC is destroyed when it leaves the
host's selected set. Dynamic NPC creation, death and actual despawn replication
remain separate unmapped work.

NetworkTests.cpp adds source cases for endpoint/connection/player rejection,
empty release, late actor packets, reordered roster/actor updates, duplicate and
zero keys, invalid lengths, the 128-key bound, serial wrap and reset. These
C++ cases have not been built/run, in accordance with the user's constraint.

## Follow-up after the reported live failure

The host/client logs showed 24 unambiguous actor matches but zero captured NPC
animation. The NPC controller lookup incorrectly dereferenced entry+44, which
is an embedded controller, not a pointer slot. Local player, remote player and
NPC lookup now share `ActorStateController`. Native D3FC20 emulation confirms
the LEA and RET 34h convention even when the first controller word is not a
pointer. This repairs the identified capture defect; gameplay is not verified.

Protocol 16 also carries bounded character names and current/maximum health
in player snapshots. Native player HUD windows display them above the actual
remote proxy position, hide off screen and remove on disconnect. This uses
the game's target-window asset, not ImGui. Lua fixtures exercise literal UTF-8
names, health changes, window reuse, disconnect/rejoin and lock contention
with mocked UI services. Network regression cases were added as source only;
they were not compiled. Unknown health is hidden and unknown names temporarily
show Player N. Native rendering and two-instance behavior still require testing.

## Implemented

- WorldActor now includes up to eight live animation tracks (836 bytes inside
  the existing VisualData payload). Stable rig/catalog/resource keys, selected
  variants, blend weights, speed, start offset, host group/start identity, and
  elapsed native playback ticks cross the wire. No process pointers do.
- Capture reads active clips, not just future queue onsets, so actors already
  animating when the client joins receive a baseline. Host capture is amortized
  over frames: at most 16 actors and a 2 ms soft budget per frame.
- Replay resolves each local controller from its persistent actor binding.
  First/new clip groups use the native consume path with a negative elapsed
  time offset; unchanged groups update weights and speed without restarting.
  Speculative local queue nodes are released through the native queue owner
  before matching/replaying host clips.
- A signature-checked hook gates PartBehavior's per-actor update only after
  animation replay succeeds. A valid controller/actor/space lease also blocks
  local animation queue consumption. Neither the global AI processor nor the
  player is suspended. Leases expire after 1500 ms; failed replay, unloading,
  empty host state and disconnect release control. Thread mismatch fails open.
- Client census retains all unambiguous local bindings rather than its own
  nearest 128, so it can match the host's selection. Host transport still caps
  selection at 128 nearby persistent actors. Lock contention no longer looks
  like an empty host world to the frame pump.
- Packet validation rejects invalid lengths, counts, duplicate tracks, bad
  variants/weights/speeds and invalid elapsed ages. Existing host authentication,
  session/connection checks, space matching and sequence checks still apply.

## Native evidence

### Living NPC health and stable blend identity

World capture sorts selected variants by variant ID while keeping each weight
paired with its variant. Equivalent blend sets no longer change identity just
because active clips were enumerated in another order. Source regression cases
cover reordered/sparse slots, weight pairing and idempotence; C++ remains unbuilt.

For matched NPCs, each new host observation now attempts living-health sync
after pose/animation work. EngineRuntime::ApplyLivingActorHealth revalidates the
local handle/object, requires positive current and target health and matching
maximums, and uses the native modify_health wrapper E397D0 with a signed delta.
It retains native world-state gating and notifications. There is no maximum
health field write, lethal update, resurrection, or repeated per-frame replay
of the same packet. It re-resolves the actor after notifications before reading
back health. Local players and remote proxies remain excluded by ReadActor.

`healthMatched` counts accepted observations already matching or successfully
corrected; `healthDeferred` includes dead actors, mismatched maximums, native
gating/failure and notification-driven changes. Different-level/scaled NPCs
still need stats authority. Client-origin damage/attacker attribution is not
forwarded to the host and full combat is not synchronized.

verify_health_mutation.py executes E397D0/F8FED0 for healing, nonlethal damage,
maximum clamp, signed-range boundaries, notification arguments, missing/inactive
components and wrapper world-state gates. Value/event/component services are
mocked. Both routines clean two stack arguments (RET 8). Negative deltas invoke
F6CA70 bookkeeping even without notifications. Zero-health transitions still
enter the death branch with notifications disabled, so that flag is not a
safe general-purpose replication bypass. Death cases stop before death handling;
corpse creation, loot, resurrection, save effects and live behavior are unverified.

### Continued source review and timing research

- Fixed the one-second player animation baseline refresh: it previously read
  current weights/speed into a copy but transmitted the old cached event.
  Refreshed samples now receive a fresh serial/timestamp and enter the bounded
  outgoing queue with the original generation check. A concurrent native onset
  wins; the older baseline cannot overwrite it. PlaybackStarted remains cleared
  by RefreshPlayingState, so a baseline is not presented as a new attack.
- NPC behavior and render leases now recheck the NPC's own raw space handle,
  not only the local player's space, before holding AI or correcting a pose.
  Switching Host/Client roles in the same area clears cached bindings and leases.
- Host `World capture` diagnostics distinguish controller, layout, group,
  variant, resource, catalog, mixed-group, validation, empty and exception
  failures. Counts are cumulative and logged at most once every five seconds.
  Static objects can legitimately contribute empty/controller failures.
- Mapped native CE6B70 timing: clip+44 is the evaluated clock, +48 the onset,
  +50 the initial offset, +54 the loop origin, +7C the loop counter, and +40
  the frame cursor. The seek branch recomputes loop origin even on non-looping
  clips. A 2250-tick seek into a 1000-tick one-shot yields phase 250, whereas
  normal advancement clamps to 1000. Calling this blindly for correction would
  wrap expired attacks instead of leaving them finished; it is not wired as a
  general drift-correction setter.
- `verify_clip_phase.py` executes that native path for loop phase/count, initial
  offsets, clock wrap and the one-shot distinction. Catalog/frame lookup is
  mocked and execution stops before bone sampling. Existing behavior/queue and
  committed-motion fixtures also pass. No C++ build or live verification.

Executable SHA256:
`16a400f6e8fc10dbe446a9e57717de9fbe975ef17c004f4ca405e2e4e09cb314`.
Addresses are IDA virtual addresses and are relocated at runtime.

- PartBehavior vtable `1756D24`, slot `+34` -> `F248B0`, thiscall RET 4.
  BehaviorProcessor `DA7090` resolves component 14 and dispatches this slot.
  The update evaluates behavior selection and invokes per-actor behavior jobs.
  Its cleanup slots are deliberately not used to suspend AI.
- Lua `set_next_behavior_update`, handler `E87450`, is a no-op in this binary.
- `CE6910` clears queued requests, calls cancellation callbacks, releases both
  optional resource references and frees nodes. Do not replace it with a raw
  queue-count write.
- Active clips: controller `+28/+2C`; tracks `+60/+64`, stride `5C`; final group
  from track `+38/+3C`. Clip catalog/resources `+34/+38/+3C`, start clock `+48`,
  start offset `+50`, group `+5C`, catalog index `+60`, variant `+64`, speed
  `+74`, weight `+78`, finished bit 1 at `+80`.
- `D1D030` receives controller+14, reads its +10 clock (controller+24), adds
  the supplied time offset and passes the result to `D0F380`. Thus a negative
  host elapsed age initializes a clip at the corresponding local-clock phase,
  including unsigned wrap. No wall-clock unit conversion is assumed.

## Validation and limits

### Census and actor lifetime corrections

The bounded host census now sorts actors with a resolvable animation controller
ahead of static renderables, then by distance within each class. Previously a
nearby set of static persistent objects could fill the 128-entry budget before
NPCs/animals. Static objects may still use spare capacity. Clients retain the
full unambiguous census. This is prioritization, not an increase in the 128-actor
limit, and a controller does not by itself prove an actor is an NPC.

Motion captures now carry their originating runtime object and local handle;
publication rejects a cached capture after that identity changes. Static
bindings skip expensive clip capture. Client pose caches also track runtime
object identity, clearing motion/render leases when a handle resolves to a new
object, when its persistent binding fails validation/disappears, or when its
pose expires. Empty host observation sets clear retry backoff as well. A change
of local character object resets the census even in the same space and role.

The existing native behavior/controller and committed-motion emulation fixtures
still pass after these source edits. They establish the controller layout and
native queue ABI, not the new C++ census/lifecycle branches. No C++ build or
live two-instance validation was performed for these corrections.

Python Unicorn fixtures passed for behavior vtable/RET 4/scheduling branches,
native queue cleanup and reference balance, negative playback-age calculation,
committed queue consumption, enqueue ABI, variants, and active clip fields.
Downstream engine services are mocked. These tests do not execute the C++ hooks.
NetworkTests.cpp has new source regressions for payload validation, ingress and
lock contention; it has **not** been compiled or run. `git diff --check` passed.

This is not complete world-state replication. It operates on matching, loaded,
persistent actors in the same space. Missing/dynamic actors are not spawned;
death/resurrection, loot, inventory, quest/script state and client damage events
are not replicated by this layer. Living health correction is limited as above.
Independently scheduled scripts and other AI processors have not
been mapped. Finished/removed secondary tracks and transition blends are not
fully reconciled. Snapshot sampling can miss short actions; elapsed phase does
not compensate for network latency or continuously correct clock drift.

Live verification needs both peers rebuilt/restarted: join while the shovel
NPC and animals are already moving; compare positions, clip choices and phase;
then leave/rejoin and change areas. Client logs should show `World authority`
with increasing `behaviorHeld`/`queuesCancelled`, plus `motionApplied` versus
`motionFailed` in `World observation`. Zero held behavior with successful replay
would require checking update-thread ownership or another behavior path, not
declaring all AI synchronized.


## 2026-10-25: worker callbacks and recovery

Saved client logs showed successful pose/motion applications but zero behaviorHeld and renderCorrections. The hooks required the Present thread, which excluded worker callbacks. Authority now publishes a separate mutex-protected identity/timestamp lease after successful animation replay. Behavior callbacks copy and validate it on their own thread; they never read the frame-owned playback map. Invalid/reused/local/out-of-space actors and leases older than 1500ms fall through to native AI. Replay failure, roster removal, and world reset revoke authority. Holding behavior calls the game's F23ED0 scheduler with 250ms (the same sleep path in F248B0), allowing native AI to resume after lease expiration instead of leaving it unscheduled. Animation queue mutation remains restricted to the existing replay thread.

NPC rendering now uses a copied 0x30-byte transform published after frame-thread pose application. Render callbacks validate identities and use a thread-local value on any thread, without native position setters or live C6 pointers. The renderCorrections counter now counts accepted host matrices, including unchanged poses. Native publication is requested only when position/facing changed.

Validation: Release Win32 build; compiled actual hook bodies via verify_authority_hooks.py (worker threads, scheduler/fallback, expiry, local/reused/space exclusion, copy lifetime, removal); production UDP suite; 1000 native visual ABI calls with runtime stack checks; native behavior/queue/position/committed-motion/clip-phase emulation fixtures. Engine services are mocked in hook/emulation fixtures. No game windows were opened and no live two-instance visual result is claimed. Complete quest progression, dynamic actor lifecycle, and all animation blends remain unfinished.


## 2026-10-29: initial alignment and reconnect isolation

The first valid host observation now places a matched persistent NPC directly at the host pose. Previously the first sample used the independently simulated client pose and a zero interpolation interval, producing no immediate alignment. Following samples retain exponential smoothing. Updates separated by more than 1500ms or displacement over 1500 world units snap instead of dragging actors through intervening geometry. Local players and remote proxies remain excluded by existing binding checks.

World pump reset now includes the explicit Join generation, so switching sessions without changing mode, space, or local character discards old bindings, poses, render leases, and motion authority before recapturing the census.

WorldApplicationTests.cpp includes the production WorldActorSync.cpp application loop, with native engine/network services mocked. It verifies first-sample placement, subsequent interpolation, large-jump snap, render matrix publication, motion/health dispatch, health sequence deduplication, authoritative empty roster vs contention, reused resource identities, stale data, player exclusion, and a same-world reconnect reset. Added to tests/run_tests.cmd, which now also supports the installed Visual Studio Insiders toolchain.

Release Win32 build, world application tests, production network suite, 1000-call visual ABI test, and compiled authority/render callback tests passed. DLL installed with backup at test-backups/20261029-world-alignment. This is not live two-instance verification. General world spawning/death, all animation blends, and quest objectives/rewards are still incomplete.

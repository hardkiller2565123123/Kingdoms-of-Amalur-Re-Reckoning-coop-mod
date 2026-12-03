# World observations and animation continuity — protocol 12

This source update is not built or live-tested. Both instances must use protocol 12.

## Animation changes

Committed onsets receive two additional transmissions, 50 ms apart. The retry queue is bounded to 64 events, inspects at most 16 per worker update, rejects events older than 250 ms, and clears on disconnect. Retries preserve animation serials so already-applied events do not restart clips.

The frame thread samples active clip weights and speed at 20 Hz. It validates track groups, catalog/hash, variants and resource keys before sending changed state. A compare-before-queue guard prevents sampled states overwriting a newer onset. Matching remote clips update in place; missing remote history starts a baseline using native consumption. Periodic resend requires the clip still to be active, avoiding stale finished attacks. Playback phase, track removal and complete graph transitions remain unfinished.

## Named world actors

WorldActorSync scans at most 128 registry slots with a 1 ms target budget per frame, pausing 500 ms between completed scans. It excludes the local player and active proxies, requires active transform/rendering components, and limits candidates to the local space. Area/table/count changes restart the scan. Censuses over 4096 candidates are discarded whole to avoid truncation hiding duplicate identities.

The native get_actor_name handler E790A0 reads actor+30 and passes it through AA1A30 as a typed script name. verify_actor_name.py executes these native instructions with script and registry services mocked. This confirms the field mapping, not cross-instance stability or uniqueness. Candidates may include scenery; NPC/enemy classification remains unmapped.

The host sends up to 128 observations with unique names, excluding every duplicated name. WorldActor packets carry space in DefinitionHandle, candidate name in MotionHash, and XYZ position. Packet size stays 1148 bytes. Sending is limited to four packets per worker update and 500 ms between rounds.

Clients require the authenticated host endpoint/session/connection, player ID 1, matching current area, finite coordinates and a newer sequence. Storage is capped at 256 and observations expire after three seconds. Disconnect clears observations. Client logs every five seconds report local/host candidate counts, unique matches and ambiguities.

**Observations are read-only.** No NPC/enemy actor is moved, damaged, spawned or destroyed by this feature. AI authority, stable identity verification, combat/health/death, loot and quests still need implementation. Expiring a network observation never destroys a game actor.

## Validation

Native committed-motion, queue ABI, actor-space and actor-name fixtures pass. NetworkTests.cpp contains new source tests for observation authority, area mismatch, ordering and finite coordinates. C++ tests have not been compiled or run. No DLL was built, deployed or launched.


## Subsequent source changes: protocol 13

The collector now enumerates persistent records instead of matching actor names. Script get_object E53470 uses the resource manager at [19FE9C4]+3994: A70B80 resolves an authored key to an index, A6DFB0 reads entries+18[index], and the record's +50 holds the local actor handle. The reverse key table at manager+6C is the layout used by A6FE10. Every captured key must round-trip through A70B80 to the exact enumerated index; unresolved records are excluded. No resource load or native world mutation is requested by capture. The key replaces the earlier name candidate in the existing packet field. Same-area and duplicate-key checks still apply. Dynamic/unregistered actors are not covered.

The health script reads were mapped: E390F0 returns active component 1 +48, and E39540 returns max(1, signed component 1 +4C). Both return zero for missing/inactive components. The collector validates current <= maximum and sends current/max health in ParameterA/B with FlagA bit 0 marking availability. Zero health with a positive maximum is a valid sample, not a missing actor. Unknown flags, negative health, invalid maximum and health above maximum are rejected. These are observations only: native modify_health E397D0 calls F8FED0, which triggers health/death events; copying those fields directly would bypass important game logic. Combat authority, damage events, death/respawn and actor classification are still unfinished.

verify_world_identity_health.py executes E53470/A70B80/A6DFB0/E331F0 with mocked hash probing and object validity; different local indices resolve the same authored key, absent key/object returns zero, and reference calls and stack cleanup balance. It also executes E390F0/E39540 for normal, zero, inactive/missing and maximum-clamping cases. This is native emulation, not a live cross-instance test.

Animation transport now maintains eight independent sequence counters. UDP reordering between tracks no longer makes an unrelated newer upper-body packet discard a locomotion update. The frame replay queue rechecks peer presence/loading/space before applying, so a stale connected proxy cannot accept old movement during cleanup. Source network tests cover cross-track reordering, duplicate suppression, health round-trip, zero health and malformed health samples. C++ tests remain unbuilt per request.


## Shared world-transform layer (protocol 14)

The latest source applies host position and quaternion facing to persistent actors already loaded in both worlds. This supersedes the read-only transform behavior described above; health remains observational. The frame-thread collector selects up to 128 nearest actors from a complete census, excluding the local player, active proxies, ambiguous keys and nonfinite positions. Cached bindings retain resource index and actor handle, and each capture/application repeats the key/index/handle check and local-space check before touching an actor. This can cover NPCs, animals and other objects that expose active components 6 and 7; it is not limited to NPC names.

Host poses refresh at 100 ms intervals. Changed actors are transmitted with up to eight packets per network update; unchanged actors receive a one-second refresh so stationary scenery does not consume every send slot. The send cursor survives publication of refreshed values. Client writes use round robin (at most 32 attempts and a target two-millisecond loop budget per frame), stop for observations older than 1500 ms, and smooth position/facing with a 100 ms exponential approach and shortest-sign normalized quaternion interpolation. Unchanged poses skip native work; failed native calls back off two seconds. Client logs include applied/failed counts.

The guarded native F5DD50 call sets C6 position and updates dirty state, derived matrices, relevant component callbacks and the spatial index. Facing is written to the established C6+34 quaternion before that rebuild. F3DBD0 publishes the rendering transform through its mapped RET-4 callback. verify_world_position.py executes F5DD50's real instructions with downstream services mocked, validating vector copy, dirty/rebuild/spatial callbacks, cached-position flags and RET 4. Existing visibility fixture covers the rendering callback ABI. Source tests cover valid/invalid world quaternions. No C++ build, deployment or live test was performed.

This is an initial movement/facing mirror, not a complete deterministic world simulation. Local AI and scripts remain enabled and can fight host corrections. Actor animation, AI authority, interactions, spawning/despawning, damage/death and cross-area loading still need their own replication. Dynamic actors absent from the persistent registry and actors outside the bounded nearest set are not covered. No single global synchronization switch has been identified.


## October 17 live-log correction pass (still protocol 14)

Client AmalurCoop-27608.log records 24 local/24 host actors, 24 unique matches, zero apply failures and 11520 position applications at 03:45:57.858. The screenshots still show diverging NPCs: successful native position calls did not establish visual or simulation authority. The same client records appearance revisions 18, 19, 21 and 22 between 03:45:51 and 03:45:58 with repeated animation-controller recovery. These observations supersede any inference that passing emulation tests meant live synchronization worked.

World actor leases now participate in the existing F116B0 render-transform hook after the remote-player path. A frame-thread-only cache validates handle, C6/C7 identity, local space and 1500 ms packet age before correcting the native C6 position/facing and selecting its derived matrix. It does not recursively publish C7; the existing hook recursion guard applies. The renderCorrections log counter measures how often local updates overwrote the authoritative pose before render publication. World unload/offline/area change and empty host state clear leases. This addresses the timing gap between Present-time correction and subsequent local simulation.

Player appearance is immediate initially; later changes require two identical one-second captures before triggering a visual revision. Pending keys are reset on session reset. This is a debounce, not a complete fix for transient archive fields; legitimate appearance changes may take about two seconds. Candidate logs include first changed byte and lengths for further mapping.

NPC animation/AI remains local and is NOT made identical by transform correction. No native AI suppression or speculative graph-state writes were added. Live visual authority and appearance stabilization still need verification. No build, DLL deployment or game launch was performed.

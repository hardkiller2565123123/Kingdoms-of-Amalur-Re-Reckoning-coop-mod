# World lifecycle and animation recovery — October 16

## Implemented in source (protocol 10)

Departing peers, including host shutdown/timeout as reported by the existing networking layer, now schedule native actor destruction on the frame thread. The script destroy_actor handler at E8ED30 resolves the actor via F23C10 and uses F32170(registry, handle, true). F32170 appends the handle to registry+34/count+38, suppresses duplicates, and returns with RET 8. The false branch invokes destruction immediately; the mod never uses it. Only tracked proxy handles are eligible; current local player and mismatched/reused identities are excluded. Failed native calls remain tracked for retry. Stale spawn requests are removed. Clearing the manual dummy no longer discards connected peer identities.

PlayerSnapshot now publishes definition=0, setup=0, flags=0 while the local world/runtime is unavailable. Previously capture stopped sending snapshots and left the old pose alive on peers. Loading snapshots clear received transforms, reject motion/transform updates until a newer loaded snapshot, and remove proxies through the same deferred despawn path. When the player is ready and sends a fresh position, its proxy can spawn again. Protocol 10 separates this meaning from older builds.

An animation recovery check runs at most four times a second. It validates the remote controller's bounded active-clip and track arrays. If every clip is finished (native clip+80 bit 1) and every queue is empty, it resolves and starts the rig's native default idle via the existing validated replay path. It does not restart an unfinished clip or replace a pending animation. This addresses empty controllers after appearance reloads/one-shot completion; it is not a full animation graph synchronization system.

## Evidence and checks

The October 16 log AmalurCoop-29056.log still shows repeated visual revisions 7/8/9 around 15:19:41–45. Each visual apply can replace the animation controller. Recovery covers the resulting empty-controller case; the remaining appearance-revision changes have not all been classified.

verify_despawn.py executes F32170 against the supplied executable, with only handle resolution mocked: deferred queue append, duplicate suppression, absent handle and RET 8 pass. verify_committed_motion.py and verify_queue_abi.py validate playback/queue ABI separately. NetworkTests.cpp adds loading/loaded snapshot, stale readiness and late-transform cases, but C++ tests have not been built or run. No DLL build/deployment/game launch was performed.

## World synchronization still missing

Loading-state presence is the implemented first layer. This does not load the host's area, replicate NPC/enemy transforms or AI, synchronize damage/death, distribute loot, or synchronize quests/dialogue/inventory/time/weather. Native registry handles are process-local and must never identify the same NPC across peers. Those systems require mapped stable authored entity IDs, area identity, host authority, spawn/despawn and baseline/event recovery before world mutations are safe to replay.

Initial additional mapping: get_game_time registration leads to E46660 and clock-domain query A78730(manager at 19FB228, domain 3). lock_global_time_of_day leads to E43E90 and bit 0 at manager pointer 19FE9C4 +3050. These are not enough to identify an authoritative day/night value or its setter; the mod does not write speculative clock fields.

## User test after building

Use the same Release Win32 protocol-12 build on both instances. Test client leave/rejoin, host leave, timeout, returning to menu/loading a save, outfit changes and attack-to-idle recovery. Native emulation does not establish live engine cleanup or eliminate all T-poses. Both players still need saves in the same area.


## Stable area identity (protocol 11)

The mapped script get_actor_space helper E76AF0 resolves active component 6, then F23EA0 resolves its owner and reads the resource handle at runtime object +EC. E76AF0 converts that process-local handle through a category-0x32 descriptor and A6FE10 into a resource key. Only this key is compared across peers. The existing DefinitionHandle terminology for +EC is historical and is not proof of a portable entity ID.

PlayerSnapshot.ParameterA carries the space key bit-for-bit; Transform.DefinitionHandle and MotionEvent.DefinitionHandle carry the same key (type-specific fields). Packet size remains unchanged; protocol 11 rejects older clients. Snapshot revisions include space changes. Changing area or unloading clears the received pose and pending network motion. Stored peer baselines send the snapshot before the transform. Movement and animation from another space are rejected; the render replay queue also checks its local space before replay. Motion is tagged at capture, preserving identity across queued retries.

Proxy creation requires a known matching nonzero space and a fresh transform. Peers in another space are removed through deferred destruction. Join teleport is allowed only within the same identified space: loading the host's different area is NOT implemented. Unavailable identity fails closed and waits rather than putting a proxy at unrelated coordinates.

verify_world_space.py passes native E76AF0/F23EA0 execution, stack cleanup, descriptor category, owner resolution, and missing/inactive component cases. Resource lookup is mocked; the test demonstrates ABI/data flow, not live cross-instance resource equality. Added C++ source cases cover key bit preservation, clearing old positions, and rejecting mismatched transforms. C++ tests remain unbuilt at the user's request. Returning to the same space can still require a future world-instance epoch to distinguish delayed updates from an earlier visit.

See WORLD_OBSERVATIONS.md for subsequent animation and read-only world observation changes.

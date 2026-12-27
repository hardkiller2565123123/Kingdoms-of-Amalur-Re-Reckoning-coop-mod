# Quest journal and shared tracking — 2026-10-17

Source only. Protocol **18**, packet size 1148 bytes. No C++ build, deployment,
game launch or live quest test was performed.

## Implemented

QuestSync captures the loaded character's active/completed quest lists and sampled
authored stage IDs (-1 means unavailable/unloaded).
Resource keys are category 0x39 and must round-trip to the exact local handle;
handles/pointers never cross the network. Capture converts at most 32 entries
per frame with a 1 ms soft budget, then checks stages again in a second bounded
pass and rereads the lists/tracked handle before publishing. Observed changes
discard the partial capture. This is sampled state, not an engine-wide atomic
transaction. The total is bounded to 1280 quests, with nonzero, unique keys sorted
in the completed capture; stage IDs below -1 are rejected.

The host sends the complete captured journal (membership, stages and tracked
quest) as up to 16 chunks of 960 payload bytes. One chunk is sent per network
update, with a one-second repeat after a full pass. Clients authenticate the
host endpoint/session/connection and atomically publish only a complete valid
revision. Reordered chunks and identical duplicates are accepted; conflicting
duplicates, old revisions, invalid lengths/counts, duplicate keys and unknown
states are rejected. Serial zero after wrap is valid. Transfer state resets on
disconnect/session replacement and local character unloading/replacement.
Each record is 12 bytes: uint32 key, uint32 membership (1 active / 2 completed),
int32 stage. VisualBytes is the total record byte length, VisualCount/Index are
chunk metadata, SnapshotRevision orders journal revisions and DefinitionHandle
is the stable tracked quest key (or zero). These fields are packet-type specific.

When the two journals' **membership lists and sampled stages** match, the client follows the host's
tracked quest through native FED340, including clearing tracking. The requested
nonzero quest must still be active locally. Existing matching tracking skips the
native call. Local resources are retained/released by the native setter, and its
normal refresh callbacks run. `Quest journal` diagnostics report membership and
tracking results, not complete objective/progression equivalence.

Update 2026-12-26 (protocol 24): the client now also repeats the host's quest
start, stage change and completion, but only when both journals agreed on that
quest before the host moved, and at most five attempts per step
(`QuestFollow.h`). Native calls, checked by their code bytes first: start
E65320 stdcall(key*), set stage FF0310 thiscall(manager, &handle, stage),
complete FEAAC0 thiscall(manager, &handle, 1); manager = [19FE9C4]+80E4. A
stage change was verified in two live games. The paragraph below describes the
original version; its limits on objective counters, dialogue and script
variables, and on saves that already differ, still apply.

This does NOT start/complete quests on the client, overwrite save data, apply
objective counters, grant rewards, or synchronize dialogue/script variables.
Different saves with differing quest lists are reported as divergent and are not
silently converted. Matching lists/stages do not prove matching objective counters
or script variables.
Full quest/world synchronization remains unfinished.

Capture now revalidates each stable quest key on the second pass as well as its
stage. A recycled local handle cannot pass verification just because its new
quest has the same stage ID. Matching unknown stages (-1) no longer authorize
tracking changes. Diagnostics report `stagesKnown`; unloaded resources defer
tracking until a later capture. This is still sampled verification, not an
engine-wide atomic snapshot.

## Objective readers and transition side effects

Native reader research was extended using the same executable hash below:

| Operation | Address | Layout / behavior |
| --- | --- | --- |
| Find authored stage | FB7D80 | quest +38 count, +3C array, stride 48 hex, +24 ID |
| Required objective count | FAF010 | stage +34 count, +38 array, stride 18 hex, subtask +14 required count |
| Read objective progress | FC3F70 | subtask +8 variable name; stage +44 points to scope descriptor, whose +8 is the script resource handle |
| Objective complete | FC40B0 | signed progress >= required; invalid index returns true |

FC3F70 first queries the named variable in the quest script scope. AB3440 returns
zero on **successful lookup**, not on a zero counter. Only failed lookup tries
`current_state.` followed by the variable name; failure of both returns zero.
Consequently a legitimate direct value of zero must not fall back to an older
nonzero value. A missing value and a successful zero are indistinguishable in
the public reader's numeric result. Required counts are authored data; observed
progress is script-backed and is not a writable integer in the stage array.

AB47E0 is the VM accessor (RET 0). The three arguments already on the stack
belong to the following AB3440 call (RET 0C), not to AB47E0. The outer objective
readers use RET 4 and balance scope-resource references around script reads.
Script helpers E64CC0/E64D20 resolve the quest and authored stage before calling
FAF010/FC40B0. Their missing-stage result is not proof of completed objectives.

FEFE00, reached through FF0310, searches by authored stage ID and ignores missing
or unchanged targets. Disassembly shows callback 7 before updating quest +78,
the target stage's +40 visited marker, then callback 6 afterward. It refreshes
quest targets and notifications. Target flag bit 0 can clear tracking and calls
FEAAC0 to stop/complete the quest. Replaying a stage is therefore not just a
visual journal update: these callback and terminal paths need validation before
authoritative progression is enabled. No new stage or objective writes are
enabled by this research.

## Native mapping

Executable SHA256:
`16a400f6e8fc10dbe446a9e57717de9fbe975ef17c004f4ca405e2e4e09cb314`.
All addresses below are image VAs; runtime code relocates them.

Quest manager: `[19FE9C4] + 80E4`. Active handle array/count: +B8/+BC;
completed array/count: +E8/+EC; tracked handle: +13C; pending load queue: +108.
Resource manager for category 0x39: global 19F4E14. A6FE10 converts the short
handle/category descriptor to a key; A70B80 resolves a key to a local handle.
FAEEA0 uses non-loading resource lookup, quest+78 stage index, quest+38 count,
quest+3C stage array, 0x48 stride and stage+24 authored ID. Missing resources or
invalid indices return -1. Merely copying quest+78 would mix an index with an
authored stage ID and bypass stage-transition scripts; it is not used as a setter.

| Script binding | Wrapper | Native operation |
| --- | --- | --- |
| get_stage | E65610 | FAEEA0, authored ID or -1, RET 4 |
| set_stage | E65A60 | FF0310 → FEFE00 (not replayed) |
| can_start_quest | E67FA0 | FC3960 |
| is_quest_active | E681D0 | FC39E0, RET 4 |
| load_quest | E68CA0 | FD1350 queues load, RET 4 |
| start_quest | E68EA0 | E65320 → FDA620, FD9A00 and refresh |
| stop_quest | E690D0 | FEAAC0 |
| get_num_active_quests | E2A7C0 | FAEF00, returns +BC |
| get_num_completed_quests | E2A820 | FAEF10, returns +EC |
| get_active_id | E9C780 | FB81D0, bounded index, RET 8 |
| get_completed_id | E9C840 | FB8200, bounded index, RET 8 |
| is_quest_completed | E69540 | FC3A20, RET 4 |
| get_current_quest | E9CB30 | category-0x39 conversion of tracked handle |
| set_current_quest | E69980 | FED340, RET 4 |
| set_no_current_quest | E47110 | clear tracking wrapper (not used directly) |

The registration routine EBF8D0 uses 16-byte entries: 12-byte name descriptor
followed by a function pointer. The disassembly interleaves writes to the
previous entry's function pointer with constructing the next name. Pairing a
string with the nearest following function literal gives incorrect bindings.
verify_quest_runtime.py executes the registration loop to verify the actual pairs.

FD1350 deduplicates pending quest loads and asks the asset service for category 6
using the portable quest key. FDA620 loads a quest, checks active/completed
membership, retains the resource, inserts the active entry and invokes FD9A00.
Those lifecycle callbacks have not been established as a complete objective
baseline mechanism and are deliberately not replayed from list membership.

## Validation

Native Unicorn fixtures pass for actual script registration, active/completed
counts, bounded enumeration, membership checks, tracked-quest replacement/clear,
authored stage IDs/bounds, balanced resource references and RET 4/8 conventions. Resource/UI callbacks are
mocked. This does not validate live quest marker rendering or callback side effects.

NetworkTests.cpp now includes source regression cases for multipart assembly,
reordering, incomplete publication, conflicting duplicates, lengths, quest
states/IDs, serial wrap, empty journals and authenticated host ingress. These
C++ cases were not compiled or run. Project XML parses and git diff --check pass.

`verify_quest_objectives.py` executes native FAF010, FC3F70 and FC40B0 in Unicorn.
It covers both subtask entries, negative/out-of-range indices, direct/fallback
lookup, successful zero without fallback, missing variables, signed completion
comparison, balanced scope references and stack cleanup. VM/string/resource
services are mocked; it does not validate actual quest scripts, rewards or live
replication. FEFE00 transition behavior above is disassembly evidence, not a
live or emulated callback-side-effect test.

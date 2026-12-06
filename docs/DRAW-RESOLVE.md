# Draw resolution on the DrawPrep workers

Status: stages 0 (census), 1 (concurrent-read groundwork, resolution digest) and 2 (buffer
lookups on the workers, `KYTY_DRAW_RESOLVE=1`, default off) built. Read `CP-PARALLEL-COMMIT.md`
first. This extends its last design, "speculative decisions on the DrawPrep workers, certified at
commit", from programs and binding plans to a draw's binding resolution.

## Goal

The resolver (GPU thread) is the frame's bound: about 33.6 k instructions per draw on the aerial-4
replay, of which about 19-20 k are per-draw computation that does not need guest order: buffer and
texture lookups on their hit paths, vertex and index lookups, shader-data packing, descriptor
contents, dynamic-state values and packet encoding. The DrawPrep worker that prepared a draw also
resolves it against a read-only view of the caches and records:

- a journal: the guest ranges it read, the coherence generation it read first, the structure
  entries and the CPU-fault generation it saw;
- actions: the side effects only the resolver may take, in serial order (uploads of CPU-dirty
  ranges, written-range marks, image touches and transitions, stream-buffer space), or `Serial`
  for anything it cannot express (buffer or image creation, joins, BDA, ...);
- a fragment: the draw's packets in `CommandStream` format, with relocations for what only the
  resolver knows.

At commit the resolver checks the journal once per draw (`Coherence::g_log.Check` over the
interval since the preparation, the CPU-fault generation), applies the actions with today's
functions and appends the fragment. A failed check runs today's serial path, so the result is
exact by construction. The single-writer rule of `CP-PARALLEL-COMMIT.md` holds for every item it
lists.

## Stages

Each stage lands on its own. The bench gates are: the op digest unchanged, verify mode with zero
mismatches, the resolution digest equal between old and new, TSan clean, and resolver
instructions per draw compared against the spread.

0. Census (`KYTY_DRAW_RESOLVE_CENSUS=1`, `drawPrep/resolveCensus.h`), below.
1. Concurrent-read groundwork: atomic `SlotVector` dense states and deferred frees, page-table
   publication, a structure source in the coherence log, a per-worker buffer memo.
2. Read buffer bindings resolved by workers.
3. Shader data and descriptor payloads.
4. Images, vertex and index buffers, dynamic state.
5. Worker-encoded fragments.
6. Written bindings as actions.

## Census (stage 0)

`KYTY_DRAW_RESOLVE_CENSUS=1` classifies every draw committed from a DrawPrep slot (`Engine::Commit`
and `ExecuteIndirect`):

- **serial**: the commit took a path a worker resolution would leave to the resolver.
  - `createbuf`: `BufferCache::CreateBuffer`.
  - `newimage`: `TextureCache::InsertImage`.
  - `newview`: `Image::FindView` created a view.
  - `written`: a written buffer binding.
  - `bda`: `PrepareBda`.
  - `rejoin`: a `KYTY_REBIND_AFTER_JOIN` pass.
  - `indirect`, `mesh`.
  - `noplan`: no accepted preparation or binding plan.
- **invalidated**: something changed between the preparation's coherence generation and the start
  of the commit.
  - A coherence-log entry in that interval meets a range the commit read: buffer lookups
    (`ObtainBuffer`, `FindBuffer`) or bound textures (`RebindImages`). Reported per source.
  - A buffer was registered or unregistered over a buffer range read
    (`Coherence::g_structure_log`, between the preparation's `structure_generation` and the commit).
  - A CPU write fault happened since the preparation (`MemoryTracker::CpuMutationGeneration`;
    by generation, not range, so it over-counts).
  - The interval was longer than 4096 entries (overflow) or unreadable (unknown).
- **adoptable**: neither. "Without imggpu" is the share if image GPU-ownership entries
  (`imggpu`, `imgclear`) were left out of the key.
- **actions per draw**: `ObtainBufferNow` calls (full misses) and `InitializeImage` calls.

Output: `DrawResolve 10s: ...` every 10 s from the commit path, and `DrawResolve total: ...` at
idle in the CP replay (`kyty_cp_replay`).

## Concurrent reads (stage 1)

Every structure below has one writer, the GPU thread. Worker reads go through the shared accessors
only, inside a `Common::ReaderEpochs::Scope`.

- `Common::ReaderEpochs` (common/readerEpochs.h): epoch-based reclamation. A reader registers once
  per thread and brackets each resolution with a scope. The writer removes a value from every
  place a reader can find it, stamps it with `Retire()`, and destroys it once `Reclaimable(stamp)`.
- `Common::SlotVector` (common/slotVector.h): dense records are atomic. `try_get_shared` reads
  them. With epochs attached (`attach_readers`) and a reader registered, `erase` unpublishes the
  value at once (new generation, dead record) and keeps it until `reclaim`. Without readers it
  destroys the value at once, as before. `insert` reclaims before taking a new slot, and
  `ForEach` skips retired values.
- `MultiLevelPageTable` (r/cache/multiLevelPageTable.h): bucket pointers are published with
  release. `LoadShared`/`StoreShared` read and write word-sized entries atomically (`SlotId` is
  8-aligned for this). `BufferCache::ChangeRegister` writes the buffer page table only through
  `StoreShared`.
- `Coherence::g_structure_log` (coherenceLog.h): a second instance of the coherence `Log`, with
  `BufferRegister`/`BufferUnregister` entries appended by `ChangeRegister` after the page table
  changed (a reader that read the generation past an entry also reads the new page entries). It has its own generations, so these entries never move `g_log`'s generation, which the
  clean-verdict cache is tagged with. `PreparedDraw::structure_generation` is read with
  `coherence_generation`.

Focused test: `draw_resolve_concurrency_tests` (tests/DrawResolveConcurrencyTests.cpp). Run it in a
ThreadSanitizer build too (`tools/kyty_build.py --source <worktree> --sanitize thread` in
astrobot-linux).

## Buffer lookups on the workers (stage 2)

`KYTY_DRAW_RESOLVE=1` (drawPrep/drawResolve.h). Default off.

**Worker.** The DrawPrep#k thread that computed a draw's binding plan then calls `ResolveBuffers`,
inside the buffer cache's reader scope (`BufferCache::Readers()`). It does the following:

- reads `g_structure_log`'s generation first;
- for every V# range of the plan, takes `BufferCache::FindBufferShared`: the registered buffer
  covering the range, or none (FindBuffer's hit without its miss);
- takes `MemoryTracker::CleanSignature` of the range: the range's signature as of a moment when
  no page was CPU-dirty and no region of it was in a transition, or 0;
- leaves null ranges, and ranges FindBuffers would clamp first, to the command processor.

The plan keeps the ids and signatures per stage (`StagePlan::buffer_ids`, `buffer_clean`), and the
draw keeps the generation and the merged ranges (`BindingPlan::buffers`). Stolen and
command-processor preparations get no resolution.

**Command processor.** Each binding is certified where its normal lookup would run, so creations
and joins by earlier lookups of the same draw are seen:

- `FindBuffers` takes the worker's buffer when `ResolutionHolds`: no register or unregister entry
  over the range since the worker's generation. The whole draw's ranges are checked once per new
  stretch of the log, and a single range only after that check fails.
- `RebindBuffers` binds it for a read binding (not written, not image-synchronizing) when the
  structure still holds and `BufferCache::ObtainResolvedRead` sees the range's `RangeSignature`
  still equal to the worker's clean signature. Every CPU-dirtying transition advances a region
  serial under the region lock before its bits change, and holds the lock until they have. So an
  unchanged sum means no page has turned dirty since the worker saw it clean. The normal path
  would then bind the same buffer and offset with nothing to upload (`TryLeanReadMiss`'s
  argument). The buffer is touched as the lean path touches it. The descriptor is built by
  `StorageDescriptor`, the same function the normal path uses.
- Anything else runs the normal lookup at the same point.

Not used for the CPU check: the tracker's dirtied-range log (`TakeDirtiedRanges`). It has one
consumer, the BDA synchronization (`KYTY_BDA_DIRTY_LOG`). Its ranges and epoch advance before the
bits change, so a worker can read an epoch that already counts a fault whose page it still sees
clean, and an epoch or range comparison at commit then misses that fault.

**Lifetime.** Workers register as readers of `m_slot_buffers`. An erased buffer is kept until no
worker is inside a scope that began before the erase. `DeleteBuffer`'s deferred erase reclaims
right after, so with no worker inside a scope it is freed at once, as before. Workers unregister
when they end.

KYTY_DRAW_RESOLVE_VERIFY=1|exit: the normal `FindBuffer` and `NativeStorageBuffer` run as well
and decide; a resolved read binding is not touched. A different buffer, descriptor or offset
adjustment is a mismatch.

Cost (aerial-4, GPU thread, 3 runs each): stage 1 33.77-33.88 k instructions per draw, stage 2 off
34.09-34.16 k, on 32.39-32.56 k. The workers spend about 2.7 k per resolved draw across them
(`FindBufferShared` 1.0 k, `CleanSignature` 0.55 k, sorting the ranges 0.2 k).
`DrawResolve adoption: ...` is printed at idle in the CP replay.

## Resolution digest

`KYTY_DRAW_RESOLVE_DIGEST=1` (drawPrep/resolveDigest.h) hashes what the resolver decided for
each draw committed from a slot, and sums the hashes over draws, because queues interleave by
timing (as they do for the op digest):

- the set of buffer lookups: each guest range and the guest address it resolved to. A set, because
  a late fallback (`DrawRun`) resolves the bindings again, depending on timing. A copy into a
  utility ring counts as the range itself, because copy-or-bind and the ring offset depend on GPU
  progress;
- every bound texture's image range, format and view;
- each stage's shader-data user dwords and flattened SRT.

`DrawResolve digest: ...` is printed at idle in the CP replay, with one digest per part. It is equal
across runs of one build. Stages 2-6 must keep it equal between `KYTY_DRAW_RESOLVE=0` and `1`.

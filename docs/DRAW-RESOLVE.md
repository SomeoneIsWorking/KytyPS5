# Draw resolution on the DrawPrep workers

Status: stages 0 (census), 1 (concurrent-read groundwork, resolution digest) and 2 (buffer
lookups on the workers) and 3 (read descriptors and packed offsets on the workers) built, always
on. Read `CP-PARALLEL-COMMIT.md`
first. This extends its last design, "speculative decisions on the DrawPrep workers, certified at
commit", from programs and binding plans to a draw's binding resolution.

## Goal

The resolver (GPU thread) is the frame's bound: about 33.6 k instructions per draw on the aerial-4
replay, of which about 19-20 k are per-draw computation that does not need guest order: buffer and
texture lookups on their hit paths, vertex and index lookups, shader-data packing, descriptor
contents, dynamic-state values and packet encoding. The DrawPrep worker that prepared a draw also
resolves it against a read-only view of the caches and records:

- a journal: the guest ranges it read, the worker-facing log generations it read first, and the
  region-serial signatures of the ranges it saw clean;
- actions: the side effects only the resolver may take, in serial order (uploads of CPU-dirty
  ranges, written-range marks, image touches and transitions, stream-buffer space), or `Serial`
  for anything it cannot express (buffer or image creation, joins, BDA, ...);
- a fragment: the draw's packets in `CommandStream` format, with relocations for what only the
  resolver knows.

At commit the resolver checks the journal per draw, applies the actions with today's functions
and appends the fragment. A failed check runs today's serial path, so the result is exact by
construction. The single-writer rule of `CP-PARALLEL-COMMIT.md` holds for every item it lists.

**Rule for what a worker reads.** A worker may read a piece of state only if every transition of
it is visible to the commit check after the change, never before:

- either the transition appends to a worker-facing log after the state changed (as
  `g_structure_log` is appended after the page table), so a worker that read a generation past
  the entry also reads the new state;
- or the state is read under a seqlock-like protocol (as `CleanSignature`: the region serial,
  then the lock free, then the bits).

`Coherence::g_log` does not qualify: its entries are appended before the state change
(coherenceLog.h). A worker can read generation g+1, then the old image ownership, layout or
buffer GPU-dirty ranges, and `Check(g+1, now]` still passes. The resolver would then upload stale
data over a GPU-rendered image and nothing would catch it. The tracker's `FaultMutationEpoch` and
`TakeDirtiedRanges` also advance before the bits change.

So the stage 4 and 6 transitions that workers read get worker-facing logs appended after the
change, or seqlocks, before any worker reads that state:

- image registration;
- GPU ownership;
- layout;
- `m_gpu_modified_ranges`.

**Images are mutable** (stage 4). Every `Image` field a worker reads needs a seqlock or atomics.
`FindView` over a growing view container is otherwise a torn read.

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

## Texture sets of draws that do not continue

`KYTY_TEXTURE_SET_CENSUS=1` (live, `drawPrep/textureSetCensus.h`) counts, for draws that neither
continue nor recall a draw run, whether their texture sets were already resolved in the running
rendering instance or an earlier one, and how many of the sets' images changed since. It also counts
why rendering instances end and whether the next one has the same attachments; the causes are named
only with `KYTY_GPU_OP_COUNTERS=1` or `KYTY_GPU_OP_PROFILE`. Nothing is reused.

Output: `TextureSetCensus ...` lines every 10 guest frames and at the end of a CP replay.
Test: `shader_recompiler_compute_tests --draw-run-recall-only` with the switch on.

Aerial-4 replay, 2026-12-31, draws a frame over the last 20 frames ("found" is the set's last use, "pass" is no image changed since and
none of them a storage image or an alias of an attachment):

| draw against the one before it | draws | found in the running instance | pass | found in an earlier one | pass |
|---|---|---|---|---|---|
| other pipeline | 525 | 110 | 69 | 376 | 316 |
| other structure | 220 | 35 | 19 | 185 | 170 |
| same, but not continued | 151 | 144 | 10 | 0 | 0 |
| first of an instance | 205 | 2 | 2 | 143 | 71 |

- Reuse inside the running instance would cover 98 of the 897 draws of the first three rows (11 %), at most 1.7 M of 195 M instructions a
  frame (0.9 %). Not built.
- Reuse across instances and frames would cover 656 of 1,102 (60 %), at most 11.3 M (5.8 %), before its check and its misses. Not
  built for now. `KYTY_XFRAME_REUSE` is such a store; it found valid sets for 41 % of what it found and cost 1 % of the frame rate.
  Why its check refuses more than this count does is not known.
- No draw failed only because a neighbour in the same 1 MB page changed the image lookup.
- The upper bounds take the texture steps (`prepstages`, `images`, `cbtransitions`) such a draw costs above a continued one: 12,100 to
  18,000 instructions.
- 221 instances end a frame; 77 are followed by one with the same attachments (45 after a submit, 21 after a buffer copy), 49 by one with the
  same views but another state.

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

drawPrep/drawResolve.h. Always on for preparations made on DrawPrep#k threads. There is no off
switch, so no second path exists beside the normal lookup, which every binding the resolution
does not cover takes. It became the default after the in-game measurement: 4.2% fewer CP
instructions per present, 0 verify mismatches, and TSan clean (plan 0011).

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
adjustment is a mismatch. So is a range accepted by its clean signature that has a CPU-dirty page
under the region locks, unless a fault happened after the comparison (`RangeDirtiedSignature`).
A read binding whose range took a fault between the resolved check and the normal lookup is not
compared. The normal lookup runs later and rightly uploads or streams it; such bindings are counted
as "raced by a fault", 0-2 per replay.
Verify mode also sorts the read bindings that fell back as not clean: "unseen" (the worker never
saw the range clean), "moved" (seen clean, its signature changed by commit) and "clean at commit"
(no page CPU-dirty when the normal path looks, so the fallback found nothing to upload). On aerial-4
427,592 fell back (396,634 unseen, 30,958 moved); 47,097 of them (11%) were clean at commit.
Focused test: `memory_tracker_tests` (`TestCleanSignatureUnderFaults`: faulting and uploading
threads against `CleanSignature`/`RangeSignature`).

Cost (aerial-4, GPU thread, 3 runs each, measured while it had a switch): stage 1 33.77-33.88 k
instructions per draw, stage 2 off 34.09-34.16 k, on 32.39-32.56 k.
Always on, interleaved with the switched build turned on (2 x 2 runs each): 32.58-32.64 k against
32.70-33.04 k. The workers spend about 2.7 k per resolved draw across them (`FindBufferShared`
1.0 k, `CleanSignature` 0.55 k, sorting the ranges 0.2 k).
`DrawResolve adoption: ...` is printed at idle in the CP replay, and `DrawResolve adoption 10s: ...`
every 10 s from the commit path.

## Read descriptors and shader-data offsets on the workers (stage 3)

Always on. A resolved read binding is adopted only through the descriptor the worker built;
anything else takes the normal lookup, the only other path. Measured while it had a development
switch (aerial-4, PC): 32.45-32.69 k instructions per draw on the GPU thread with it (7 runs), against
32.89-33.14 k without it (6 runs). In game, 163.0 and 165.3 M CP instructions per present, against
166.9 and 167.3 M.

**Worker.** For each binding stage 2 found a buffer for that `RebindBuffers` binds as a plain read
(`IsPlainReadBinding`: not written, no image aliases to synchronize), `ResolveStage` also builds
what `RebindBuffers` would: the storage descriptor (handle, aligned offset, range) and the offset
adjustment (`ReadBindingDescriptor`, the code `NativeStorageBuffer` uses), with the binding's
uniform view from the same walk `RebindBuffers` takes (`UniformViewWalk`). Where the stage's
shader data is planned, it packs the adjustment into the memory-offset bytes. It sets bit i of
`StagePlan::buffer_reads_mask`. A buffer's handle and guest extent never change, and the reader
scope keeps it alive (`FindBufferShared` now returns it), so no new state is read. Unsupported
adjustments or ranges are left to the command processor, which stops the emulator as before.

**Command processor.** A binding that passes stage 2's checks (structure log, clean signature)
takes the worker's descriptor and offset. Where the plan's shader data was taken, the offset byte is
already in place. `pack_memory_offset` now replaces the byte rather than OR-ing it, so a binding
that falls back writes over the worker's offset. The read-binding memo prefetch skips bindings whose
buffer the resolution found and saw clean.

**Verify.** `KYTY_DRAW_RESOLVE_VERIFY` compares the worker's descriptor and offset with the normal
lookup's, as in stage 2, and the byte the worker packed with the normal lookup's offset ("packed
offset"). A test build that packed `offset ^ 4` and widened one descriptor by 4 bytes gave
1,066,148 mismatches, of both kinds, in one replay. `KYTY_DRAW_PREP_BINDINGS_VERIFY` puts the
worker's bytes into its serial copy before it compares the user dwords. With both verify modes on,
the plan's shader data is not taken, so nothing is packed to compare and the "packed offset" count is
0 by construction. The descriptor and offset comparison and the digest's read bindings cover it
then.

The uniform view only changes the alignment where `minUniformBufferOffsetAlignment` exceeds
`minStorageBufferOffsetAlignment`. Both machines have 4 bytes for both (RX 6700 XT and the Ally's
Z1 Extreme 780M, RADV), so a verify run on them cannot tell a wrong uniform-view walk. That is why
there is one walk for both threads.

## Kept reads

A stage's prepared bindings stay for its next use with the same program (`PreparedBindings::buffers`), each plain read with the
proof of its lookup (`BufferCache::ReadProof`): the range's tracker signature, the sync epoch unless no page was CPU-dirty, the
buffer structure epoch, the scheduler tick and the collection tick. `FindBuffers` keeps the buffer while the range is the same
and the structure holds; `RebindBuffers` keeps the descriptor and its offset while the whole proof holds (`ReadHolds`), and looks
the range up otherwise. These are the rules of `KYTY_BINDING_EPOCH_MEMO`, without its table. Vertex and index ranges do the same
through `ObtainKeptRead`.

A continuation (`DrawRun`) then writes only the descriptors that differ from the ones in effect (`KeepChangedBuffers`, the range
from the first to the last changed element of each write) and binds vertex and index buffers only when they differ from the last
draw's.

Draws of one material may come as one packet (`command_processor/drawGroup.h`, layout in `hybrid/kytyGpuDrawPacket.h`): a NOP
whose rows each set their registers and go through the handler of the draw packet they stand for. A row's state is the
registers, as with any draw, so it keeps, continues and falls back by the rules above. A packet of direct draws is a draw to the
preparation window, one of indirect draws a fence; one of another version is skipped as a NOP.

A row of a version 2 packet may be one draw of many ranges of the index buffer (`KYTY_GPU_DRAW_RANGES`), each with a base vertex and
instances of its own. It is resolved, prepared and counted as one draw (`FrameEvent.DrawIndexRanges` counts its ranges) whose indices are
the part of the buffer that holds them all, and recorded as one packet with a `vkCmdDrawIndexed` for each range. A range past the end of
the index buffer is left out and logged, the others are drawn. The sender asks `KytyGpuDrawPacketNewestVersion` first; a renderer
without it reads version 1 only.

The vertex shader of such a draw finds a range's own data by its instance ID, which counts on from the range's first instance
(`ShaderVertexInputInfo::StartInstanceInId`, a variant of the shader for these draws only). The instance ID of every other draw counts from
0. A start instance other than 0 reaches a shader in two ways, both unchanged: an indirect draw's goes into the user register its packet
names (`start_instance_sgpr`), and a shader with its fetch shader built in may take one from its user data (`instance_offset_sgpr`).

- Test: `shader_recompiler_compute_tests --draw-ranges-only`; `--draw-ranges-price` prints what a range costs beside a draw.

- The "DrawResolve adoption" line counts the reads kept.
- `KYTY_DRAW_RESOLVE_VERIFY=1|exit` looks every kept read up again and compares. Two copies into the stream ring may differ and
  count as raced.
- `KYTY_BINDING_EPOCH_MEMO_VERIFY` and the resolution digest look at every read: nothing is kept under the first, and under the
  second a kept read folds what its lookup would.
- Test: `shader_recompiler_compute_tests --draw-run-vertex-input-only` draws while the guest and the command stream rewrite the
  constants and vertices of draws that keep them, and sends the same draws as register packets and as draw groups.

## Resolution digest

`KYTY_DRAW_RESOLVE_DIGEST=1` (drawPrep/resolveDigest.h) hashes what the resolver decided for
each draw committed from a slot, and sums the hashes over draws, because queues interleave by
timing (as they do for the op digest):

- the set of buffer lookups: each guest range and the guest address it resolved to. A set, because
  a late fallback (`DrawRun`) resolves the bindings again, depending on timing. A copy into a
  utility ring counts as the range itself, because copy-or-bind and the ring offset depend on GPU
  progress;
- every bound texture's image range, format and view;
- each stage's shader-data user dwords and flattened SRT;
- the set of plain read bindings (`BufferCache::FoldReadBinding`, on the normal path and on
  adoption): the guest address the shader reads first (`vaddr + descriptor offset + adjustment -
  vaddr's offset in the bound buffer`, so a utility ring copy reads the same as a direct bind), the
  adjustment as the shader data holds it (on adoption the byte the worker packed) and the
  descriptor's range. Cached buffers start on page boundaries, so the adjustment of a direct bind
  is the address modulo the alignment, whatever the extents.

`DrawResolve digest: ...` is printed at idle in the CP replay, with one digest per part. It is equal
across runs of one build. The digest cannot tell which buffer was bound. Buffer extents depend on timing:
folding them made the digest differ between two runs with resolution off. Verify mode carries that
check instead. `FindBuffers` compares the buffer id, `RebindBuffers` compares the descriptor (handle,
offset, range), and an accepted clean range is checked for CPU-dirty pages under the locks.

On aerial-4 it is `4486fe6a394e5209` from stage 3 on, including the read bindings (the earlier parts
are unchanged from `4b7588c68e63f42d`). It was equal with and without the stage 3 switch. With the
read bindings in it, a test build that corrupted one worker descriptor and packed byte per worker
thread changed it (`802a7f33f40d2990`, only the reads part). Corrupting every adopted binding loses
the device before a digest is printed. Each later stage must keep it equal to the previous stage's
build.

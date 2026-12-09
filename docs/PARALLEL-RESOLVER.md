# Parallel resolver: design

Status: design; stage 0's unit counters (`KYTY_CP_UNIT_CENSUS`) and its restructure exist; stage 1's
verify mode (`KYTY_PARALLEL_RESOLVER=verify`) exists as a decision-journal runner without a private
recording and measured h ≈ 0.05, under the 0.3 checkpoint, so work stops there (section 9,
"Stage 1 as built"). Code references are to `astrobot` at d644d781. Paths
are shortened: `cp/` is `src/graphics/guest_gpu/command_processor/`, `gfx/` is
`src/graphics/guest_gpu/`, `r/` is `src/graphics/host_gpu/renderer/`, `hg/` is
`src/graphics/host_gpu/`. "Guess" marks every number or claim not read from code or a profile.
Read `CP-PARALLEL-COMMIT.md` first: this document builds on its list of cross-buffer state.

## 1. Core idea

One thread, the committer (today's resolver), keeps the only right to change shared renderer state,
and changes it in guest order, as now. N runner threads resolve later units (runs of guest ops,
section 3) ahead of the committer, against the live caches as they stand. A runner never writes
shared state. It records three things: a **journal** of the facts it branched on, a **write log**
of the shared changes it would have made, and an encoded **fragment** of host commands in a
private `CommandBuffer`. When the committer reaches the unit, it re-checks the journal against the
state that exists now. If the journal holds, it applies the write log, stitches image layouts at
the boundary, gives the fragment's segments their real ticks and hands them to the recorder.
Otherwise it adopts the valid prefix and resolves the rest serially with today's code.

The model is the one DrawPrep already uses for programs and binding plans: speculate on hints,
certify at commit (`r/drawPrep/drawPrep.cpp` `CertificateHolds`, `r/drawPrep/readSet.h`). This
design widens it from one draw's pure preparation to a unit's cache decisions. The committer's
cost per adopted draw is a journal check plus a log apply, not a resolution.

Two invariants make the design exact without a rewrite of the caches:

- **Single writer.** Every change to `BufferCache`, `TextureCache`, `MemoryTracker`,
  `CommandScheduler` and guest memory happens on the committer, in guest order. The tracker's
  "only the GPU thread clears CPU bits and sets GPU bits" rule (`hg/memoryTracker.h`, comment at
  the top of the class) keeps holding.
- **Exact re-check.** What a runner read is a hint. The committer re-evaluates each journaled
  predicate exactly, using versions where possible. This is the DrawPrep split between a hint on
  workers and the exact predicate on the GPU thread (`readSet.h`, `ReadFailure::Unclean`).

## 2. What bounds the frame, and the ceiling

From `docs/issues/0005` (PC frame budget, 2026-12-05) and `CP-PARALLEL-COMMIT.md`:

| Quantity | Value | Source |
|---|---|---|
| Resolver busy | 96 %; ~5,000 draws/frame at ~5.8 us (~29 ms) | issue 0005, `ctl profile` |
| Resolver split | Commit + CommitHead 74.5 % (ExecutePreparedDraw 46 %, PrepareGraphicsBindings 17 %); dispatches 5 %; waiting for DrawPrep (`ReadyHead`) 6-10 % | CP-PARALLEL-COMMIT.md |
| Recorder replay | ~45 % of the resolver's busy time (~13 ms) | CP-PARALLEL-COMMIT.md |
| Sequencer | parse ~13-20 % busy, rest waiting for window space | both |
| GPU | busy 19.6-22.8 ms per frame by timestamps (p50; p99 about 28 ms), idle 5-10 ms a frame waiting for the CP. The 83-87 % busy reading ("~27 ms") was the kernel's sampled busy share, not GPU work | astrobot-linux plan 0001 step 2 (`gpu-time`), plan 0007 batch `bound` |
| Guest command buffers | 8 submits per frame: 3 compute ACBs, 5 flat graphics DCBs (no IB calls or chains); the ~50-55 counted before were host flushes | aerial-4 event decode, 2026-12-06 |

**Ceiling.** Removing the CP bound entirely runs the PC into the GPU at about 1000/21.6 ≈ 46 fps
by the median GPU frame (21.6 ms, performance preset), about 36 fps on p99 frames (28 ms), against
31-36 fps now: up to +30-45 % on typical frames. The GPU frame halves only slowly with render scale
(1/2 scale: 18.8 ms; the G-buffer is geometry-bound). The Ally is not a target (plan 0006 dropped).
Per-draw cuts of 15-20 % in the resolver take the CP to about 23-26 ms, still above the GPU's 20-22
ms, so this design and per-draw cuts both pay on the PC today; the design stops paying once the CP
falls under about 21 ms.

## 3. Unit of parallelism

### 3.1 Definition

A **unit** is a run of ops of one graphics submission (between `StreamBegin` and `StreamEnd`,
`cp/cpOps.h` `OpKind`) that holds no hard ordering point inside it. Hard ordering points are where
the serial resolver's result depends on GPU progress, guest CPU timing or another queue:

| Ordering point | Code | Why it ends a unit |
|---|---|---|
| Lockstep ops: `WaitRegMem`, `WaitFlipDone`, `Predication`, `CondExec`, `Branch`, `LockstepRead` | `cp/cpOps.h` `IsLockstep`; `gfx/graphicsRun.cpp` `ExecWaitRegMemSized` | the result is read from guest memory at execution and can suspend the queue; the sequencer cannot parse past it before the answer (`cpSequencer.h`) |
| `Flip` | `ExecFlip` | always flushes, writes a label, presents |
| `Handoff` (constant-engine submission) | `ProcessSequenced` → `ProcessGraphicsDirect` | parsed and executed directly on the GPU thread |
| Submission start with a frame fence | `Sequencer::NoteCompletedBelow` | the sequencer reads its bytes only once every submission up to the fence completed (`GuestGpu::FrameFencePassed`), not when the resolver starts it |
| Sync service commands (`IsSyncService`: fault readbacks, unmaps) | `CommandProcessor::ResolveSubmission`, `ProcessCommands` | a guest thread waits for them; they run at the next op and mutate caches (mapping changes, readbacks). Asynchronous ones and slice yields wait for the end of the guest unit (stage 0 prerequisites) |
| Starved slices | `ResolveSubmission`, `GuestGpu::ThreadRun` | the sequencer had no op ready; compute slices ran |
| `SubmitFlipPreparation`, garbage collection at submission end | `ProcessSequenced`: `RunGarbageCollector` before `BufferFlush` | structural changes |

Everything else stays inside a unit and is journaled: draws (direct, published or snapshotted),
dispatches, indirect draws, `EndOfPipe`, `ReleaseMem`, `EventWrite`, `WriteData`, `DmaData`,
`ReferenceClock`, `LodStats`, `DumpConstRam`. Their guest-visible effects go to the write log
(5.12).

**Speculated units start at a submission start** (stages 2-3). Every graphics submission that
made progress ends with `CommandProcessor::BufferFlush` (`ProcessSequenced`), so its first unit
also starts a fresh tick, with empty per-recording state: no rendering instance, an empty barrier
batch, invalid shadows. That makes the fragment self-contained (5.11). A unit that starts after a
lockstep op in the middle of a submission continues the committer's open recording; it is resolved
serially until stage 5.

Why not whole submissions: a mid-submission lockstep op stops the sequencer until the committer
answers it, so ops past it do not exist yet when a runner would want them. Why not segments
between DrawPrep fences (`r/drawPrep/packetClass.h` `ClassifyPacket`): EOPs, data writes and
dispatches are fences there, a few to tens of draws apart, and each boundary costs a stitch and
loses render-instance continuity. Fences that only write guest memory or record GPU work go to the
write log instead.

Size (aerial-4 event decode, 2026-12-06): the five graphics DCBs per frame come from the game's
DrawThread workers, 48 MiB apart from 0x504002500. By draw count (pass names inferred):

| DCB | pass | draws | waits (`WAIT_REG_MEM`, at draw) |
|---|---|---|---|
| 0x507 | prepass, G-buffer | 1,401 | first 22 draws only |
| 0x50d | rest of the G-buffer, grass | 1,399 | none until draw 1,396 |
| 0x510 | decals | 11 | |
| 0x50a | shadows | 1,604 | 0, 298, 849, 1,594 |
| 0x504 | lighting, post, UI, flip | 562 | 152 |

About 88% of draws sit in five long wait-free runs. A unit is therefore a wait-free run inside a
DCB, from hundreds to about 1,400 draws, not a whole submission of ~96.

### 3.2 Dispatch

```
sequencer ──ops──▶ op ring (multi-reader) ──▶ committer: units in commit order
     │                     │
     └─draws─▶ DrawPrep window (per-unit consumption) ──▶ runners 1..N: unit k+1 .. k+N
```

- **Unit table.** The sequencer tags each op with its unit number when it emits it: a new unit at
  `StreamBegin` and after every hard ordering point. It publishes `UnitBegin(unit, op position,
  window position, snapshot position)` into a small SPSC table. A unit is *speculable* when it
  starts at `StreamBegin`, its submission has no frame fence pending, and the sequencer has
  emitted its end (the next ordering point or `StreamEnd`).
- **Runners** claim speculable units in order with an atomic cursor: runner r takes the oldest
  unclaimed unit within `KYTY_RESOLVER_AHEAD` units of the committer (default N). A runner never
  waits on the committer except for arena space (5.9).
- **Op ring.** Today `m_ops` is SPSC and the resolver pops each op after it executes
  (`CommandProcessor::ResolveSubmission`). Runners read ops by position without popping. The
  committer still pops in order, so ring space is freed only when the committer passes a unit.
  The ring and `SnapshotRing` (`cp/cpSequencer.h`, `KYTY_CP_SEQ_SNAPSHOTS`, default 64) must hold
  N+1 units: snapshots grow to about (N+1) × the largest unit's snapshotted ops (guess: 256).
- **DrawPrep window.** Slots are published in order (`Engine::Publish`) and committed in order
  (`Engine::CommitHead`). A runner consumes its unit's slots by position: they keep their
  preparation and certificate, and are retired when the committer passes the unit. The window must
  cover N+1 units: `KYTY_DRAW_PREP_WINDOW` is capped at 1024 (`drawPrep.cpp`), smaller than each
  of the two largest units (1,401 and 1,604 draws), so slots need per-unit ownership.
  Runners must not block the sequencer: a unit that does not fit is not speculated.
- **Commit order.** The committer runs the GPU thread's loop unchanged (`GuestGpu::ThreadRun`
  picks queues round-robin, runs service commands and compute slices). When the graphics queue's
  next unit is speculated and finished, `ResolveSubmission` adopts it (section 6) instead of
  executing its ops; otherwise it executes them as now. Compute queues and service commands stay
  serial. Their effects reach the runners' journals like any earlier unit's.
- **Submits stay in guest order.** Only the committer calls `CommandScheduler::Submit`, and it
  does so at adoption, so ticks are assigned in commit order (`MasterSemaphore::NextTick`). The
  recorder and the submission broker are FIFO (`r/commandRecorder.cpp`, `queueSubmission.h`).
  Priority operations (labels, interrupts) run in tick order (`CommandScheduler::PopOperations`),
  so they keep guest order.

## 4. A unit's private state (`UnitContext`)

Each runner owns one `UnitContext` per unit it resolves:

| Member | Replaces | Notes |
|---|---|---|
| `CommandBuffer` (private, encoder only) | `CommandScheduler::Current()` | per-recording shadows, barrier batch `m_pending`, rendering instance; encodes into a private fragment buffer, never into a native `VkCommandBuffer` |
| fragment: segments of encoded packets, no `Begin`/`Submit` | the recorder ring between `Begin` and `Submit` | segment i is closed where the serial path would flush mid-unit (EOP batches, `BufferFlushForEop`) |
| arenas: stream, staging, device, descriptor sets, mesh ring | `BufferCache::m_stream_buffer` etc., `DescriptorHeap` | allocations tagged `(unit, segment)` |
| epoch domain | `SyncEpoch::Current()` | memos keyed by a unit-local epoch |
| unit-local memos | `m_binding_memo`, `m_range_memo`, `m_written_epoch`, `TextureBindingMemo` records, shader-data dedup, `DescriptorSetReuse`, `DrawRun` record, `ActivityEpoch` | every memo is exact by its own keys (bufferCache.h `RangeMemo`, textureBindingMemo.cpp `HitImage`), so a private cold copy is exact; dropped at adoption |
| overlay | image states, GPU-dirty ranges, write ticks, content revisions, LRU touches made by the unit | reads see the overlay first, then live state |
| journal | none | predicates read from shared state, with the value and the version seen (section 6) |
| write log | the direct writes | applied by the committer in order |
| checkpoints | none | every K draws: fragment offset, overlay/log/journal lengths, shadow state, for prefix adoption (stage 3) |

**Prerequisite refactor (stage 0).** Today every cache operation records through
`m_scheduler.Current()`, and `Image` holds a `CommandScheduler&`. `CommandScheduler::CheckActive`
traps any recording off the GPU thread (`r/commandScheduler.cpp`). Every resolver entry point
(`DrawPrep::Engine::Commit`, `RenderExecutor::ExecutePreparedDraw`, `DispatchDirect`,
`TextureCache::FindImage`/`FindTexture`/`FindRenderTarget`/`FindDepthTarget`,
`BufferCache::ObtainBuffer*`/`SynchronizeBuffer`, `Image::Transit`, uploads, the tiler) must take
an explicit recording context (`RecordTarget`: command buffer, rings, memos, overlay, journal).
On the committer the context is the live state with journaling off. This is one mechanical change
per call chain; it lands alone, with no behaviour change, before anything else. Done for the
command buffer (section 9, "Stage 0 restructure"); rings, memos, overlay and journal join
`RecordTarget` with the runner state in stage 1.

**Native recording paths.** `CommandBuffer::Handle()`/`StateHandle()` drain the recorder and
record natively into the open `VkCommandBuffer` (`r/context.cpp`). A runner has no native buffer.
Any path that needs one aborts speculation of the rest of the unit ("serial from here"). Stage 0
counts them per unit; paths that matter are moved behind a sink (`HelperSink`,
`KYTY_CP_SINK_ROUTES`).

## 5. Shared state: treatment, conflict rule, fallback

Treatments: **P**, partitioned per unit; **L**, read live as a hint, with exact re-check and a
write log merged in guest order; **S**, stays on the committer (the runner stops speculating at
the first need). "Fallback: prefix" means adopt the draws before the first failure and resolve the
rest serially (stage 3; before stage 3, the whole unit is resolved serially).

### 5.1 Summary

| Structure | Treatment | Conflict rule: the runner's decision is invalid when | Fallback |
|---|---|---|---|
| Buffer map, page table, slots (`m_buffers`, `m_page_table`, `m_slot_buffers`) | L for lookups; S for create, join, delete | a structure version of a page the runner looked up moved (new per-page buffer versions, 5.2) | prefix |
| BDA page table | S | a structural change in the unit | stop speculating |
| Read-binding / range / written memos | P | never: unit-local, exact by their own keys | none |
| GPU-dirty ranges (`m_gpu_modified_ranges`), write ticks, content revisions | L + log | the exact `HasGpuDirtyBytes` (or the range fact) re-evaluated at commit differs from the hint | prefix |
| Tracker CPU-dirty and upload (`SynchronizeBuffer`, `ObtainBufferNow` stream choice) | L + log (upload bytes copied by the runner) | the range's `RangeSignature` moved since the runner read it | prefix |
| BDA sync pass (`SynchronizeBdaBuffers`, `TakeDirtiedRanges`), hot pages | S | not speculated: the runner journals "BDA pass needed at this draw"; the committer runs it at adoption if the epochs say so | none (deferred op) |
| Image lookup, identity, alias, ownership (`FindImage`, `FindRenderTarget`, `CommitGpuWrite`) | L for proven repeats; S otherwise | `PageVersion(page)` moved, or the `TryRepeatLookup` / `HitImage` conditions fail at commit | prefix |
| Image layout and access (`backing.state`) | P (assumed start state) + stitch | never invalid: fixed up at the boundary (section 7) | none |
| Image CPU-dirty refresh, `buffer_modified` | L when no-op; S otherwise | `RefreshIsNoOp` false at commit, or `IsTracked` changed | prefix |
| DCC / CMASK / HTile (`MaterializeDccClear`, `m_surface_metas`) | L when provably no-op; S otherwise | the `MetadataNoop` certificate (page versions, `KnownFillGeneration`, GPU-dirty state, `GuestKeysHold`) fails at commit | prefix |
| `TextureBindingMemo` | P (records), L (hits) | `HitImage` fails at commit | prefix |
| Ticks, deferred ops, lifetimes | P (provisional ids), renumbered at adoption | never | none |
| Rings: stream, staging, device, upload DMA, descriptor heap, dedup, set reuse | P (arenas) | never; out of arena space → wait or stop speculating | none |
| Pipeline cache | shared (already thread-safe) | the pipeline generation moved (`m_pipeline_generation`) | re-lookup at commit |
| Per-recording shadows, rendering instance, DrawRun | P | never | none |
| Labels, EOP interrupts, `WRITE_DATA`, DMA, occlusion, LOD stats | log (ordered effects) | never; effects run at adoption | none |
| Coherence log, `SyncEpoch` | L | read ranges hit by a log entry in `(g_spec, g_commit]` trigger the exact re-check | as the row it guards |
| `RenderMutex`, GPU-thread assertions | committer only | not applicable | none |

### 5.2 BufferCache structure

`BufferCache::FindBuffer` / `CreateBuffer` / `ResolveOverlaps` / `JoinOverlap` / `Register` /
`ChangeRegister` / `DeleteBuffer` / `RunGarbageCollector` / `RetireUnusedBuffers`
(`r/cache/bufferCache.cpp`) own the map, page table and slot vector. They hold no lock: only the
GPU thread uses them.

- Runner reads need (1) stable storage: slot vector chunks that never move, and `Buffer` objects
  reclaimed only after every runner that could hold them has passed a quiescent point; (2) a
  per-page structure version like `TextureCache::m_page_versions` (`textureCache.h`
  `NoteStructureChange`), bumped by `Register`/`Unregister`. Today's keys are global:
  `m_bda_structure_epoch` also moves on every map/unmap (`InvalidateBdaSynchronization`) and
  `m_unregister_epoch` on every unregister, so they would fail every unit after any structural
  change anywhere. The per-page version is written with release semantics before the map changes;
  a runner reads version, entry, version and fails the lookup on a mismatch (seqlock).
- Journal: `(page, version)` for each page a lookup visited; the result (`BufferId`, offset).
- Conflict: any journaled page version differs at commit.
- Create, join and delete stay on the committer. A runner that misses (no buffer covers the
  range, or the range spans buffers that would be joined) stops speculating at that draw.
  `KYTY_REBIND_AFTER_JOIN` already re-resolves within one draw (`renderDraw.cpp`,
  `renderCompute.cpp`); its re-resolution happens on the committer after the cut.
- BDA table writes (`ChangeRegister` → `WriteDataBuffer`/`Fill`) only follow structural changes,
  so they are S.

### 5.3 GPU-dirty ranges, write ticks, content revisions

- `m_gpu_modified_ranges` gains ranges on written bindings (`ObtainBufferNow`, the written paths)
  and loses them at downloads and readbacks (`DownloadBufferMemory`, `TryIssueSideReadback`,
  eager readbacks). `HasGpuDirtyBytes` reads it without a lock.
- Runner: reads the tracker's relaxed GPU mirror (`MemoryTracker::IsRegionGpuModifiedRelaxed`,
  as DrawPrep workers do) as a hint. The overlay adds the unit's own written ranges first,
  so a unit sees its own writes exactly.
- Journal: `(range, predicate "GPU-dirty", value)`.
- Write log: "add GPU-dirty `range`" and "note content write at segment s" (`NoteBufferContentWrite`,
  `MarkContentWritten`). Adds commute with each other. Subtracts happen only on the committer at
  readbacks; a subtract between speculation and commit moves `m_gpu_range_removals`, which makes
  the committer re-check every GPU-dirty predicate of the unit.
- Conflict: the exact predicate, evaluated at commit, differs from the journaled value.
- Missing coverage: a second GPU write over a range that is already dirty appends no coherence-log
  entry (`ObtainBufferNow` skips `Add` when `Contains`). That is harmless here, because the
  predicate is idempotent, but it means the coherence log cannot be the only filter for these
  predicates: the committer re-checks them all (cheap, one range-set probe each).

### 5.4 Tracker CPU-dirty state, uploads, BDA, fault coherence

- `SynchronizeBuffer` reads the CPU-dirty and hot bits, uploads the dirty pages, clears the bits,
  re-protects the pages and sets GPU bits for written ranges (`MemoryTracker`,
  `ForEachUploadRange`). Faults on guest threads set CPU-dirty bits concurrently, under per-region
  locks (`RenderContext::HandleFault` → `BufferCache::InvalidateMemory` →
  `InvalidateRegionOnWriteFault`). `RegionManager::m_serial` moves before any bit changes.
- Runner: reads the bits and `RangeSignature(range)` (lock-free, monotonic), copies the dirty
  bytes into its staging arena, and records the copy commands. It does not clear bits or protect
  pages.
- Write log: "settle `range` at signature σ": clear CPU bits, protect, set GPU bits if written.
- Commit: under the region lock, compare the signature with σ, then apply. A moved signature means a
  CPU write, or another unit's upload, landed in between: invalid from that draw.
- Granularity: the serial is per 4 MiB region, so an unrelated fault in the same region also
  conflicts. Issue 0005 counts 113 write faults per frame. If stage 1 shows false conflicts, a
  per-page signature (`RangeDirtiedSignature` is a start) is the fix, inside `MemoryTracker`.
- `ObtainBufferNow`'s stream-or-cache choice (`cpu && !gpu`) is journaled the same way.
- The BDA pass (`SynchronizeBdaBuffers`, `SynchronizeBdaBuffersNow`, `SynchronizeBdaDirtied` via
  `MemoryTracker::TakeDirtiedRanges`) consumes a destructive log and uploads every CPU-dirty page
  of mapped buffers. It is S: the runner journals the point where the pass would run (the
  `PrepareBda` call, `renderContext.cpp`) together with the epochs it found. The committer runs
  the pass at that point during adoption, recording into the unit's segment before the draw
  (5.11). The runner reserves a pre-draw slot in the segment for it. The pass uploads into buffers
  but never changes what later decisions of the unit read, other than the CPU bits (re-checked
  through signatures). That last point is an inference and must be verified in stage 1.
- Hot pages (`CollectHotPages`, `SettleHotPages`): S. A unit that touches a hot page stops
  speculating; stage 1 counts how often that happens.
- Readbacks (`ReadMemoryDrain`, `TryIssueSideReadback`, `CompleteSideReadback`) run on the GPU
  thread through `SendCommandSync`, between ops (service commands). They are committer-side
  events between units. Their tracker changes move signatures and log `TrackerReadbackUnmark`.

### 5.5 TextureCache identity, aliases, ownership

`TextureCache::FindImage` can insert, expand, alias, copy, free and materialize metadata.
`FindRenderTarget`/`FindDepthTarget` mark images GPU-modified (`MarkImageGpuModified` → a new
content serial), claim bytes (`CommitGpuWrite`: `DisownBytes`/`OwnBytes` across overlapping images),
and set up download tracking. All of it runs under `TextureCache::m_lock` (a `TrackingSpinLock`),
except the metadata materialization after the lock.

- Runner: only **proven repeats** are speculated: `TextureBindingMemo::HitImage` (registered, no
  `depth_id`, no `needs_rebind`, residency, `PageVersion` unchanged, alias partner checks) for
  textures, and `TryRepeatLookup` for colour and depth targets (`colorRenderTarget.cpp`
  `FindTargetImage`). The runner reads under `m_lock`, as the memo's revalidation does. Anything
  else (a miss, an insert, an expand, a depth/colour alias) stops speculation at that draw.
- Journal: `(page, PageVersion)` for each page, plus the `HitImage`/`RepeatLookup` record.
- Write log, per target binding: "mark GPU-modified (new content serial)", "commit GPU write
  claim", "track download", LRU and `tick_accessed_last` touches (ticks are translated, 5.8).
- Conflict: a page version moved, or the commit-time `HitImage`/`TryRepeatLookup` check fails.
  `CommitGpuWrite` is idempotent when the image already owns the bytes
  (`alias_owner` set): the committer applies it as logged. When it does not own them, the runner
  stops speculating at that binding, because the claim disowns other images, which other
  decisions read.
- `m_page_versions` is an array of `std::atomic<uint64_t>`, written relaxed under `m_lock`
  (`NoteStructureChange`) and read relaxed without it (`PageVersion`).
- `g_image_state_epoch` moves on every transition (`image.h`). It cannot be a cross-unit key. It
  only ends draw-run continuations, which are unit-local here.

### 5.6 Image layouts and access

`Image::GetBarriers` (`r/image/image.cpp`) reads `backing.state` (`VulkanImageState`: stage,
access, layout, `guest`) and `subresource_states`, then decides on and records the transition
through `Image::Transit` → `CommandBuffer::BatchImageBarriers` (`r/context.cpp`). The layout ends
up in descriptors (`descriptors.cpp`: `binding.layout = image.backing.state.layout`) and in the
depth attachment choice (`depth_stable_attachment_layout`, `AdoptState` in
`AcquireRenderTargets`).

- Runner: at the first touch of an image in the unit, it copies the image's live state
  (`Image::TryReadState`, a per-image seqlock held by `GetBarriers` and `AdoptState`) into the
  overlay as the **assumed start state**, and journals it. Later reads and writes in the unit use
  the overlay. The runner records barriers exactly as the serial code would from the assumed state.
- Never invalid: the committer conforms the actual state to the assumed one at the boundary
  (section 7). Because the unit then starts from exactly the state it assumed, the descriptor
  layouts and depth layouts it recorded stay correct.
- Write log: the unit's final state per image. It is applied at adoption.

### 5.7 Image CPU-dirty refresh, DCC, CMASK, HTile

- `RefreshImage` → `InitializeImage` detiles and uploads CPU-dirty images and re-protects pages
  (`TrackImage`). This is S. A runner speculates a binding only when `RefreshIsNoOp` holds
  (`textureBindingMemo.cpp`); otherwise it stops. Journal: "image i refresh no-op, tracked". The
  committer re-checks it.
- `MaterializeDccClear`/`MaterializeCmaskClear` may clear, write backing, read memory back
  (`BufferCache::ReadMemory`, which can submit) and change `image.info.metadata`. This is S,
  except for the `MetadataNoop` certificate (`textureCache.h`), which the runner journals and the
  committer re-checks (page versions, `KnownFillGeneration`, GPU-dirty state, `GuestKeysHold`).
- HTile clear state (`m_surface_metas`, `ClearMeta`, `TouchMeta`) is a consume-once token. A draw
  that touches it (a depth clear, a depth target with a pending clear) stops speculation. The
  runner journals `m_surface_meta_generation` for depth targets it bound without touching the
  token; a moved generation invalidates that draw.
- `ConsumeMetadataColorOperation` (EliminateFastClear, DccDecompress): S.

### 5.8 Scheduler ticks, deferred operations, lifetimes

A tick is one recording, one pooled `VkCommandBuffer` and one queue submit (`MasterSemaphore`,
`CommandPool::Commit`, `CommandScheduler::Submit`). About 60 sites read `CurrentTick`. The
consumers split into two kinds:

- **Completion keys** (a lifetime ends when the tick completes): `StreamBuffer::Commit` watches,
  `UploadDma` spans and stage tick, `DescriptorHeap` pool retirement, `DeferOperation`/
  `DeferPriorityOperation`, occlusion slots, LOD stats, `tick_accessed_last`, write ticks,
  eager readbacks, deferred labels (`AddDeferredLabel`), EOP timestamps. In a runner these take a
  **provisional tick** `(unit, segment)`. A provisional tick with no mapping counts as not
  complete, so nothing it guards is reclaimed early.
- **Same-recording keys** (equality only): shader-data dedup (`descriptors.cpp`
  `UploadShaderData`), `DescriptorSetReuse`, shader-write retag, the DrawRun certificate,
  occlusion batch asserts, the idle-flush counter, `TextureBindingMemo` tags. These take the
  provisional tick as an opaque id; nothing needs a mapping.

Renumbering at adoption: the committer submits the committer's open recording if any, then for
each segment s of the unit: `Begin` with a pooled buffer and `t = CurrentTick()`, the segment's
packets, `Submit`. It records the mapping `(unit, s) → t` before the `Submit`. Then it moves the
segment's deferred operations into the scheduler's pending queues with tick t, appended in order.
`PopOperations` requires sorted ticks (`commandScheduler.cpp`), and adoption order is tick order.
It also translates arena watches, upload-DMA stage values and the write log's ticks through the
mapping. A discarded unit's arenas are released at once: the GPU never saw them.

Mid-unit `Wait(CurrentTick)` (ring wrap in `StreamBuffer::WaitPendingOperations`, occlusion slot
reuse, `faultManager`) cannot be done by a runner: it stops speculating at that point.

### 5.9 Rings and pools

`StreamBuffer` (stream 64 MiB, staging, download, device 128 MiB, texture staging, mesh ring),
`UploadDma`, `DescriptorHeap` and the dedup tables have no locks and assume one recording thread.

- Each runner gets fixed **arena** slices: carved from the same rings at startup (guess: 16 MiB
  stream, 32 MiB device per runner), or separate `StreamBuffer` instances. Watches are provisional
  until adoption.
- Upload DMA: one stage value per segment. The committer attaches it to the segment's submit
  dependency at adoption (`CommandScheduler::SetSubmitDependency` has `SubmitDependencySlots = 2`
  per recording today; a unit needs one per segment, attached at adoption).
- Descriptor heap: one per runner. Pools retire at translated ticks.
- Arena exhausted: the runner waits for earlier adoptions to complete on the GPU if its oldest
  allocations belong to adopted units. If they belong to its own unadopted unit, it stops
  speculating.

### 5.10 Pipeline cache

`PipelineCache` lookups and creation run under `m_mutex`. The last-key memo is `thread_local`,
validated against `m_pipeline_generation`. `FindGraphicsPipelineForPlan` uses `TryLock`.

- Runners use the plan path and `TryLock`. A creation would hold the lock for tens of
  milliseconds (`pipelineCache.h`), so a runner that would create a pipeline journals the key, and
  the committer creates it at adoption, as today. Journal: the generation.
- Conflict: the generation moved and a re-lookup gives another handle. The committer patches the
  bind-pipeline packet, or cuts at that draw.

### 5.11 Per-recording state

`CommandBuffer` holds `m_rendering`, `m_render_state`, `m_rendering_serial`, `m_pending` (the
barrier batch), `m_last_memory`, `m_epoch_clean`, `m_feedback_keep`, bound pipelines, descriptor
states and epochs, and push constants (`r/render.h`). `DynamicState` and the DrawRun record `m_run`
sit beside it.

- All of this is **P**: the unit's private `CommandBuffer` starts as `Begin` leaves it
  (`context.cpp`). Because a speculated unit starts at a submission start, where the serial path
  also starts a fresh recording, the serial and parallel streams begin from the same state.
- `ActivityEpoch` (`drawRun.cpp` `g_activity`) is global; it becomes unit-local. Without that,
  other units' activity ends the unit's draw runs spuriously.
- At each segment end the runner does what `Submit` does before ending a buffer: `EndRendering`,
  `FlushBarriers`, `CloseDirectWindow` (`commandScheduler.cpp`).
- The BDA pass slot (5.4) is an empty marker in the fragment. If the committer runs the pass at
  adoption, it records the pass's copies and barriers into a side fragment that is spliced in at
  the marker. Those are batched upload copies, a barrier pair per flush (`RequestUploadCopy`).

### 5.12 Guest-visible effects

Today EOP labels in `KYTY_LABEL_MODE=record` are written with `memcpy` at resolve time
(`CommandProcessor::WriteAtEndOfPipe` in `graphicsRun.cpp`, when `TryDeferLabel` declines), along with
`NoteCpWrite`. Interrupts go through `DeferPriorityOperation` at `CurrentTick`
(`r/sync.cpp`). `WRITE_DATA`, `DMA_DATA`, `COPY_DATA`, `DUMP_CONST_RAM`, the reference clock,
occlusion and LOD-statistics writes write guest memory from the CP thread.

- A runner executes none of these. It appends them to the write log with their arguments and
  provisional tick: "label write (addr, value)", "deferred label (addr, value, (unit, s))",
  "interrupt", "data write"... The committer executes them at adoption in op order, with the code
  that runs them today (`CommandProcessor::Exec*` bodies, split into "decide" and "effect").
- Draws after a CP write in the same unit that read the written range: the runner sees the
  range as written by its own unit (overlay) and does not speculate draws whose decisions read
  it, i.e. a CP-written range in the unit's read set. Count in stage 1; guess: rare inside a unit,
  since a GPU read of a CP-written label normally sits behind a wait, which ends the unit.
- Occlusion: one global pool, a per-recording batch reduced in the pre-submit hook
  (`occlusion.cpp`). Occlusion queries are S in stages 2-3; a unit that begins one stops
  speculating. Stage 4 gives each runner a slot range.
- `BufferFlushForEop`'s counters (`m_deferred_eop_flushes`, `m_packets_since_eop_request`) are
  reset by the `BufferFlush` that ends the previous submission. The runner replays them from zero
  and closes a segment where the serial path would flush. These flushes are deterministic in the
  op stream (`KYTY_SUBMIT_MIN_INTERVAL_US=0`, the default).
- `MaybeFlushIdleGpu` depends on GPU progress, which the runner cannot know. Runners never idle-
  flush; the committer submits segments as it adopts them, which is where the GPU gets work early.
  `TakeEagerFlushRequest` (eager readbacks) is journaled, and the committer flushes after the
  segment at adoption.

### 5.13 Coherence log and SyncEpoch

`Coherence::Log` (`hg/coherenceLog.h`) records every transition that changes whether a guest range
is clean or which copy is authoritative: buffer dirty add/subtract, publications, image
register/unregister/GPU-modified/clear, tracker marks, map/unmap, CP writes. `Check(g0, g1, ranges)`
is conservative.

- A runner records `g_spec = Generation()` at unit start. At commit, the committer calls
  `Check(g_spec, Generation(), unit read ranges)`. If the answer is `Clean`, every journaled
  coherence-type predicate (GPU-dirty, clean-for-backing, image GPU ownership, map state) holds
  without evaluating any of them. On `Conflict`, `Unknown` or `Overflow`, it evaluates them one by
  one. This is `CertificateHolds`'s order of checks, at unit scale.
- The ring holds 16K entries (`Log::Capacity`). One unit's window between speculation and commit
  must stay inside it; `Overflow` only costs the per-predicate path.
- `SyncEpoch` (`hg/syncEpoch.h`) advances at every fence and every slice. Memos keyed by it are
  unit-local in runners (4), so runners never compare a global epoch with a memo entry. The
  committer advances the global epoch exactly where the serial path does: the `FlagAdvanceEpoch`
  flags of the adopted unit's ops, replayed at adoption.

### 5.14 RenderMutex and thread checks

The committer takes `RenderMutex` around each adoption as it does around each draw
(`renderContext.h`). Runners never take it. Other threads that mutate caches under it
(presentation, captures) do so through the same functions, so their changes move the same
versions and log entries the journal checks. `CheckActive` gains a runner role that may encode
into a private `CommandBuffer` and must not touch `Current()`: a thread inside
`CommandScheduler::RunnerScope` stops the emulator in `CheckActive`, `Current` and
`CommitterTarget`.

## 6. Commit protocol

When the committer reaches a speculated unit u (in `ResolveSubmission`, at its first op):

1. **Wait or take over.** If the runner has not finished, the committer waits up to
   `KYTY_RESOLVER_WAIT_US` (guess: 50 us). After that it cancels the runner at its next
   checkpoint and adopts what is finished, as if it had failed there.
2. **Validate, draw by draw, in journal order.**
   - Coherence log check over the unit's read ranges (5.13). If clean, every coherence-type
     predicate passes.
   - Version predicates: buffer page versions, `PageVersion`, `m_surface_meta_generation`,
     `KnownFillGeneration`, the pipeline generation. Each is a compare.
   - Signature predicates (`RangeSignature`): checked during the apply step, under the region lock
     (step 3).
   - DrawPrep certificates the runner accepted: `CertificateHolds` again over
     `(runner's generation, now]`. This is cheap when the log is clean.
   - Exact re-evaluation for the predicates the log check flagged.
   - The first failing draw d ends the valid prefix.
3. **Apply the write log through the prefix.** Settle uploads (compare signature, then clear,
   under the region lock; a mismatch moves d back to that draw and stops), add GPU-dirty ranges,
   content revisions, image final states, LRU and tick touches, memo-irrelevant bookkeeping,
   CP-visible effects in op order, `SyncEpoch` advances, DrawPrep slot retirement, op pops,
   `NoteExecuted`.
4. **Stitch (section 7).** Conform barriers for images whose actual state differs from the
   assumed state.
5. **Submit the segments** of the prefix with real ticks (5.8). Segments are copied into the
   recorder ring, or the ring links the runner's buffer.
6. **Continue serially from d**, if d is inside the unit. Before stage 3 the committer discards
   the whole unit (d = 0). From stage 3 it takes over the unit's `CommandBuffer` at the last
   checkpoint ≤ d. The shadows there describe exactly the adopted prefix. It truncates the
   fragment, overlay and logs to the checkpoint, drops the unit-local memos, and resolves the
   remaining ops with today's code, recording into the open segment that is submitted with the
   rest.

Cost on the committer per adopted draw (guess, to be measured in stage 1): ~30-60 journal
entries (11 textures, targets, V# buffers, pages) at a few ns each, ~10-30 log entries applied,
and the segment copy (~200 bytes per draw). That is ~0.5-1.2 us against ~5.8 us. The per-unit
fixed cost (log check, stitch, submits) is guessed at 10-40 us, under 0.5 ms per frame at the
five to ten units a frame has.

## 7. Stitching at unit boundaries

### 7.1 Images

At unit start the runner assumed, for each image it touched, a start state `A(i)` (5.6). At
adoption the actual state is `S(i)`, left by everything the committer has done before u. For
each i with `S(i) ≠ A(i)`:

- **Same layout and subresource shape, different stage or access, and the unit's first barrier
  on i exists:** patch that barrier's source stage and access to `S(i)` in the fragment (the
  runner records the fragment offset of each image's first barrier). The fragment is still
  private, so the patch is a store, not a ring back-patch. If the serial `TransitIsNoOp(S(i) →
  destination)` would also have recorded that barrier, the result is byte-identical to the
  serial stream.
- **Otherwise:** emit a **conform barrier** `S(i) → A(i)` at the start of the unit's first segment
  (one batched `pipelineBarrier2`, per subresource when the shapes differ). After it, the image is
  in exactly the state the runner assumed. Every barrier, descriptor layout and attachment
  layout the unit recorded is then correct. This is the D3D12 model of recording with assumed
  states and fixing up at submit. It is valid Vulkan, and the image's content is preserved: the old
  layout is never `UNDEFINED`. It is not byte-identical to serial: verify classifies it as
  "equivalent" (section 8).
- The unit's final state per image becomes the live state, applied in step 3.

Expected conform count per boundary (guess): low. The runner snapshots `A(i)` after the committer
has finished unit u-1 or earlier. Consecutive G-buffer units leave their render targets in the
same attachment layout, and textures in the shader-read layout. Stage 1 counts conforms per
boundary.

### 7.2 Buffers

No per-buffer barrier state exists. A writing draw records a global memory barrier after itself
(`ShaderWriteBarrier`, `r/pipeline/shaderResourceBarrier.cpp`: the writer's stages to
compute | all-graphics | transfer). Indirect arguments get `IndirectArgumentsBarrier`. A
barrier's second scope covers every later command in submission order on the queue, so a later
unit is ordered after an earlier unit's writes without anything at the boundary. Within a unit,
the batcher's elision state (`m_last_memory`, `m_recorded_since_flush`) starts fresh, as it does
in the serial path at the tick start. Nothing is stitched.

### 7.3 Ticks and lifetimes

Provisional `(unit, segment)` ids become real ticks at adoption, in order (5.8). Same-recording keys
need nothing. Completion keys are translated. Deferred operations are appended to the pending
queues in tick order.

### 7.4 What is lost at a boundary

Render-instance continuity, barrier sinking and draw-run continuation across units. All three end
at a submission start in the serial path too, because `BufferFlush` → `Submit` ends rendering and
`Begin` resets the shadows. So nothing is lost for units that start at a submission start, the only
ones speculated before stage 5.

## 8. Verify mode

`KYTY_PARALLEL_RESOLVER=verify|exit`. Runners speculate every unit as in production. The committer
resolves every unit serially anyway, with journaling on its own context, and compares. Nothing
speculative reaches the GPU. This is stage 1's product.

**Determinism first.** The serial path is not deterministic across runs: `MaybeFlushIdleGpu`
depends on GPU progress, and `KYTY_SUBMIT_MIN_INTERVAL_US` on wall time. Verify compares inside
one run (runner against committer on the same unit), so cross-run determinism is not needed. The
runner's segment ends must match the committer's flushes, though, so verify sets
`KYTY_IDLE_FLUSH_DRAWS=0` and leaves `KYTY_SUBMIT_MIN_INTERVAL_US` at 0.

**What is compared, per unit:**

1. **Encoded stream.** The serial segment's packets, between the committer's `Begin` and
   `Submit`, are canonicalized and folded with `CommandStream`'s per-packet hashing
   (`r/commandStream.h`, the `cb_digest` of `KYTY_CP_RECORDER_VERIFY`). The same is done for the
   runner's adopted fragment after stitching. Canonical form:
   - `Begin`/`Submit` packets are excluded (they carry the buffer and tick);
   - provisional ticks are replaced by segment index;
   - ring and arena offsets are replaced by the XXH3 of the bytes uploaded there;
   - descriptor-set handles are replaced by the hash of their writes.
   Results:
   - **identical**: digests equal with no conform barrier;
   - **equivalent**: equal after dropping conform barriers and the source fields of first barriers
     that were patched, while the conform's old state equals the serial actual state;
   - **mismatch**: anything else.
2. **Effects.** The write log against the serial effects, captured by journaling the committer's
   writes: label and data writes, deferred labels with segment index, interrupts, `SyncEpoch`
   advances.
3. **End state.** A digest of the shared state each unit touched, after the unit:
   - image states, owners and content serials;
   - GPU-dirty ranges, tracker bits and signatures of journaled ranges;
   - buffer page versions;
   - the live memo tags the unit inserted (on the committer side only).
4. **Decision trace.** In the speculative and serial journals, the first differing entry is logged
   with the draw's op sequence and packet. This is the first divergence, as in the dynarec oracle
   practice.

**Guest races.** A CPU write between the runner's read and the committer's read changes a
signature. The runner's journal then fails validation; that is a conflict, counted, not a
mismatch. Bytes a runner copied without a signature change, but which differ from the committer's
copy, are a guest race the runner missed. They count as `ParallelResolverReadDivergences`, like
`CpSeqVerifyReadDivergences` (`cp/cpOps.h`, class E2), and do not stop `exit`. A journal that
validates while the streams mismatch is a design bug: it is counted and logged, and `exit` stops.

**Counters** (`Profiler::FrameEvent`, and process totals for tests, like `DrawPrep::Totals`):
- units speculated, adopted whole, adopted in part (draws), discarded;
- the first failure by rule (buffer page, image page, signature, GPU-dirty, refresh, metadata,
  pipeline, structural stop, native path, arena, occlusion, hot page);
- conform barriers and patched barriers per boundary;
- committer ns per adopted draw, runner ns per draw;
- verify identical / equivalent / mismatch.

**Extending the existing modes:**
- `KYTY_CP_RECORDER_VERIFY` (`r/commandRecorder.h`): the canonical digest is a second digest beside
  `cb_digest`, computed at encode on both sides. Replay verification stays as it is: it checks
  replay against encode, which is orthogonal.
- `KYTY_DRAW_RUN=verify` (`r/drawPrep/drawRun.h`) and `KYTY_DRAW_PREP_VERIFY` run inside runners
  unchanged. Their comparisons are unit-local.
- `KYTY_CP_SEQ_VERIFY` stays the oracle for the ops themselves. The unit table is transport, not
  compared, like `StreamBegin`.
- **CP bench** (`tests/ShaderRecompilerComputeTests.cpp` `RunCpRecorderBench`,
  `--cp-recorder-bench`, game shape in `KYTY_CP_RECORDER_BENCH_SHAPE=game`): add
  `KYTY_CP_RECORDER_BENCH_UNITS=n`, which splits the stream into n guest submissions through
  `GuestGpu::Submit`, so the sequencer, the unit table and the runners are exercised. Add
  `KYTY_CP_RECORDER_BENCH_HAZARDS`, with cross-unit cases that must fall back or stitch:
  - a compute write read by the next unit;
  - a render target used by consecutive units in different layouts (a conform);
  - a CPU write between units (a signature conflict);
  - a buffer join (a structural stop);
  - a label written in one unit and waited on in the next (an ordering point).
  It prints committer and runner instructions per draw (the perf counter it already reads),
  adoption share and conforms, and checks the rendered target against the serial run (it already
  has a rendered-target check, 28c97f41). The same cases become ctest variants in
  `parallel_resolver_{off,verify,on}`.
- **Real frames:** plan 0011's capture and replay (`astrobot-linux` `docs/plans/0011`) is the test
  bed for adoption rates on game frames. Until it exists, stage 1 runs in a game session with
  `ctl` reading the counters.

## 9. Staged plan

D = 5,000 draws per frame; c = 5.8 us serial cost per draw; G = ~21.6 ms GPU frame on the PC (p50, timestamps; section 2).
h = share of draws adopted; a = committer cost per adopted draw (guess 0.5-1.2 us);
o = runner overhead over serial (journal, overlay, cold memos; guess 20-40 %).

### Stage 0: restructure and measure (no behaviour change)

- The explicit recording context through every resolver call chain (4).
- Per-page buffer structure versions (5.2); a per-image state seqlock (5.6); atomic
  `m_page_versions`.
- Unit boundaries in the sequencer, as counters only. Per unit, count: ops by kind, draws,
  dispatches, lockstep ops and their position (first op of the submission or not), native-path
  uses, structural changes (`TextureCacheStructureChanges` exists; add buffer ones), hot-page
  touches, occlusion use, CP-written ranges read in the same unit.
- Gain: 0. Measure: CP bench instructions per draw unchanged within spread; game fps unchanged
  (`tools/measure.py --on pc`).
- Risk: the refactor is wide (every cache entry point). Done as one mechanical pass per owner
  (BufferCache, TextureCache/Image, descriptors, tiler), each its own commit.
- Exit criterion: at least 60 % of draws sit in units that start at a submission start, are not
  behind a lockstep op, and need no S operation (guess at the threshold). If far fewer, go to
  stage 5's question first, or stop and spend the effort on per-draw cuts.

#### Stage 0 unit counters (2026-12-08)

`KYTY_CP_UNIT_CENSUS=1` (`cp/unitCensus.h`, default off, one branch per op when off) counts units
at two levels from the resolver's op loop (`ResolveSubmission`): guest units end at `StreamBegin`,
lockstep ops and flips; resolver units also end where service commands ran between two ops and
where a slice ended (other queues ran). A unit is structured once a buffer registration (the
structure log) or an image registration (the coherence log) lands while it is open; "prefix" draws
are those before the first one. Lines `UnitCensus 10s:` in the game, `UnitCensus total:` at the
end of a replay. Not counted: native-path uses, hot-page touches, occlusion use, CP-written ranges
read in the same unit. The restructure items are below ("Stage 0 restructure").

Aerial Garden on the PC (`measure.py --on pc`, batch `unit-census`, `level-measure.json`, three
in-level 10 s windows), per frame:

- 5 graphics submissions, ~7,000 ops, ~5,000 draws, 208 dispatches; 241 lockstep ops: 240
  `WaitRegMem` and one `WaitFlipDone`, all but one after the submission's first draw or dispatch.
- Every lockstep op passed when first executed (no unit started after a suspended wait), in the
  game and in the aerial-4 replay.
- Guest units: 30-31 % of draws in units that start at a submission start, 69-70 % in units that
  start after a wait. Structure changes are rare once warm (0.2-0.7 structured units a frame;
  clean draws 23.5-29.8 % and 63.2-67.1 %). 87-88 % of draws sit in units of 256 draws or more
  (2 units of 1,024+ hold 54 %); 184 units a frame hold no draw (wait, dispatch, wait).
- Resolver units: 55-60 service-command breaks and 6.5-7.4 slice resumes a frame split them;
  units that start at a submission start hold 1.6-2.7 % of draws, after a wait 22-27 %, after
  service commands 39-40 %, after a resume 31-37 %.
- The aerial-4 replay (30 frames from a restored state) agrees on units and waits but has more
  structure changes (10.6 structured guest units a frame; clean 31.7 %, 44.2 % with prefixes).
- Cost: replay GPU-thread instructions per frame with the census compiled in and off 162.1-162.3
  M against 162.0-163.5 M without it; with it on, the game's CP ran 164.7 M per present against
  about 157 M.

Exit criterion: not met. Units that start at a submission start, behind no lockstep op, with no
structure change hold about 30 % of draws as guest units and under 3 % as the resolver splits
them today, against the 60 % asked. Two things decide whether the design can pay: speculation past
waits (stage 5; every wait passed at its first execution, so a guess that it passes was always
right here), and whether service commands and compute slices can be held to unit boundaries
instead of ending units (they split 70 % of the draws). With both, about 97 % of draws are in clean
guest units, most of them in units of 256 draws or more.

#### Stage 0 prerequisites: service commands, slices and waits (2026-12-08)

The census now also counts, per frame:
- service boundaries, by the kinds of command that ran (`ServiceKind`, `guest_gpu/serviceKind.h`);
- the commands that ran between slices;
- why each slice ended, and what ran before it resumed;
- for each graphics wait, the path it passed by and the last command-processor write to its address.

Aerial Garden on the PC (`measure.py --on pc`, batch `resolver-census`, fork 6a8fc5a6, five
in-level 10 s windows of 5,200-6,000 draws a frame), per frame:

**1. Service commands and slice resumes.** Every service command is a `GuestGpu::SendCommand`
closure that the GPU thread runs between two ops (`ResolveSubmission`) or between slices
(`ThreadRun`). The kinds:

| kind | issuer (owner) | why it runs on the GPU thread | boundaries/f | to the next guest boundary? |
|---|---|---|---|---|
| `DeferredLabel` | the completion runner, after the label's tick completed (`CommandProcessor::TryDeferLabel`) | a label page may be write-protected; only the GPU thread may take the fault and its readback | 18.6-41.4 | yes |
| `GdsEopRead` | the same (`TryDeferGdsRead`) | the same | 0 | yes |
| `OrderedInterrupt` | the same (`WriteAtEndOfPipe`, interrupt-only events) | it must follow the labels before it | 0 | yes |
| `EagerReadNote` | a guest thread's served read fault (`BufferCache::ReadMemory`) | tracker state is the GPU thread's | 0 | yes |
| `FaultReadback` | a guest thread's fault on GPU-owned bytes (`BufferCache::ReadMemory`, `SendCommandSync`) | it needs the scheduler and the tracker; the guest thread is stopped until it returns | 0.2-0.4, and 0.8-1.0 with labels | no |
| `Unmap` | a guest unmap (`RenderContext::UnmapMemory`, `SendCommandSync`) | the same; the caller waits | 0 | no |
| `Harness` | capture, replay, tests | | 0 | no |

Between slices, 33-94 label writes and 0.1-0.3 fault readbacks a frame ran as well.

Slices that end before their submission's end:
- yields, 4.4-5.7 a frame (`CommandProcessor::MaybeYieldSlice`, `KYTY_GFX_SLICE_DRAWS=512`, only
  when a compute queue is runnable). Every one resumed after a compute slice.
- starved slices, 0.8-1.1 a frame: the sequencer had no op ready, and the slice ended after 2 ms or
  because a compute queue was runnable. Of these, 0.6-0.8 resumed after a compute slice.
- no suspended waits in the level.

Moving label writes, GDS copies, ordered interrupts and eager notes to the end of the open guest
unit keeps guest-visible order:
- They already run after their tick completed, later than the op that issued them, and nobody
  waits for them.
- The queue is FIFO, so their order holds. The only change is when the guest sees them, as if the
  GPU had finished later.
- The CP's own waits see a pending label through the CP-visible overlay (`KYTY_LABEL_MODE=split`),
  so holding a label never fails a wait.

A yield moved to the unit's ordering point gives the compute queues an interleaving that a wait in
the same place already allowed. Fault readbacks and unmaps stay at the next op: holding them
would stop a guest thread for up to a unit (two units a frame hold 1,024 or more draws). Starved
slices stay, because they run compute while the sequencer is behind.

Landed (`perf(resolver): hold async service commands and slice yields`): `ResolveSubmission`
runs only `IsSyncService` commands while a guest unit is open. It honours a yield only after a
lockstep op or a flip. On the aerial-4 replay the resolver's units are then the guest units: 246
a frame, the same starts, sizes and clean shares. The op digest is unchanged, and verify mode
shows 0 mismatches.

In the game (Aerial Garden on the PC, `measure.py --on pc` batch `unit-census-hold`,
`level-measure.json`, one run, last two in-level 10 s windows), per frame:
- service-command breaks 55-60 -> 1.4 and slice resumes 6.5-7.4 -> 0.2;
- resolver starts: submission 5.0 units, 26.5 % of draws (26.4 % clean); after a wait 240.6
  units, 66.6 % (66.1 % clean); after a service command 4.8 %; after a resume 2.1 %;
- guest starts unchanged: submission 31.1 % (30.9 % clean), after a wait 68.8 % (68.0 %);
- waits: 237.6-239.7 on the queue's own label through the overlay, about 2 on a compute label.

With speculation past self-label waits, about 92 % of the level's draws are in clean speculable
units. Fps (29.3 against 28.8 before) is not a result: one run each, and another agent's Rust
build loaded the PC at its start.

**2. Speculation past waits.** What the graphics waits read, per frame:
- 239.2-239.6 pass on the CP-visible value of an end-of-pipe label that the graphics queue wrote
  earlier in the same submission (`IsSelfLabelWait`: the stream's last CP write, with a passing
  value);
- about 1 passes on a compute queue's pending label, and about 1 on a compute label already in
  memory;
- under 0.1 on the queue's own label already in memory;
- none on a value the command processors did not write (the guest CPU or a shader).

The compute queues wait 20 times a frame; their waits are not resolver units.

On hardware, a wait on the queue's own end-of-pipe label drains the pipeline. Kyty orders the GPU
work itself, the label's value is known when its op is parsed, and `KYTY_CP_WAIT_JOURNAL=1` (in the
preset) already lets the sequencer parse past such waits. For 99% of the graphics waits, the
outcome follows from the op stream; it is not a guess. A runner starting a unit past one needs:
- **the start state:** the sequencer's register snapshot after the wait, which exists because the
  sequencer parsed past it;
- **validation:** the committer executes the wait before it adopts the unit. The wait must pass
  without suspending. A foreign write to the label, from another queue or the guest CPU, makes it
  fail and the unit is dropped. Bytes the GPU wrote before the wait are readbacks (S, 5.4), where
  the runner stops anyway;
- **the open recording:** the unit continues the committer's command buffer (stage 5, second
  part). This is the remaining cost of these units. Flushing at each of the 240 waits a frame
  would add 240 submits, so stitching the per-recording shadows is the way, and stage 1 measures
  its conforms.

The two compute-label waits a frame guard the compute queue's output, which later draws read.
They stay unit boundaries.

**Shares of draws.** Clean draws in speculable units, per in-level window:
- today: units that start at a submission start hold 4.6-12.5%;
- with (1) alone: 17.0-25.6%;
- with (1) and (2): units after self-label waits count too, which gives 79-98% (79.0, 87.9, 89.1,
  81.3 and 98.2%), less the units after the two compute-label waits.

Stage 1 is a go with both (1) and (2), above the 60% exit criterion. It needed stage 0's
restructure first (below). It covers units at submission starts and after self-label waits, and
its first measurements are the open-recording conforms and the adoption rate.
Without (2) it is not: 17-26% is under the criterion.

The units are large: two a frame hold about 54% of the draws, which bounds stage 2's alternation,
as its risks already say.

#### Stage 0 restructure (2026-12-09)

No behaviour change: aerial-4 replay op digest `3f6b09863474f605` and resolution digest
`4486fe6a394e5209` at every step, verify mode 0 mismatches, CP bench instructions per draw within
run-to-run spread.

- `RecordTarget` (`r/recordTarget.h`) names the command buffer a resolver path records into. It
  is a parameter of the buffer cache's lookups and uploads (`ObtainBuffer*`, `SynchronizeBuffer`,
  `UploadBatch`), `TextureCache::FindImage`/`TryRepeatLookup`, `Image::Transit`, the executor's
  binding chain (`PrepareBindings`, `RebindBuffers`, `RebindImages`, `ResolveTexture*`,
  `PrepareGraphicsBindings`) and shader-data uploads. Draw and dispatch roots pass the buffer they
  were given; committer-only callers pass `CommandScheduler::CommitterTarget()`.
- S paths (5.1) keep `Current()`: BDA sync, readbacks, structure changes, CP writes and copies,
  DCC, blits, the fault manager, occlusion and LOD stats. So does the tiler: its callers are
  uploads on `RefreshImage`, downloads and alias copies, all S, so the planned tiler commit has
  nothing to carry. A runner never reaches them; the runner role traps it if it does.
- `Image::TryReadState`: a seqlock (`m_state_sequence`, odd while `GetBarriers` or `AdoptState`
  writes) copies `backing.state` and whether per-subresource states exist on any thread (5.6).
- `TextureCache::m_page_versions` is atomic and allocated with the cache (5.5).
- `CommandScheduler::RunnerScope` marks a runner thread (5.14).

Not done: per-page buffer structure versions (5.2), and the census items the unit counters do not
count (native-path uses, hot-page touches, occlusion use, CP-written ranges read in the same unit).

### Stage 1: shadow speculation with full serial validation (verify mode)

- One runner speculates the next speculable unit. Its fragment is never used. The committer
  resolves serially, validates the runner's journal against what it actually did, and compares
  streams (section 8).
- Gain: 0 by construction. Cost: one more busy core (the PC's guest job workers are ~70 % idle,
  issue 0005), plus contention on `TextureCache::m_lock`. Measure: the resolver's instructions per
  present must not move outside spread.
- Measure: h (adoption rate if adopted), the failure breakdown, conforms per boundary, runner
  ns per draw (gives o), validation cost (gives a), verify mismatches (must be 0).
- Risk: low; it ships off by default and adds no GPU-visible change.

#### Stage 1 as built (2026-12-09)

`KYTY_PARALLEL_RESOLVER=verify` (`cp/parallelResolver.h`, off by default; needs
`KYTY_DRAW_PREP=parallel` and the sequencer thread). What exists:

- **Unit table.** The sequencer marks a `WAIT_REG_MEM` that `IsSelfLabelWait` passes with
  `FlagSelfLabelWait` (`cpOps.h`). Speculable units start at `StreamBegin` or after such a wait;
  every other lockstep op, flip, handoff and stream end ends speculation.
- **Runner.** One thread (`ResolverRunner`, `CommandScheduler::RunnerScope`) follows the op ring
  with `CpSeq::OpFollower` (copies a record, keeps it only if the consumer had not released it) and
  reads each published draw's prepared window slot with `DrawPrep::Engine::ReadAhead`
  (`Window::BeginRead`/`EnterCommit`, a Dekker handshake with the commit of the head). Per draw it
  journals the coherence and structure log generations, the plan's pipeline generation, and for
  every planned V# range its own `FindBufferShared` (under the buffer cache's reader epochs) and
  `CleanSignature`. It stops a unit at an unpublished draw, a failed preparation or missing plan,
  an image binding without a memo tag, a range without a buffer, an indirect draw, a dispatch or a
  `DMA_DATA`.
- **Committer.** Before each draw of a speculable unit it validates the runner's journal: no
  structure-log or coherence-log entry over the journaled ranges since the runner read them, other
  than the unit's own (`Coherence::AppendSink` records what the committer appends while it executes
  the unit's adopted prefix; the overlay of section 4 would hold them); unchanged signatures and
  pipeline generation. Then it watches the serial resolution (`CommandScheduler::WatchScope` from
  the draw root, `DrawPrep::Engine::Commit`; `ResolverProbe` keeps the hits) and fails the draw if
  it called `CommandScheduler::Current` or
  `CommitterTarget` (the S paths), registered or unregistered a buffer or image, had texture-lookup
  side effects, a stale texture memo entry or a preparation fallback. The first failure ends the
  unit's adoptable prefix; later draws are still validated on their own (the `per draw` counts),
  with the failed draws' appends counted as foreign.
- **Verify mismatch.** A draw whose journal held but whose serial buffer lookup differs from the
  runner's is a mismatch (a missed structure entry).
- **Conforms.** `ResolverProbe` keeps, per image, the op that last wrote its state; an image whose
  state the committer wrote after the runner began the unit (`Sequencer::Executed` at the runner's
  unit start) counts one conform at its first touch in the unit. Units after a wait that start with
  a rendering instance open count as open recordings (section 7.4, stage 5's stitching).
- **Lines.** `ParallelResolver 10s:` every 10 s at a unit boundary, `ParallelResolver total:` at
  the CP replay's end and when the verifier ends, with the top committer-path call sites.
  h is adopted (prefix) draws over all draws; h' (stage 2) is draws in units without a failure.

What it is not, against section 8: the runner records nothing. It has no private `CommandBuffer`,
fragment, overlay or write log, so the encoded-stream, effects and end-state comparisons do not
exist; a mismatch compares only buffer identity. Its ns per draw is the journal's cost, not a
resolution's, so it does not give o. Its lead over the committer is bounded by the draw-prep window
(`KYTY_DRAW_PREP_WINDOW`), so h is measured at the lag the lines report, shorter than stage 2's
one unit. Image lookups count as speculable when the serial lookup had no side effects (the
condition `TryRepeatLookup`'s verify mode checks), not when a repeat record proved them. Per-page
buffer structure versions (5.2) are not needed for it: the runner's lookups are checked by range
against `g_structure_log`, as draw resolution's are.

Results, aerial-4 CP replay (2026-12-09, PC, `KYTY_IDLE_FLUSH_DRAWS=0`, release preset). Op digest
`3f6b09863474f605` and resolution digest `4486fe6a394e5209` with the mode on and off; 0
mismatches.

| | window 128 (default) | window 1024 |
|---|---|---|
| runner lag, ops | 32 | 737 |
| h (adopted prefix draws) | 0.055 (8278 of 149599) | 0.051 |
| h' (whole units) | 0.003 (240 of 1830 units) | 0.003 |
| draws that hold on their own | 0.42 | 0.17 |
| units failing at their first draw | 1559 of 1830 | 1550 |
| conforms per boundary | 0.18 (667 of 3718) | 0.21 |
| open recordings at a unit start | 1025 | 1033 |
| runner journal, ns per draw | 592 | 855 |
| validation, ns per draw (log entries) | 229 (1.9) | 297 (18.9) |

First failure per unit (window 128): unjournaled 931 (the runner had not reached the unit's
first op when the committer finished it), prep 154, image-miss 145, signature 125, image-memo
100, buffer-miss 38, indirect 30, late 27, committer-path 22 (over all draws: BDA sync 22, DCC clear 5),
image-lookup 12, structure 5, own-structure 1. Per draw, past the first failure: unjournaled
52256, late 17525, buffer-miss 6373, image-miss 4201, structure 2640, signature 1534,
image-lookup 1057, coherence 679 (cpu writes 625). With the longer lead the per-draw failures
move to state the committer changed meanwhile: structure 20642, coherence 9804, signature 12436,
buffer-miss 17969. `KYTY_CP_WAIT_JOURNAL=1` changes nothing here (one self-label wait passed).

CP bench (`KYTY_CP_RECORDER_BENCH_SHAPE=game`, release preset, mode off), CP instructions per
draw, lowest per run, five interleaved runs against 5383b4f9: 14012-14034 against 13973-13991,
about 40 (0.3 %) more and outside spread. With `KYTY_DRAW_PREP=inline`, where the CP thread does
all the preparation and never waits for a worker, 33841-33864 against 33824-33850, within
spread: the resolver's own work is unchanged, and the difference is in the parallel path, where
the CP's instructions include its waits for prepared slots. Not attributed further.

Verdict: h is about 0.05 and h' 0.003, far under the 0.3 checkpoint (issue 0005), so the work
stops at stage 1. Most units fail at their first draw; at a lead that stage 2 needs, fewer than
one draw in five holds on its own.

### Stage 2: adopt whole units, one runner

- Adopt units whose journal holds entirely. Fall back to serial for the whole unit otherwise.
  Committer and one runner alternate in effect: the committer resolves units the runner did not
  take or that failed, and adopts the rest.
- Expected CP critical path, two-way: the committer resolves about half the units and adopts the
  other half. T ≈ D/2·c + D/2·(h'·a + (1-h')·c) + U·f, where h' is the whole-unit adoption rate
  and f the fixed per-unit cost. Examples:
  - h' = 0.7, a = 1 us, f = 25 us: 14.5 + 6.1 + 1.3 ≈ 22 ms.
  - h' = 0.3: ≈ 26 ms.
  - The runner's own path is D/2·c·(1+o) ≈ 17-20 ms, below either.
- Gain on the PC: the CP path falls under the GPU frame (21.6 ms) only for h' ≳ 0.7, so fps goes
  to the GPU ceiling of about 46 fps only then; at h' = 0.3 the CP path stays near 26 ms (about
  38 fps).
- Measure: fps on the PC (`tools/measure.py --on pc`, base against `KYTY_PARALLEL_RESOLVER=1`, two
  runs each); CP thread busy share; GPU busy %; the gap between command buffers (issue 0005: 0.7
  to 8.5 ms at 2/3 scale) should shrink.
- Risks:
  - whole-unit fallback wastes the runner's work on units that fail late;
  - unit-size imbalance: one G-buffer unit of 500 draws stalls the alternation;
  - the larger DrawPrep window and snapshot ring cost memory (guess: tens of MB);
  - a verify-clean bug that only shows with real adoption. Keep `verify` running in CI
    variants; run the game once with `exit` before measuring.

### Stage 3: N runners, prefix adoption, conform barriers

- N = 2-3 runners. Checkpoints every K draws (guess K = 8). Adoption up to the first failure,
  then a serial continuation in the unit's own `CommandBuffer` (section 6, step 6). Conform and
  patched barriers (section 7).
- Expected: T ≈ D·(h·a + (1-h)·c) + U·f; the runners' combined path is D·c·(1+o)/N.
  - h = 0.8, a = 0.8 us, N = 3: CP ≈ 3.2 + 5.8 + 1.3 ≈ 10 ms; runners ≈ 12-14 ms.
  - The recorder (~13 ms) then binds about as tightly as the runners.
- Gain on the PC at today's GPU load: none beyond stage 2 (GPU bound). Below a ~15 ms GPU frame
  (heavy mods, a faster GPU) the frame would run at ~70 fps instead of ~40.
- Measure as stage 2, plus the recorder's `Ring::WaitPublished` share. When it nears 0, the
  recorder is the bound (CP-PARALLEL-COMMIT.md, "Checking it").
- Risks: checkpoint cost on runners; correctness of truncation (overlay, logs, arenas);
  contention on `m_lock` grows with N.

### Stage 4: widen what runners may do

Each item is separately shippable, picked by stage 1's failure breakdown:
- several recorders, one tick each, submitted in tick order (exact per CP-PARALLEL-COMMIT.md), once
  the recorder binds;
- per-runner occlusion slot ranges;
- per-page tracker signatures, if region-granular false conflicts dominate;
- speculative structural lookups: the runner predicts the image or buffer a miss would create,
  and the committer creates it at adoption and checks the prediction (same address, format,
  extent; no intervening registration on those pages). This is the largest item; do it only if
  misses dominate after warm-up.

### Stage 5: units after lockstep ops

- Only if stage 0 shows that many draws sit after a mid-submission wait. Two parts:
  - **Speculative parse past the wait**, P3c-style (`KYTY_CP_SEQ_PREFETCH`, `cpOps.h`
    `PrefetchMode`: the sequencer parses ahead on a copy of its front; the real parse adopts the
    slots whose snapshot and arguments are byte-identical). Runners speculate those slots as a
    unit. Adoption requires the real parse to have adopted every slot of it.
  - **Units that continue an open recording**: stitching then also covers the per-recording
    shadows. Simplest exact rule: the committer flushes before adopting such a unit, at the cost
    of one more submit per wait. CHANGE-CATALOG's `KYTY_EOP_FLUSH_BATCH` entry (387 of ~531 host command
    buffers per frame were interrupt flushes in older captures) shows that extra submits are not
    free; measure.
- Gain: unknown until stage 0's counts exist.

## 10. Composition with work in progress

- **RebindBuffers stage memo** (`opt/rebind-memo`): the memo must live in the recording context
  (4), not in `RenderExecutor` or `BufferCache` members, and must key on the context's epoch and
  ticks, not on `SyncEpoch::Current()` / `CurrentTick()` directly. Then a runner gets a cold
  private copy, which is exact by its own keys, and the committer gets the live one. A memo whose
  hit skips a synchronization must journal the skipped predicate, so the committer can re-check it
  (5.3, 5.4).
- **Pure per-draw work on DrawPrep workers** (`opt/resolver-offload`): runners consume the same
  `PreparedDraw` slots. Anything the workers certify gains a journal entry, "slot certified at
  generation g", re-checked at adoption with `CertificateHolds` over `(g, now]`. Work moved off the
  resolver lowers c for both the committer and the runners, and so lowers every stage's path.
  Window consumption by position (3.2) must reach the workers' slot ownership: the window gives up
  strict head-only commit.
- **Per-draw cuts in the resolver** (pass 3) lower c, and compose linearly with every stage.

## 11. Hardest problems

1. **Read safety of live structures.** `BufferCache` has no lock and its maps are mutated per draw
   by the committer. Runners need stable storage, per-page versions and seqlocks (5.2). A missed
   one is a data race that verify may not catch. Every runner read must go through a small, named
   set of hint readers. That set is reviewed as a list, and nothing else in a runner may touch
   shared cache members (a `cpp_policy`-style check on the runner's call graph is worth having).
2. **The write log has to be complete.** Every shared mutation on a runner's path must be logged
   or must stop speculation. The stage-0 refactor makes the mutation points explicit, and stage 1's
   end-state digest catches omissions. Expect several rounds of mismatches before stage 2.
3. **Lockstep density.** If most graphics submissions wait on a label before their draws,
   speculable units are small, and stage 5 (speculating past waits) becomes the core of the
   design rather than an extension. This is unknown until stage 0.
4. **Structural misses after warm-up.** Image GC, buffer retirement at submission ends
   (`RunGarbageCollector` in `ProcessSequenced`) and streaming move page versions every frame. The
   share of units that hit a moved page decides h, and only stage 1 can measure it.
5. **Payoff against the GPU ceiling.** On the PC today the whole design buys at most +8-15 %,
   and stage 2 already reaches that. Stages 3-5 only pay after the GPU frame shrinks.

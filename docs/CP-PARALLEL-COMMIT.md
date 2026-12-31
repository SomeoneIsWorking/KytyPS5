# Parallel commit and recording: what crosses guest command buffers

Scope: the graphics queue with the release preset (`tools/u59-preset.json`: `KYTY_CP_SEQ=1`,
`KYTY_CP_RECORDER=1`, DrawPrep parallel with `KYTY_DRAW_PREP_BINDINGS=1`).

## The pipeline today

| Thread | Owner | Work |
|---|---|---|
| `CpSequencer` | `CpSeq::Sequencer` (cpSequencer.h) | parses PM4 in admission order, snapshots registers, publishes draws to the DrawPrep window, emits ops |
| `DrawPrep#k` | `DrawPrep::Engine::Workers` (drawPrep.h) | `Prepare`: programs, SRT materialization, binding plan; never touches caches, scheduler or Vulkan |
| GPU thread (resolver) | `CommandProcessor::ResolveSubmission`, `DrawPrep::Engine::Commit`, `RenderExecutor` | executes ops in order: every cache decision, then encodes native commands |
| `CpRecorder` | `CommandRecorder` (commandRecorder.h) | replays the encoded stream into the guest scheduler's `VkCommandBuffer`, ends and submits it |

Vulkan recording is already off the command processor. What stays serial on the resolver is the
commit's decisions, not the recording.

Aerial Garden intro flight, this PC under other agents' load (load average 16-25), `ctl profile` 10 s,
samples per thread (499 Hz):

| Thread | samples | busy | waiting |
|---|---|---|---|
| resolver | 2,574 | Commit + CommitHead 74.5 % (ExecutePreparedDraw 46 %, PrepareGraphicsBindings 17 %), dispatches 5 % | `ReadyHead` 6.2 %, starved loop 4.7 %, `sched_yield` 4.7 % |
| sequencer | 1,973 | parse ~20 % | `WaitForWindowSpace` 77 % (the window is full: it waits for the resolver) |
| recorder | 1,626 | replay and RADV ~60 % | `Ring::WaitPublished` 38 % |
| DrawPrep (2 hot) | 1,350 each | Prepare ~60 % | spin ~15 % |

The recorder replays in about 45 % of the resolver's busy time and idles waiting for packets.
Recording more command buffers in parallel (secondary buffers, per-thread pools, several
recorders) cannot raise the frame rate until the resolver's per-draw cost falls below the
recorder's; it is not the lever now.

## State that crosses guest command-buffer boundaries

Every item below is mutated by commits and read by later commits of other guest command buffers.
All of it is single-threaded by design (the GPU thread, or the recorder behind it).

1. Registers. Solved: each draw commits from the sequencer's snapshot (`CommandScheduler::BindRegisters`).
2. Programs and pipelines (`PipelineCache`). Lookups are already concurrent-safe for DrawPrep
   workers; replacement is ordered by `PipelineGeneration`.
3. `BufferCache`: buffers keyed by guest range; `ObtainBuffer` creates, joins and retires buffers
   (`UnregisterEpoch`, `KYTY_REBIND_AFTER_JOIN`), uploads CPU-dirty pages, records GPU-written
   ranges, BDA tables (`PrepareBda`, `SynchronizeBdaDirtied`), read-binding memos keyed by epochs.
   A compute write in one command buffer decides whether a later one uploads from guest memory or
   reads the GPU copy, and which barrier precedes the read.
4. `TextureCache`: images by address and format, render-target identity, layouts and the
   transitions recorded from them (`Image::RecordedTransitions`), CPU-dirty and GPU-dirty state,
   DCC and HTile metadata (`MaterializeDccClear`), aliases between images and buffers,
   `TextureBindingMemo`.
5. Guest-memory coherence: page protection and write-tracking faults (`PageManager`,
   `MemoryTracker`), the coherence log DrawPrep certificates check, readbacks at waits.
6. The scheduler: one timeline (`MasterSemaphore` ticks). Every resource lifetime, ring allocation
   (`StreamBuffer`, upload DMA, descriptor pools, shader-data dedup keyed by `CurrentTick`) and
   deferred operation is keyed by the tick of the one current recording.
7. Per-recording shadows: rendering instance (`BeginRendering`/`EndRendering` continuity,
   `ActiveRenderingSerial`), `DynamicState`, push-descriptor shadow, DrawRun records. These would
   reset per Vulkan command buffer and are the only items that split cleanly.
8. Guest-visible ordering: end-of-pipe labels, `WRITE_DATA`, occlusion and timestamp queries,
   flips. They must reach the queue in guest order.

What must stay ordered: every cache decision in guest order (items 3-6), and submission in tick
order (item 8). What can run out of order: preparation (done), Vulkan replay of distinct ticks
(each tick is its own `VkCommandBuffer`), nothing else.

## Designs and why each is or is not exact

- Whole guest command buffers committed on several threads. Blocked: items 3-6 are mutated by
  nearly every draw and read across command buffers (a G-buffer pass reads what an earlier compute
  or shadow pass wrote). Exact would need each cache split into a thread-local journal of
  decisions taken against a predicted state plus an in-order resolve step that replays or rejects
  them (the D3D12 command-list model: record with assumed resource states, fix up transitions at
  submit), and a scheduler with one tick per stream. That is a rewrite of the caches, not a step.
- Several recorder threads, one tick each, submitted in tick order: exact (the stream between
  `Begin` and `Submit` is self-contained; pools would be per thread), but the recorder is not the
  bound (above).
- Splitting commit into a decision stage and an emission stage on two threads: the emission part
  (`CommitBindings`, descriptor writes, `CommandSink` encoding) is about 6-8 % of the resolver; a
  per-draw handoff costs a share of that back. Under 6 % at best, and it overlaps the per-draw
  binding work in progress on `opt/cp-bindings`.
- Speculative decisions on the DrawPrep workers, certified at commit (as programs and binding
  plans are now): the one form of parallel commit that is exact without a cache rewrite. It is the
  lane of `opt/cp-prepare` and `opt/cp-plan`.

## Two threads split by pass (study of 2026-12-31, nothing built)

Commit time by pass in the aerial-4 replay, 26.3 ms and 4,993 draws a frame, in recording order: depth prepass 1.8 ms, G-buffer 13.4,
sun shadows 3.3, the rest (lighting, forward, post) 7.8. The game sends prepass and G-buffer in two submissions, shadows in a third,
the rest in a fourth.

| split | longer side, both sides independent | with what the first thread still does for the other |
|---|---|---|
| prepass and shadows, the rest | 21.2 ms, 81 % | more |
| prepass and G-buffer, the rest | 15.2 ms, 58 % | 16.3 to 17.8 ms, 62 to 68 % |
| the same, 60 % of the second side's draws hold | | about 20 to 22 ms, 77 to 85 % |

The second column adds 0.5 to 1.2 us for each of the other side's 2,166 draws (check and apply; a guess of `PARALLEL-RESOLVER.md`). The
last row resolves the draws that do not hold again on the first thread. 60 % is what stage 1 measured in the game for draws a runner reached with a
long lead, over all passes; the replay had 17 %. Whether shadow draws hold better was not measured. Splitting by pass only
chooses other units: the shared state is the list above, and the caches still have one writer.

## Checking it

`ctl profile <label> --seconds 10 --threads 5` in a session; the resolver is the thread under
`GuestGpu::ProcessSequenced`, the recorder under `CommandRecorder::Run`. The recorder's share of
`Ring::WaitPublished` is its headroom; parallel recording only pays once it nears zero.
`KYTY_CP_GAP_STATS=1` splits the resolver's wall time by cause (cpGaps.h).

`KYTY_CP_PASS_STATS=1` with it adds a `CpLead:` line for each depth-only pass and the G-buffer (`c5`, five targets; `drawPrep/passLead.h`, `drawLead.h`): what a
second thread could commit of it. Reads only; the time it takes on the resolver is `own_ms`, outside the commits.

- `eligible_pct`: draws whose buffers are all clean in a buffer or CPU-dirty and at most 16 KB, by the plan of the preparing thread;
  `eligible_plain_pct` leaves out those with a texture. `back:` counts the others by the first reason met.
- `lead_prepared_ms`, `lead_parsed_ms`, `lead_admitted_ms`: from the preparation, the parsing and the game's submission of a frame's
  first draw to its commit, with the least of the interval. `last_prepared_after_ms`: how long after that commit the pass's last preparation ended.
- `changed_draws`, `changed_ranges`: totals of the interval, draws whose shader buffers up to 16 KB hold other bytes at the commit than
  at the end of their preparation. `checked_age_ms` is the mean time between the two; a change outside it is not seen.
- `saved_ms`: the pass's commits moved to a thread that starts each draw once it is prepared, less the wait for the last of them at the
  pass's first draw. `saved_plain_ms` moves only draws without a texture.
- A capture's replay shows the cost and the eligible draws only. Its feed hands a submission over late and writes the guest's memory with it, so
  the times, the changes and `saved_ms` need the live game.

The same switches print a `CpBlock:` line for each depth-only pass and the G-buffer (five targets): would the pass's draws, built into one
block by other threads, be ready in time.

- `span_ms`: the resolver's time from the pass's first commit to its last. `prepare_ms`: the preparing threads' time for all its draws.
  `need_ms`: that over all preparing threads (`threads`), or 5 us a draw for the one thread that builds them in order (an estimate), whichever is longer.
  `waits`: how often the parser waited for the resolver again after the pass's first draw, as median and worst tenth; each makes the leads look better than they are.
- Three starting points, each with the lead to the pass's first commit, the spare time (lead less need) and `ready_pct`, as median and worst tenth:
  `submitted` by the game; `open`, once the parser's last wait for the resolver is over as well (a label, a pending write, the frame fence); `parsed`,
  as today, behind the window.
- `ready_pct` is the largest part of the pass whose block is ready when the resolver has committed the rest, which the same threads
  prepare first: 0 where the preparing outlasts the pass. `ready` means spare time in nine of ten
  frames, `mostly` in half of them, `late` in fewer.

`KYTY_CP_REPLAY_LEAVE_OUT=<colours>@<width>x<height>,...` makes a replay drop the indexed draws of whole passes at the parser
(`capture/drawLeaveOut.h`): the most those passes can cost the resolver. A pass is named by its written colour targets and its depth size.

The game's `DrawPrep 10s` console line ends with the heads the CP prepared itself, the heads it
waited for (all, and deep: more than two slots in the window) with its spin on them, and the cold
wakes (`DrawPrep::Totals`). With `KYTY_CPU_RESERVE=cp` every thread the CP thread creates
must leave its reserved core: on Linux a thread starts with its creator's mask and the placement
monitor re-pins only every 2 s (the CP bench has none). DrawPrep workers and the sequencer call
`PlaceCurrentThread(ThreadRole::Host)`, cold and guest threads `PlaceCurrentThreadCold`/`Guest`. On
that shared core the CP bench measured 5.1-5.6 us per draw with ~10 % of it spent waiting for heads;
off it, 1.9-2.6 us and no waits (this PC, 2026-12-05).

# 60 FPS Stability and GPU Headroom

This file is intentionally untracked. Check off work only after the stated validation passes.
Authorized local BYOD paths are stored in ignored `work\local-byod.ps1`; dot-source it before gameplay campaigns.

## Phase 1: Guest deadline pacing

- [x] Review the existing pacing evidence and separate scheduler cadence from renderer stalls.
- [x] Record exact requested deadlines, actual wake times, overshoot, and wake cause in `KZ_TIMELINE`.
- [x] Add an opt-in Windows high-resolution, interruptible scheduler wait with a safe condition-variable fallback.
- [x] Use the precise wait in both due-deadline pacing and idle/timer waits.
- [x] Preserve event, newly scheduled deadline, and stop wakeups without lost-wakeup races.
- [x] Add hermetic tests for timeout, event-before-wait, event-during-wait, stop, rearm, and fallback behavior.
- [x] Run focused PS2Recomp scheduler tests and the product self-test.
- [x] Add readback-free guest-time anchors and machine-readable scheduler metrics for matched runs.
- [x] Run matched 60 Hz diagnostics and compare exact wake overshoot and guest-vblank cadence.

## Phase 2: GPU headroom policy

- [x] Add a balanced automatic render-scale policy: 720p=2x, 1080p=2x, 1440p=3x, 2160p=4x.
- [x] Add a launcher preset that pairs balanced scale with Vulkan FSR 1, one sharpening pass, 1x view distance, and clean effects.
- [x] Preserve the current automatic scale as the quality policy and migrate existing configurations without behavior changes.
- [x] Add configuration, launcher, resolution-contract, and metadata tests.
- [x] Compare D3D12 sharp scaling against Vulkan FSR 1 in matched 1920x1080 swapchain runs.
  - Both paths retained more than 10.5 ms of GPU p95 margin; D3D12 had lower medians but no repeatable p95 advantage.
  - Metadata-only runs did not compare visible image quality, compositor behavior, power, or latency.

## Phase 3: GPU and renderer diagnostics

- [x] Add asynchronous whole-frame GPU timestamp measurements without a readback or current-frame wait.
- [x] Add non-blocking Vulkan GPU timestamps for upload/draw, merge, presentation upscaling, sharpening, and final presentation.
- [x] Design D3D12 stage timing that does not force extra render-pass endings.
  - [x] Verify stage timing can be disabled independently without stale D3D12 stage samples.
- [x] Add CPU stage markers around the same work.
- [ ] Reproduce and isolate the long GS-vsync/ring stall after shader-cache warmup.
  - The authorized chapter-1 guest-seconds 40-110 campaigns did not reproduce it; blocked pending a specific
    post-warmup reproducer.
- [x] Decide whether shader prewarming or another targeted fix is justified by the stage timings.

## Phase 4: Upstream integration

- [x] Inventory current PS2Recomp, PCSX2, active forks, and related game projects.
- [x] Integrate the three upstream PCSX2 VU correctness fixes that touch the KzVU source slice.
- [x] Backport canonical PS2Recomp SIF syscall `0x79`/`0x7A` dispatch.
- [x] Reconcile canonical GIF IMAGE2 handling with the local fragmented VIF/PATH continuation work.
- [x] Backport PCSX2's DX12/Vulkan merge feedback-copy extent fix.
- [x] Backport PCSX2's bounded odd-width PSMT4 transfer handling.
- [x] Add the PCSX2 D3D12 Tier-0 render-pass fallback while D3D12 remains a supported reference backend.
- [x] Regenerate the reconstructible PS2Recomp topic/canonical patches and dependency lock.
- [x] Run the standalone PS2Recomp suite, KzGS/KzVU tests, full product build, product self-test, and strict dependency verification.
- [x] Publish the exact locked PS2Recomp and PCSX2 companion revisions before a clean-clone release.
  - Published PS2Recomp `bf7d2d5` and PCSX2 `accbf0cd9` on their recorded topic branches.
- [ ] Rebase the PCSX2 GS companion onto a current upstream baseline on an isolated branch.
  - Deferred while PCSX2/pcsx2#15043 remains an open draft backend refactor.
- [x] Evaluate Hardnyx's sampled EE guest-call profiler as a non-unwinding replacement for `KZ_PROFILE`.
- [x] Run a matched instrumented gameplay A/B and qualify the sampled profiler as the opt-in `KZ_PROFILE`
  replacement.
  - Batching each report into one stderr write restored 59.885/59.914 FPS, reduced p99 to 18.051/17.993 ms, and
    reduced bunched intervals from 36/36 to 2/0; three normal controls ran at 59.855-59.927 FPS.
  - Each arm retained 63 report batches with no dropped keys, but `nested_calls=0`; current gameplay coverage is
    limited to outer scheduler dispatches.
- [ ] Prototype a test-only fixed gameplay step only if a Killzone delta-time boundary can be isolated and validated.
  - The boundary is the region-specific frame limiter (`KzAddrs::frameLimiter`), which publishes elapsed ticks at
    timer `+0x64`. A prototype remains blocked until a failing local script/message-delivery scenario demonstrates
    that dropping catch-up ticks is valid; replacing the split guest function without that evidence is not safe.
- [x] Adapt SDL3 rumble through `kz_input` with focus-loss, disconnect, and stale-command shutoff.

### Upstream integration acceptance gates

- [x] The focused upstream commits retain their original authorship and source commit references.
- [x] PS2Recomp's complete standalone suite passes after the SIF and IMAGE2 changes.
- [x] D3D11, D3D12, Vulkan, and software KzGS golden/self-tests pass after the renderer backports.
- [x] KzVU still passes all JIT/interpreter/reference comparisons.
- [x] The Windows product builds and its ISO-free self-test reports zero failures.
- [x] Strict dependency reconstruction reports zero failures and only the expected unpublished-revision warnings.

## Phase 5: Checkpoint-reload gameplay freeze

- [x] Capture a full dump and live thread snapshots from a natural frozen-picture/continuing-audio reproduction.
- [x] Rule out the event pump, GS command ring, audio worker, and EE scheduler as the stalled subsystem.
- [x] Isolate the hot VIF1/VU1 worker and identify entry `0x2a98` reaching an invalid copy-loop state at
  `0x2ef8` (also loaded at `0x2438`) while exhausting repeated 16,777,216-cycle host slices.
- [x] Reject treating one 65,536-cycle slice as a completed synchronous VU program.
  - The first gameplay validation found legitimate program `0x2a98` exceeding one slice during level startup;
    releasing its incomplete state caused immediate geometry corruption and an access violation.
- [x] Run each synchronous VU program in interruptible 65,536-cycle chunks up to PCSX2's established
  3,000,000-cycle watchdog.
  - Complete programs retain all output and ordering. A real watchdog hit requests an explicit runtime stop instead
    of falsely completing VIF1 and releasing incomplete VU output to the renderer.
- [x] Propagate watchdog and stop-on-unknown failures through VIF1 parsing and DMA completion.
  - Failed synchronous and worker jobs leave VIF1 CHCR/QWC outstanding and do not raise D_STAT.
  - Worker finished signalling still wakes barriers, and fatal runtime stops make the product exit nonzero.
  - Focused tests cover direct, fragmented, synchronous-DMA, and worker failure paths.
- [x] Add opt-in pre-watchdog VU1 state and UNPACK provenance capture.
  - `KZ_VU1_WATCHDOG_DUMP=<dir>` preserves pre/post VU1 data, micro memory, VIF1 state, `(TOP+473).z`, its last
    UNPACK writer, and up to 256 recent UNPACK records.
  - UNPACK tracing automatically registers metadata-only DMA provenance, including the exact payload address and
    DMAtag, without post-job source-memory comparisons.
  - Per-destination VU1 value reads were removed after they were isolated as a graphics-corruption trigger; the
    pre-MSCAL snapshot remains the authoritative value capture.
  - A forced one-cycle diagnostic run validated fatal exit status 1, artifact format 2, and exact mapped source
    metadata; normal runs retain the 3,000,000-cycle budget.
- [x] Restore playable watchdog instrumentation and validate the chapter 8 visual gate.
  - Ordered/cached source lookup removed the approximately 3 FPS linear-scan regression.
  - Metadata-only UNPACK tracing remained clean through a 50-second `8.Hills` gate.
  - Full `PS2X_CHAIN_VERIFY=1` comparisons independently caused stalls/corruption and are excluded from playable
    reproduction runs.
  - The mission's stable red/orange target-designator HUD is expected; weapon swap clears that special view.
- [x] Build the provenance-only split and run the complete PS2Recomp suite.
  - Product build passed; standalone PS2Recomp tests passed 462/462.
- [x] Build the corrected KzVU and product targets, run all 1,776 KzVU checks, and run the product self-test.
- [x] Validate ordinary level startup has no VU watchdog hit, geometry corruption, or crash.
  - An isolated-card chapter 1 run with the normal 3,000,000-cycle budget reached `1.Trenches`, rendered through
    116 seconds with normal gameplay geometry, exited 0, and left the watchdog dump directory empty.
- [x] Reproduce the original death/checkpoint-reload scenario on the corrected watchdog build without `--sample`.
  - Enable `KZ_VU1_WATCHDOG_DUMP=<fresh-dir>` and `PS2X_VIF1_STOP_ON_UNKNOWN=1`.
  - Do not enable `PS2X_CHAIN_VERIFY`, `KZ_VU1_WATCHDOG_CYCLES`, `KZ_VU_STATS`, or `--sample`.
  - In `8.Hills`, swap away from the starting target designator before evaluating graphics.
  - Death followed by checkpoint reload reproduced a separate null virtual call at `0x364df0`, not a watchdog hit.
  - Parent `0x00f151d0` retained freed/reused child `0x008bece0` in entry 0 of its three-element vector.
  - A full host dump and 32 MB EE RAM image preserve the failure; VIF1 and GS were idle while VSync/audio continued.
- [x] Add and validate a targeted free-while-referenced diagnostic.
  - `KZ_WIN06_REF_WATCH=535af0,8,10,533b78` checks frees of the expected entry-0 child type against matching
    parent vectors and reports the parent/index, free return address, guest context, guest return words, and host stack.
  - `KZ_WIN06_REF_STOP=1` requests a fatal stop on the first retained reference.
  - The product builds and `kz_product_selftest` passes.
- [x] Identify the writer that corrupted the chapter 8 child (CRASHINVEST Finding 8).
  - The child was never freed. PS2Recomp's HLE RPC pools (`0x01F00000-0x01F31000`) sit inside Killzone's heap.
    Each `sceSifCallRpc` wrote server-descriptor fields into a live AI object, then copied the 3,088-byte PSOUND
    command batch to that object's `+8` pointer.
  - The same mechanism accounts for the WIN-06 allocator corruption addresses.
- [x] Relocate the HLE pools out of the game heap.
  - Added `ps2SetRuntimeHlePools()` (default unchanged); Killzone uses `0x00020000`, unused kernel area.
  - A new PS2Recomp test passes, and so does the full suite (463/463 from `ext/PS2Recomp`). Product self-test: 0
    failures.
  - 110-second `8.Hills` headless run: exit 0, PSOUND bound to server `0x00030000`, and the old pool slot holds
    untouched heap data.
- [x] Repeat the chapter 8 death/reload trigger on the relocated-pool build (several reloads, `KZ_DUMP_RAM`).
  - Two manual `win-msvc-rel` sessions with deaths and checkpoint reloads (`work/hlepool_ch8_manual_20261114_122334`,
    `work/spu_leak_ch8_manual_20261114_124527`): exit 0, no freeze, empty VU1 watchdog dump.
  - `tools/scripts/check_hle_pools.py` passes on both RAM images: PSOUND client bound to server `0x00030000`, and the
    client address doesn't appear in the old pool range, even though the heap now covers it. The pre-fix `053500`
    image fails the same check.
- [x] Re-run the retired WIN-06 chapter 11 gate as independent confirmation (7-8/10 before the fix).
  - `win06_hlepool_01`-`10`: 10/10 pass. Used the profile card (the historical `win04` card is gone) and
    `win-msvc-rel`. There was no same-session unfixed control.
- [ ] Record the PS2Recomp change in the patch set and `docs/upstream.md`, then decide which hunt diagnostics stay.
- [ ] Run matched `KZ_VU_IBITHACK=0`, `KZ_VU=interp`, and `KZ_VU=builtin` comparisons as needed to separate
  stale JIT code from shared VIF/VU state.
- [ ] Identify why the captured guest microprogram failed to reach its E-bit.
- [ ] Redesign or disable the suspend-based `--sample` stack sampler before using it for gameplay diagnosis.
  - The current sampler can suspend a thread while it owns a heap or loader lock and then deadlock in DbgHelp
    symbolication.

## Phase 6: Sound effects drop out as SPU RAM fragments

In chapter 8 the player's own gun sound stops playing partway through a session; this has reproduced in every manual
session so far. stderr logs `gPS2LoadSampleFromEE: Error: Out of SPU memory!` (3, 18, 32, 95, and 69 times across
five manual runs; none in a 110-second headless fresh load).

- Reloads are not required. In `work/hitch_vucache256_ch8_manual_20261114_130759` the first failure came at 84 s and
  most came at 191-226 s, all before the session's only death/reload (about 230 s). Normal play swaps enough samples
  to fragment the pool; reloads add more swapping. End state: 1,906 KiB used in 193 samples, 122 KiB free in 38
  blocks, largest 29.1 KiB.
- The failed handles can't be recovered from a RAM image. PSOUND reports status 8 through a queue at module offset
  `0xBE40` (count at `0x9D46`), and that queue is drained to the EE every tick.

- [x] Dump PSOUND's SPU allocator state (`KZ_DUMP_RAM` now also writes `<file>.iop`, the 2 MB IOP RAM).
  - `tools/scripts/psound_spu_alloc.py` decodes the table: 1000 x `{addr, size, requested, in_use}` at module offset
    `0x11FB0` (best-fit alloc IRX `0x85B0`, free `0x8788`); module base `0x6B200`.
- [x] Rule out a leak. Every used block is owned by a live handle (handle table at module offset `0x1CE80`), and no
  handle points to a freed block.
- [x] Compare with a fresh level load. `work/spu_baseline_ch8_20261114` (headless `KZ_START_LEVEL=8`): 1,910 KiB used
  in 194 samples, 118 KiB free in one block, 0 errors. After reloads
  (`work/spu_leak_ch8_manual_20261114_124527`): 1,869 KiB used in 187 samples, 158 KiB free in 58 blocks (largest
  19.7 KiB). The level swaps about 300 KiB of samples during play, and the remaining free space fragments until larger
  samples (for example `0x4EC0`, `0x6EE0`) can't be placed.
  - Not caused by our patches: the fixed `0xC000` buffer (IRX `0x42CC`) is the game's FileStreamer, and the stereo
    movie-ring patch adds only 4 KiB while a movie plays.
- [ ] Reproduce the same death/reload sequence in PCSX2 and check for the same IOP printf. This decides whether the
  bug is in the original game or in the port.
- [ ] Depending on the result, either document it as original behaviour or design a mitigation. SPU2 RAM can't
  simply be enlarged because voice addresses are limited to 2 MB. Options include an allocator policy patch (for
  example placing large samples first or separating resident from swapped samples), or retrying failed loads after
  frees.
- [ ] Map the failed loads to sound names to confirm the weapon sample is among them. Hook the failure branch
  (IRX `0x165C`, request struct in `$s0`: handle at `+0`, size at `+8`) and log handle, size, and the largest free
  block. This is a diagnostic only.

## Phase 7: microVU1 program cache flushes during gameplay

With the default 64 MB microVU1 cache, chapter 8 flushed every 60-90 s of play (8 and 10 resets in two manual
sessions, about 7,000 programs each, `[kzvu] microVU1 program cache full`). Each flush discards all compiled VU1
programs and recompiles them on demand. Some 5-second VIF-rate dips (normally ~53/s, down to 36-39/s) coincide with
flushes.

- [x] Manual chapter 8 run with `KZ_VU_CACHE_MB=256` and `KZ_TIMING_LOG=1`
  (`work/hitch_vucache256_ch8_manual_20261114_130759`, about 6 minutes): 0 flushes. The user reported that the game
  felt better than in the 64 MB sessions.
  - Remaining hitches cluster early and in newly visited areas: seconds with 48-53 frames at 90-99, 111, 138-141,
    154, 161-164, and 225 s. From 253 s to 353 s, game speed held at 1.00 with no frame dips. This fits first-time
    compilation (VU programs or GPU pipelines). It is an inference, not proven.
- [ ] Matched control: same route with `KZ_TIMING_LOG=1` at the default 64 MB, to measure the difference rather than
  rely on feel.
- [x] Decide on the default cache size: 256 MB since 2026-12-23 (about 0.2 GB more committed memory in chapter 1; falls
  back to 64 MB if the allocation fails).
- [ ] Check whether other chapters fill 256 MB.
- [ ] Separate the remaining first-visit stalls by cause with per-frame timing (check what `KZ_GS_TRACE_FRAMES`
  records): VU recompiles vs GPU shader/pipeline compiles.

## Phase 8: Main menu image jitters vertically

Resolved 2026-11-14. This was separate from the older dual-display-circuit blended-frame defect: the entire D3D11
image intermittently moved by two native scanlines when a post-AA pass sampled the freshly merged render target.

- [x] Reproduce and characterise with exact swap-chain bursts. At 2560x1440, 29 of 96 D3D11/SMAA menu frames were
  displaced by 6 px; paired internal profiles measured 8 px at 4x internal resolution (two native scanlines).
  The displacement occurred in runs and had no period-2 or field-parity relationship.
- [x] Check renderers and scaling/presentation settings. D3D12 with the original FXAA was stable in 48 of 48 frames;
  Vulkan presented readback was stable in 96 of 96. D3D11 at 4x still shifted with crop, sharp scaling, and CAS all
  disabled. It was not observed in the smaller 1x control (24 of 24 stable).
- [x] Rule out interlace/field handling, DISPLAY/DISPFB geometry, framebuffer selection, crop/scaling rounding, CAS,
  sharp scaling, and the custom SMAA shader. Original PCSX2 FXAA reproduced the same displacement.
- [x] Capture the pre-AA merge source and post-AA target in the same frames. Both FXAA and SMAA had 48 of 48 stable
  sources but one destination translated by 8 internal rows; the bottom eight rows retained old target data.
- [x] Fix the D3D11 AA source transition. `kz_smaa11.cpp` now snapshots the merged target with `CopyRect` before
  either SMAA or FXAA samples it. Exact back-buffer validation: SMAA 72 of 72 stable and FXAA 72 of 72 stable
  (the SMAA prototype control was also 96 of 96).
- [ ] Compare against PCSX2 on the same menu to confirm the original image is stable.

## Phase 9: Target designator lower-right HUD text is cut off

The lower-right text in the target designator HUD is cut off when the normal gameplay UI is visible, but appears
correctly while the player is running. Mission 8 is the test case: the player starts with the designator, and its HUD
activates from the top of the screen as the mission begins. Wait about two seconds after activation for it to settle
before comparing frames.

- [x] Reproduce with exact presented-frame and GS-internal captures in Mission 8. Capture matched stationary and
  running frames after the designator has been steady for at least two seconds, keeping the camera and target as
  similar as possible.
  - Matched captures show complete `ANGLE` / `LOCK` / `POWER` text while running and only `GLE` / `CK` / `OWER`
    after the weapon settles.
- [x] Measure the intended lower-right text bounds and the clipping/overdraw boundary. Overlay the stationary and
  running captures to determine whether pixels are clipped, overwritten by another HUD draw, shifted outside a
  scissor rectangle, or only hidden by alpha blending.
  - The text quad is `x=369.5..424.1`, `y=335.3..371.3` in native GS coordinates. A settled weapon batch reaches
    `x=382.1`, overwriting about 12.6 pixels of the text's left edge.
- [x] Locate the first affected stage. Compare GS-internal and exact back-buffer output, D3D11/D3D12/Vulkan, 1x and
  auto scaling, crop on/off, and relevant aspect ratios. If the internal frame is already wrong, presentation crop
  and post-processing are ruled out.
  - The overlap is already present in GS-internal output and is identical on D3D11, D3D12, Vulkan, and software at
    1x/4x, with crop enabled/disabled and native 4:3/game 16:9.
- [x] Record a GS trace spanning designator activation, the settled stationary state, and running. Compare draw
  order and GS state for the designator and normal HUD: scissor, XYOFFSET, sprite bounds, alpha/test state,
  framebuffer target, and any normal-UI pass that changes or disappears while running.
  - The uploaded HUD atlas and full-frame-scissored text draw contain the complete strings. The blended text draw
    does not write depth; later first-person designator geometry writes color over its left side.
- [x] Identify the running-state difference. Determine which normal HUD element is suppressed or moved while
  running and whether that exposes already-rendered designator text or changes the designator's own geometry/state.
  - The text quad remains fixed. Running shifts a corresponding weapon batch left from `x=303.8..382.1` to
    `x=262.9..351.5`, exposing the already-rendered text.
- [x] Compare the same Mission 8 sequence against standalone PCSX2 or original hardware footage to distinguish a
  game-authored overlap from a port/renderer regression.
  - An uploader-described original-PS2 Mission 8 playthrough shows the same settled weapon over the text prefixes
    at 1:02-1:04: <https://www.youtube.com/watch?v=EGgNl75rzhI&t=62s>.
- [x] Resolve the owning draw/composition boundary without a port-specific workaround.
  - This is game-authored overlap, not a port regression. No code fix was applied because forcing the full text
    visible would intentionally diverge from the original composition.

## Acceptance gates

- [x] Scheduler wake overshoot p95 is below 1 ms and p99 is below 2 ms in matched 60 Hz runs.
- [x] Guest-vblank interval p95 is below 18 ms, with fewer than 0.1% above 25 ms after warmup.
- [x] GPU frame-time p95 is at or below 12 ms for the 60 FPS headroom preset.
- [x] Vulkan stage means plausibly cover whole-frame GPU time without a measurable same-build control regression.
- [x] Ordinary gameplay has no recurring GS command-ring waits.
- [ ] No default pacing behavior changes until matched windowed gameplay validates the opt-in path.
  - Headless gameplay paths are available; blocked on interactive/windowed matched runs.

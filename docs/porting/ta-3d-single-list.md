<!-- SPDX-License-Identifier: MIT -->
<!-- Copyright © 2026 Andrew Haines -->
# One page list for the TA and the 3D (SGX544): a design

**Built in parts:** the kernel's small form (§8) and the microkernel's late release (§9). The
kernel takes the small form by default when the microkernel image has the late release and the
host's events (feature bits 9 and 10; `sgx544_overlap=-1`, §10-12). Labels (CLEANROOM.md tags in brackets): **S**, the original driver does it
(`capture`, from a capture of the stock overlap; prose in
runs-2026-12-19/overlap-spec/FINDINGS.md); **O**, seen on our hardware (`hardware`); **U**,
unknown, with the test that would settle it.

## 1. The idea

The hardware's page manager (DPM) has one free list and one count of pages in use. The TA
takes pages from the list's head, and the 3D returns them at its tail.

- **Today** every scene's start rebuilds the list in memory, loads it and sets the count to
  0. That is right only if nothing is in flight. With overlap the 3D before it still
  returns pages into the list and count just reset.
- **The single list** loads the list once and then leaves it alone. Takes and returns
  balance by themselves, over any number of scenes, so there is nothing to reset and no
  moment at which a reset can go wrong. This is what the original driver does (S, §2.3).

## 2. What changes

| step | today | single list |
|---|---|---|
| PB | two halves, scenes alternate | one range, any scene takes any free page |
| list in memory | relinked by the CPU for each scene | written by the CPU at the load alone; then the DPM's |
| TA side load (0x0618, 0x061c, 0x0648, 0x0638, thresholds, 0x0684 = 1) | every scene | the first scene after the PB's creation, a microkernel start, or a power-up |
| 3D side load (0x0600, 0x0604, 0x064c, 0x0660, 0x0680 = 1) | every hand-over | the first hand-over after a TA side load |
| 0x063c = 3 (page release) | at the 3D's set-up | 0 at the set-up; 3 and the commit at the render's end (S, §1.5) |
| DPM slot (0x0630) | 8 for every scene: TA and 3D both on slot 0 | the TA on the slot the 3D isn't using, by read-modify-write (S, §2.1) |
| slot 1's state page (0x0674) | never written | the scene's state page, when it is on slot 1 |

A marker in the kernel (`pb->loaded_gen`, the microkernel generation the list was loaded
in) decides whether a scene loads. One marker is enough: the device has a single PB, shared
by every client (`pvrsgx_pb_get()`). The original needs three because each process has its own.

**The kernel must stop writing the list.** `pvrsgx_pb_freelist_reset_range()` in
`scene_begin()` goes: after the load the entries belong to the hardware, and a relink would
put pages that the 3D still reads back into the TA's hands.

### Order of work

Each step is a commit of its own, behind a switch, and is tested alone, serial first:

1. the release at the render's end, in serial mode with today's reload;
2. the opposite slots, in serial mode: scenes alternate 0 and 1;
3. the list loaded once, in serial mode;
4. the three together in mode 2, and `sgx544_pb_halves` no longer needed.

Step 3 can't come before step 1 in mode 2: with the release on from the start (0x063c = 3),
the 3D's returns and the TA's takes interleave freely. Whether the DPM allows that on one
list is U; the original never does it outside the release.

## 3. Memory

| | pages | size |
|---|---|---|
| one PB (the default, overlap off) | 0x1022 | 16 MiB |
| two halves (overlap today) | 0x2044 | 32 MiB |
| single list | 0x1022 | 16 MiB, or any size up to 0x8000 pages |

The single list saves 16 MiB and is also more flexible: one large scene may use all that
the small one beside it leaves, where a half is a hard limit for each.

**The size needed** is the two largest neighbouring scenes together. Scenes measured so
far are small: 0x37 pages for a test scene (O, dpmq), and 153 for a 2048x1200 scene on
another board (docs/STATE.md), against 4130. 16 MiB is enough for both until a heavy GL 2.1 client shows
otherwise; `pvrsgx_ta_hang_log()` gives the count when it does.

## 4. Running out of pages, and partial renders

The SGX544 path has no out-of-memory handling today, serial or not: the TA waits, the
finish wait times out, and the GPU is reset. The single list neither needs nor gives a fix,
but it changes what can happen:

- **A shortage can now come from the neighbour.** The TA may run dry only because the 3D
  beside it hasn't released its pages yet. That is not an error: the pages come back when
  the 3D ends.
- **So the first step of handling is to wait** (S, §3): pause the TA (0x0a74 b0), let the 3D
  end and release, reload the TA side from the live counters, resume (0x069c = 1). In our
  driver the TA stage polls for its finish, so it can see EVENT_STATUS b1 or b2 there.
- **If no 3D is running**, the scene alone is larger than the PB. The original then grows
  the thresholds once, and after that renders what it has (a partial render: 0x063c = 2, the
  TA's state moved to the other slot, colour and depth stored and loaded back).
- **Proposed first version:** the wait, then a clean failure with its own message. A partial
  render is a project of its own: it also needs the depth and stencil store and load
  mid-scene. Until then a scene over the limit fails as it does today, only with the cause
  named.
- **Reload from the live counters** (0x061c from 0x0700, 0x0648 from 0x0710, 0x0638 from the
  high halves of 0x0724 and 0x072c) is the one place where live values are right: the TA is
  paused and the 3D is idle, so nothing moves.

## 5. Recovery after a reset

A reset loses the hardware's list and count, and with them which pages were in use. Nothing
in flight survives a reset either, so every page is free again:

1. the microkernel restarts and `sdev->fw_gen` goes up (already so);
2. the next scene sees that `pb->loaded_gen` isn't `fw_gen`, relinks the whole list in memory
   and loads both sides, the count 0;
3. slots and their owners are cleared; slot 0 is taken first.

This is `pb_rearm()`'s rule for the render path, extended to the marker. Two more cases
need the same treatment:

- **Runtime power-off.** The DPM's registers are lost. The GPU is idle then, so a reload
  from scratch is safe and simpler than the original's save and restore (S, §2.3).
- **A TA stage that failed without a hang of the 3D beside it.** Today's path resets the
  whole GPU, so it is covered by the rule above.

**A leak is the new risk.** Today a lost page is back at the next scene's reload. With one
load for good it is gone until a reset. Serial runs already show pages that stay counted
after a render: 4 of 0x37 for the test scene (O). On another board the same sign, 82 of 153,
came from a terminate region smaller than the target, and was 0 once that was right
(docs/STATE.md). The reload hides them now. If they are really lost, 4130 pages last about 1000 small scenes, which is
under a minute. **This must be settled first** (U1 below).

A backstop either way: when the GPU is idle at a scene's start, a list whose count isn't
near 0 is simply reloaded. An idle moment comes often enough on a desktop, and the load
costs nothing there.

## 6. Unknowns, and the test for each

| | question | test |
|---|---|---|
| U1 | Are the 4 pages left after a render lost, or returned by the release at the end? | step 1 alone, serial, `sgx544_ta_dpm_log=3`: the count after each of 100 renders, and the terminate region against the target |
| U2 | Does the release at the end work with our microkernel? It already commits a non-zero 0x063c there, but waits for a pages-freed event first, which a 3D with 0x063c = 0 may never send (every render hung with `sgx544_ovl_dealloc=0`) | needs a microkernel change: after the render's end, write 3, commit, then wait for the event |
| U3 | Do opposite slots work, with slot 1's state page in 0x0674? | step 2, serial, scenes alternating; hashes against slot 0 |
| U4 | What do 0x0664's three bits need to be when only one side is loaded? | the original's rule (S, §2.3) first |

U2 means a new microkernel image, the only part of this that isn't kernel work alone.

## 7. Size and recommendation

About 200 lines in the kernel (the marker, the slots, the two moved writes), 20 to 30 in the
microkernel, and KUnit tests for the marker and the slot pick. The riskiest part is U2, since
each mistake there hangs every render.

A start count for each scene was tried first and isn't enough (ta-3d-overlap.md §12).

## 8. The small form: one list, loaded when idle

`sgx544_ovl_one_list=1` (for `sgx544_overlap=2`; the default, -1, takes it with an image that
has feature bits 9 and 10) is the part of this design that needs no microkernel change:

- A scene beside a running 3D writes nothing to the free list's registers or memory. It goes
  on at the live head, with the live count.
- A scene that finds the GPU idle loads the whole list as new, as serial mode always does.
- The 3D returns its pages as today, from its start (0x063c = 3), to the end of the same list.

**Pages of two scenes stay apart** because a page has one place: the TA takes at the head,
the 3D returns at the end, and the list is never relinked while either is in flight. So the
TA reaches a page of the 3D beside it only after that 3D has returned it.
`sgx544_ovl_list_check=1` tests this at every hand-over, when neither phase runs: from the head
to the end, no page twice, none outside the buffer, and as many missing as the count says.

**Limits**

| case | what happens |
|---|---|
| Near the buffer's end | Over half the pages in use at a hand-over: the next scene waits for an idle GPU and loads. The buffer has twice the size asked for (32 MiB by default, as with the halves), so a scene beside a 3D finds at least the size asked for, the same promise as serial mode |
| One scene larger than that | As in serial mode: no partial render, the finish wait times out |
| Two busy clients, never idle | After 256 scenes on one load the next scene waits for an idle GPU. This also brings back pages that were lost without the count showing it |
| Reset | The microkernel run is remembered with the load; after a new one the next scene loads |
| Runtime power-off | The GPU was idle, so the next scene loads |
| Not enough room for twice the size | Neither halves nor one list: no overlap |

The wait is for the last job sent, which is on the GPU and ends or is reset, so it can't
deadlock. Other scenes that come meanwhile wait for the same.

**Result:** the pages of two scenes do stay apart, but the DPM can't take from a list while the
3D returns pages to it (ta-3d-overlap.md §12). The small form needs the late release below.

## 9. The late release: the microkernel's part

`UK_XR_RELEASE_AT_END=1` builds an SGX544 image whose render form keeps the 3D's pages until
the render has ended (step 1 of §2, unknown U2):

- **Kick:** 0x063c = 0, so the 3D returns nothing, and only the end of render is waited for.
- **End:** both cores' ISP idle, then 0x063c = 3 and its commit (0x06a4 = 1), a wait for
  EVENT_STATUS b0, 0x063c = 0, then the job completes as before.

The kernel needs no change: it doesn't write 0x063c between the kick and the end. The image
declares build variant bit 17, which the driver ignores. `sgx544_fw_name` loads it under its
own name.

**The baseline.** The installed image (md5 90bcc527) was rebuilt byte for byte: today's source
with `UK_XFER_CONST_DROP=0x63c,0x480 UK_TA_FINISH_GUARD=1 UK_USSE2_GUESS=idf`, packed with
features 0x82 (the build's own 0xc2 also names the cache invalidate), and the sgx2-asm of
2026-12-11. The assemblers from 2026-12-14 to the fix of 2026-12-20 refuse the integer tests of odd registers that the
microkernel's source has (ukernel/README.md, "Which assembler").

**It isn't enough beside a TA.** Serial and unforced overlap are right, and so are forced waits
of 1, 2, 3, 4, 6, 7, 8, 10, 12 and 15 ms (one run each). With 5 ms the release lands in the
next scene's kicks, and every run broke the list (§10).

## 10. The release between the TA and the 3D, and the lost end

Two faults were left, both made by the 5 ms wait, and each has its own fix.

**The release lands in a TA.** The first bad list is that of the scene whose kicks the release
fell into. `UK_XR_RELEASE_BY_HOST=1` builds an image whose render form completes at the end of
render and never returns the pages; feature bit 9 tells the driver, and one without it refuses. `scene_release()` returns
them (0x063c = 3, 0x06a4 = 1, a wait for EVENT_STATUS b0, 0x063c = 0):

- before the next hand-over, when that scene's TA has finished and the 3D before it has ended;
- at the start of a scene on an idle GPU, before the list's load;
- not at all after a reset, which loads the list as new.

So neither a TA nor a 3D runs while pages come back. The pages of two scenes are in use at
once, until the second scene's hand-over. (As built here, the release before a hand-over
returned the wrong scene's pages: §12. The list checks of this section could not see it.)

**The render's end gets lost.** With that image every list was right, and the 3D still hung.
The GPU was idle (CLKGATESTATUS 0) and both cores had the end of render (EVENT_STATUS b18),
but the microkernel waited for it. Its dispatcher acknowledges TA_FINISHED (b13) and the
render's end from one snapshot and then branches to one handler, TA_FINISHED first. For a TA
that the host ran, `UK_TA_FINISH_GUARD` ended the task there. A render's end that came with
it was acknowledged and never handled. `UK_TA_FINISH_CHAIN=1` goes on to the snapshot's other
events. With overlap off no TA runs beside a 3D, so the two can't come together.

jellyfish, 800x600, 105 frames a run, the one list, a 5 ms wait. A run is right with no hang,
every frame's hash as with overlap off, and every list right in its links and count (not in
whose pages it had, §12; the large buffer hid that):

| image | right runs | what went wrong |
|---|---|---|
| release at the end (§9) | 0 of 5 | hangs, broken lists |
| the same, 0x0664 = 0 after the hand-over (`sgx544_ovl_one_pb=1`) | 0 of 4 | the same |
| the same, 0x0630 b1 for slot 1 (`sgx544_ovl_slots=1`) | 0 of 1 | 3 hangs of the 3D, pages not returned |
| release by the host | 0 of 2 | one hang of the 3D each, every list right |
| release by the host, and the end kept | 8 of 8 | - |

**Slots (U3).** 0x0674 reads 0 after a write on this chip, the GPU idle or not. Slot 1 then
used page 0, so opposite slots could not be tried. They are not needed for the above.

## 11. Whose event it is: the audit, and running out beside a 3D

On the base with `int2` merged, a 5 ms wait hung once more. The host had returned the pages
and the count showed them back, but EVENT_STATUS b0, which `scene_release()` waits for, was
clear. `scene_release()` only keeps b0 from starting the event program. A task started by the
1 kHz timer still reads the whole status, and acknowledges what it finds. That is the probable
cause: no trace caught it in the act.

Every place that acknowledges an event another party may wait for, from the code:

| where | what is lost | with overlap off |
|---|---|---|
| dispatcher: TA_FINISHED and the render's end in one snapshot | the render's end (§10) | no: no TA beside a 3D |
| dispatcher: b0, pages freed | the host's release | no: only the host's release waits for it |
| dispatcher: TA_FINISHED of a TA the host runs | the master's bit. A per-core scene reads the cores' bits and then waits up to 1 ms for the master's; a one-core scene has only the master's, and could time out | yes |
| `k_oom`, `k_oom_terminate`: b1, b2, b12 of a TA the host runs | the reason: the scene then times out | yes |
| event task: STATUS2 b7, data cache invalidated | the host's invalidate; the driver reads the cores instead (`sgx544_ta_dcu_wait_cores`) | yes, worked around |
| the 3D's kick and the next scene's start: the same invalidates, the same done bits | either one's wait | no |

`UK_HOST_EVENTS=1` (with `UK_XR_RELEASE_BY_HOST=1`; feature bit 10) covers the first four: the
dispatcher neither acknowledges nor handles b0, b1, b2, b12 and b13, and the driver takes them
out of the master's 0x4a58. It replaces `UK_TA_FINISH_CHAIN`. For the last row a TA beside a 3D
starts only when the microkernel has taken that 3D's kick (`ovl_kick_taken()`).

**Room for the next scene.** A scene starts beside a 3D only while the pages in use and a
reserve of 1/`PVRSGX_OVL_LIST_RESERVE_DIV` of the list fit in it (`pvrsgx_pb_list_due()`). Else
it waits for an idle GPU. The size of a scene isn't known before its TA has run, so one may
outgrow the reserve. The DPM then raises b1 or b2, and `scene_oom_wait()`:

1. pauses the TA (0x0a74 b0) and waits for the DPM's head to settle;
2. waits for the 3D to end, and returns its pages;
3. loads the TA's side of the list again from the live counters;
4. lets the TA go on (0x069c = 1).

With no pages to come, the scene is larger than the whole buffer: the log says so, and the
finish wait times out once. Such a scene needs a partial render, which this doesn't do.

**Runs** (2026-12-20, jellyfish 800x600, 105 frames, the default buffer, `UK_HOST_EVENTS=1`): 20
of 20 with overlap had no hang and every hash right: 8 with a 5 ms wait, 4 each with 0, 4.5
and 5.5 ms. pass50 with overlap: 50 of 50. These runs had §12's fault.

**Running out, on the tablet** (after §12's fix). 200 pages asked for, every fifth frame with
the jellyfish twice: in each of three runs (waits of 0, 3 and 5 ms) the TA ran out 21 times
beside a 3D, waited for the pages and went on. 600 pages with it six times: no frame ran out.
All frames were right by hash, no ownership check failed, and nothing timed out. A scene larger
than the whole buffer wasn't tested.

## 12. Whose pages a release returns

With 220 or 200 pages asked for (440 and 400 in the list), overlap hung with page faults at
addresses that are floats: something followed a page that had been written again while in use.
With 256, 320 and 600 pages every frame was right. A scene takes up to 168 pages, so only in
the small lists does it reach pages returned just before.

A check of ownership gave the reason. At a scene's start the list's order is noted, so the
pages its TA takes are known. At its hand-over none of them may be free. With 600 pages, 102
of 105 checks found the list with pages of the scene about to be drawn. The DPM releases the
pages of the scene whose state it has, and after the next scene's TA that is the next scene's.

### Ways to release the ended scene's

All run between the TA's end and the hand-over, with no TA and no 3D running. N is the ended
scene, N+1 the one whose TA has just finished. "Release" is: EVENT_STATUS b0 cleared; 0x4a58
b0 off; 0x063c = 3; 0x06a4 = 1; wait for EVENT_STATUS b0; 0x4a58 back; 0x063c = 0.

**A. Swap the state (chosen).** N's state is in a page of its own since its hand-over.

| step | writes | wait |
|---|---|---|
| store N+1's | 0x062c = N+1's page, 0x0c74 b9 off, 0x0694 = 1 | EVENT_STATUS, stored |
| clear | 0x0694 = 2 | EVENT_STATUS, cleared |
| load N's | 0x062c = N's page, 0x0694 = 4 | EVENT_STATUS, loaded |
| release | as above | b0 |
| clear | 0x0694 = 2 | cleared |
| load N+1's | 0x062c = N+1's page, 0x0694 = 4 | loaded |

The hand-over then moves N+1's state as before, and the driver copies it to the buffer's own page
(`pvrsgx_pb_state_va()`, `scene_state_keep()`), since N's job may be freed before its pages are
returned.

The move's store can't write that page itself. It writes only the first two words of the state;
the other 24 (the last at word 33) are from the TA's stores, in the scene's own page. A build
whose hand-over stored to the buffer's page returned two pages a scene: every frame was right
and links, count and ownership were too, while the pages in use rose until the reserve made the
next scene wait. The check now also wants no page in use but the new scene's.

With that, 600, 220 and 200 pages: 105 right frames each, 105 checks, none bad, at most 168
pages in use. 220 and 200 had hung every time. The swap inside `scene_oom_wait()`, which stores
the state of a scene that is still being binned, is right as well (§11).
*Shown wrong by:* a page of N+1 on the list; a count that doesn't fall by N's pages; a wait
that times out; a wrong frame of N+1 (its state came back damaged).

**B. Name slot 1.** 0x0630 b1 set around the release, as the move loads with b0 toggled. With
600 and 220 pages the frames were right and no check failed, but up to 749 pages stayed in
use: about five scenes. So it probably returns nothing, and the reload of a half-full list
hides it. Dropped.

**C. Opposite slots, the release at the 3D's end with a TA running.** The order of the working
driver. It needs slot 1's state page (0x0674), which reads 0 after a write on this chip (§10).

**D. The driver appends the pages itself.** The fallback, with no release by the hardware:

1. At N's start: the list's order. At its end: the head, which says what it took, and by how
   much the high halves of 0x0724 and 0x072c rose.
2. Read 0x0700 (tail and head), 0x0710, 0x0724, 0x072c.
3. In memory: the tail's link to N's first page, N's pages linked in order, the last one's
   link the end marker; a write barrier.
4. Load the TA's side from that, as after out of memory: 0x061c = N's last page and the old
   head; 0x0648 = the page before N's last; 0x0638 = the two counts less N's shares;
   0x0684 = 1; wait for EVENT_STATUS2 b0.
5. The hand-over loads the 3D's side from the TA's live counters, as always. 0x063c stays 0.

Not known: whether a load in the middle of the list's life keeps N+1's state valid, and what
0x072c counts (its share is measured, not understood). A list with no free page has no tail
to link to, so that case needs the list loaded as new.
*Shown wrong by:* 0x0700 or the counts not as loaded; then as for A.

### On the PC

`pvrsgx_pb_list_check()` and `pvrsgx_pb_release_run()` are free of the hardware. KUnit runs
them against a DPM that knows the owner of each page, with room for two scenes and not three.
The order of A keeps every page right over 15 scenes. The old order fails with "has a page of
the scene just binned", and passes when only the links and the count are looked at.

## 13. What overlap gains, and what the two passes compete for

Measured 2026-12-20 against the installed pair with overlap off (the event-fix microkernel,
whose TA no longer waits 1 ms for the master's bit), overlap 2 on one list with `own.bin`.
Medians in ms a frame, from the driver's job times.

**Where the time goes.** The next scene's TA starts 0.05-0.07 ms after the render's kick and
runs wholly beside it; the next render is kicked 0.1 ms after the last one ends. So nothing
starts late. What overlap takes off the frame comes back as a slower render, and a slower TA.
Invalidating the TA's caches alone instead of all of them (`sgx544_ovl_ta_inval=0`) changes
nothing.

| jellyfish | TA alone | TA beside a 3D | 3D alone | 3D with a TA | frame off -> on |
|---|---|---|---|---|---|
| 800x600 | 1.70 | 2.46 | 5.77 | 7.07 | 7.55 -> 7.17 |
| 1024x768 | 1.70 | 2.52 | 8.56 | 9.85 | 10.34 -> 9.94 |
| 2048x1536 | 2.21 | 3.04 | 29.04 | 30.37 | 31.35 -> 30.48 |

**What they compete for** (`sm_compete`: 20,000 triangles of about a pixel, then full-screen
layers of one kind, 800x600, two loads each way, every picture the same both ways):

| render | TA alone -> beside | 3D alone -> with a TA | frame off -> on |
|---|---|---|---|
| none (many vertices, few pixels) | 4.04 -> 4.73 | 1.82 -> 2.83 | 6.0 -> 4.9 (-18%) |
| depth only: 100 opaque layers | 6.07 -> 7.01 | 5.75 -> 6.14 | 11.9 -> 7.2 (-40%) |
| a trivial shader, blended: 14 layers | 4.34 -> 6.45 | 9.03 -> 11.81 | 13.5 -> 11.9 (-12%) |
| arithmetic: 1 layer of 5 dependent multiply-adds a lane | 4.09 -> 12.83 | 10.74 -> 14.25 | 14.9 -> 14.3 (-4%) |
| textures: 3 layers of one read, blended | 4.12 -> 10.33 | 9.40 -> 11.50 | 13.6 -> 11.6 (-15%) |

The geometry's vertex shading and the render's pixel shading run on the same USSE pipes.
A render that does its work in the ISP, with one trivial shader a pixel, leaves the TA nearly
alone and overlap saves 40%. One whose pixels need arithmetic makes the TA three times slower,
and overlap saves almost nothing. Texture reads are between the two. So the shared resource is
mostly the USSE, not memory. Whether the texture case waits on the USSE or on memory isn't
told apart. Many vertices with few pixels gain 18%, less than the TA's whole time, since the
two still slow each other.

**Real programs.** glmark2 fullscreen at 2048x1536 under Weston, three runs each: clear
11.95 -> 11.35 ms (5%), jellyfish 35.8 -> 34.4 ms (4%). Two clients: the busy one 8.19 ->
7.90 ms, the small one 46.5 -> 43.9 ms. The jellyfish drawn six or twelve times over: 0.1 and
1.1 ms of 33 and 37.

**Safety, all with no hang, time-out, fault or wrong frame:** 54 runs of the long comparison
(30 of jellyfish with forced waits of 0, 5 and 15 ms, 105 list checks each and none bad; three
times pass50; nine two-client runs; twelve Weston runs with the scanout checked); out of pages
at 200 pages (§11); reuse at 600, 220 and 200 pages (§12); stored depth (15 programs, 45
checks); the geometry and load series above.

**Before it could be the default**, what hasn't been shown:
- one-core scenes, which Mesa never makes now, and three cores (SGX544MP3);
- a scene larger than the whole buffer beside a 3D: the partial render isn't there (§11);
- recovery after a reset while both run, and a client killed mid-scene;
- overlap across VMs (mode 3) or with Weston's own frames between a client's;
- a long soak, hours, with the deqp GLES2 run (17,000 cases) and the GL tests;
- that a driver which knows the render's kind keeps overlap off where it doesn't pay: with
  pixel arithmetic it gains 4% and costs a slower TA, which shows as latency.

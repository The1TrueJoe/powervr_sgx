# SGX530: how the stock stack orders transfers against TA/3D kicks (clean-room spec)

This page answers three questions about the stock stack's job submission on the SGX530:
1. Can a TA/3D kick be submitted while a transfer is still running, or are they serialised?
2. How does a transfer command tell the firmware where to write its completion value, and does
   the 3D path differ?
3. What per-job state is reset or reloaded between a transfer and the next kick?

They come from a microkernel fault on our side. About once in 8 to 10 runs, a 3D kick faults
while a transfer is still running, at an address that looks like a heap base plus a garbage
offset.

It is a clean-room spec. The facts come from TI's SGX530 user space and microkernel (DDK 1.14,
the SGX530 rev 1.2.5 build) and from the GPL kernel module of the same DDK family (openpvrsgx).
They are written here in our own words as behaviour. No vendor code, tables or offsets are
reproduced.

| Tag | Meaning |
|---|---|
| **decomp** | Read from the vendor user space or microkernel. Not yet run by us. |
| **GPL module** | Read from the GPL kernel module (openpvrsgx). |
| **capture** | Seen on an OMAP3630 board running the stock stack (the earlier observation-only captures, cited). |

## Summary

1. **Submission is not serialised. Execution is, by sync objects and by the microkernel.**
   Renders and transfers have their own contexts and their own command buffers. Each submit
   posts a command to one shared kernel command ring, and neither the user space nor the
   kernel waits for the other kind of job. Ordering comes from sync objects named in each
   command, which the microkernel checks before it starts the job. That includes a pair of
   "transfer-queue" sync objects that a render command and a transfer command can both name.
   The 3D hardware is used by both kinds of job. The microkernel starts a 3D job only when its
   3D-busy state is clear.
2. **Completion values go to absolute device virtual addresses, in both paths.** For each sync
   object, the kernel copies the object's pending counts and the device addresses of its
   "write ops complete" and "read ops complete" words into the command. The command also has
   a list of (device address, value) status writes. Only the command itself is found by base
   plus offset: the context's command buffer base plus its read offset.
3. **Each 3D kick reloads the whole 3D register set from its command, including
   `BIF_3D_REQ_BASE`.** A transfer sets its own `BIF_3D_REQ_BASE` (0 on the stock), and the
   next render puts its own back. Each kernel command also carries the pending MMU and data
   cache invalidations. After each 3D job the microkernel pulses the ISP's reset
   ([sgx530-3d-setup-cleanroom.md](sgx530-3d-setup-cleanroom.md) §1).

## 1. Submission and ordering

**Two contexts, two command buffers (decomp).**
- A render context's TA and 3D work goes in through the kick call (`SGX_DOKICK`). The
  command lives in the render context's command buffer.
- A transfer goes in through the transfer submit call (`SGX_SUBMITTRANSFER`). User space
  first writes the transfer command into the transfer context's own command buffer. That
  buffer is mapped to user space and holds commands at 64-byte-aligned write offsets. The
  submit then hands the kernel that buffer, the command's offset in it, the hardware
  transfer context's device address and the sync object handles.
- Neither call waits on the other kind of job. The transfer path does poll its own command
  buffer for space (it waits while the buffer is full, with a "TQ stuck" dump after a long
  wait), but that only concerns the transfer context's own earlier commands.

**One kernel command ring (GPL module).**
- Both calls end in the same kernel function, which posts one entry to the kernel's command
  ring: 256 entries, a write offset the host advances and a read offset the microkernel
  advances.
- An entry has four parts:
  - the microkernel entry point for its command type, so a TA command and a transfer
    command start different handlers;
  - the cache-control bits (§3);
  - for a transfer, the hardware transfer context's device address;
  - for a TA kick, the render context's data.
- The host does not wait for earlier entries to finish, only for ring space.

**What orders them: sync objects (GPL module, decomp).**
- Every command lists source and destination sync objects, each with the pending write and
  read counts sampled at submit time. The microkernel starts the job only when each source's
  "write ops complete" has reached its pending value, and each destination's read and write
  counts have too.
- The transfer context owns two extra sync objects, a "TA" one and a "3D" one. They are
  allocated when the context is created. A transfer takes a write op on either or both when
  its flags ask.
- The render's TA command has matching slots, "TA after the transfer queue" and "3D after
  the transfer queue": a pending count and complete-word addresses for each. A render that
  must follow a transfer, such as a draw that reads a freshly uploaded texture, waits on
  those slots or on the texture's own sync object.
- With no shared sync object, a render's 3D and a transfer have no ordering between them.

**The 3D hardware is shared (decomp, partly established).**
- The stock transfer is itself a 3D job (render type 3), so a transfer and a render's 3D
  can't run on the hardware at the same time.
- The microkernel keeps a 3D-busy bit in its persistent state word. It sets the bit at every
  3D kick and clears it in the end-of-render handling. Its scheduler checks the bit before
  it picks the next 3D job.
- **Not established:** whether one bit gates both a pending transfer and a pending render's
  3D, and which goes first when both are ready. The scheduler's branches weren't fully
  decoded.

## 2. Where completion is written

**Transfer (GPL module, decomp).** The transfer command has a "shared" tail that the kernel
fills at submit time. It holds:
- the source sync objects. Each gets its pending write and read counts, and the device
  addresses of its "write ops complete" and "read ops complete" words;
- the destination sync objects. Each gets the same, plus a second read counter and its
  complete-word address;
- the transfer context's TA and 3D sync objects. Each gets a pending write count, a pending
  read count and the two complete-word addresses. An unused one has address 0;
- a short list of status writes, each a device address and a 32-bit value. User space fills
  these.

Every address is an **absolute 28-bit device virtual address**, taken from the sync
object's kernel record. No address is an offset from a heap base or a context base, and none
is an index. When the job ends, the microkernel writes each destination's pending value + 1
to its "write ops complete" address, bumps each source's read complete, and makes the status
writes.

**3D path (GPL module).**
- The same mechanism, in the TA command's shared part. It has separate source and destination
  lists for the TA and the 3D, the transfer-queue sync slots above, and two status-write
  lists (TA done, 3D done).
- All of it is absolute device addresses, so it doesn't differ from the transfer path.

**Base plus offset is used for one thing: finding the command.**
- The microkernel reads a transfer command at the transfer context's command buffer base plus
  that buffer's read offset, which wraps at the buffer's size.
- The buffer base comes from the hardware transfer context, whose absolute device address is
  in the kernel ring entry.
- User space advances the write offset after writing a command.
- A render command is found the same way, through the render context.

## 3. Per-job state reset or reloaded

**Kernel, every command (GPL module).**
- The kernel keeps a pending set of cache-control bits: MMU page-directory invalidate,
  page-table invalidate, SLC invalidate and data-cache invalidate. Memory map and unmap
  operations add to it.
- Every ring entry carries the whole pending set, and posting the entry clears it.
- The microkernel does those invalidations before it handles the command. So the first
  command after a mapping change, transfer or kick, invalidates the MMU caches.

**Microkernel, every render 3D kick (decomp).**
- It writes the full 3D register set from the command:
  - `BIF_3D_REQ_BASE` (0xcac) and `BIF_ZLS_REQ_BASE` (0xcb0);
  - the pixel back end;
  - `ISP_RENDER` 0, the render box 0, and `ISP_RGN_BASE`;
  - the ISP's mode, cull and depth-bias words;
  - the ZLS control and its load and store bases;
  - the background object's depth, flags and tag;
  - the pixel-event program's exec, data and info;
  - the USE filter registers;
  - `DMS_CTRL`'s pixel partitions.
- Once per pass of its event loop, it invalidates the USE code cache, the PDS caches and the
  TSP's parameter cache.
- Nothing is inherited from the transfer that ran before.

**Transfer then render (capture, 2026-11-26).**
- The stock transfer wrote `BIF_3D_REQ_BASE` = 0, 0x404 = 3, 0x408 = 0, its own background
  tag (0x4c4) and pixel event (0xa5c).
- The next render put 0x404, 0x408, 0x4c4, 0xa5c and 0xcac back to its own values.
- So `BIF_3D_REQ_BASE` is per-job state that alternates between a transfer's value and a
  render's.

**After every 3D job (decomp).** The microkernel pulses the ISP's soft reset once the ISP's
clock has gated after the end of render
([sgx530-3d-setup-cleanroom.md](sgx530-3d-setup-cleanroom.md) §1).

**Microkernel working registers (decomp).**
- Each microkernel event task starts by zeroing its per-pass working registers.
- State that lasts across tasks lives only in a few secondary attribute registers (the busy
  and owed flags of §1) and in the control block in memory.
- Context pointers (the current render and transfer contexts) are loaded from the control
  block when they're used. They aren't kept in registers from one event to the next.

## What this suggests checking on our side

Not code: these are the places the stock stack's behaviour differs from what a
"heap base + garbage offset" fault needs.
- **A 3D kick that runs with a register a transfer set,** above all `BIF_3D_REQ_BASE`. Any
  address the 3D reads relative to it lands at "base + offset". The stock rewrites it on
  every kick.
- **A microkernel offset or pointer kept in a register across two event tasks,** such as a
  command buffer read offset, or a context pointer carried from the transfer handler into the
  kick handler. The stock reloads these from memory each time.
- **Two command buffers read with one offset.** On the stock, each context has its own base
  and read offset.

## Not established

- How the microkernel's scheduler arbitrates a ready transfer against a ready render 3D:
  priority, and whether one 3D-busy bit gates both.
- Whether the stock lets two microkernel event tasks run at once, and if so what guards the
  shared state.
- What the stock GLES driver passes in the transfer-queue sync slots for an ordinary draw
  after an upload: always, or only when the texture is in flight.

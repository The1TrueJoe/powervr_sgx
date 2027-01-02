# Golden microkernel images

Byte-for-byte references for the serial (non-overlap) microkernel image of each
core. The images themselves are never checked in — `ukernel/.gitignore` ignores
every built `*.bin` — so the golden is the image's **SHA-256 and size**.
`ukernel-golden` CI rebuilds the image from source and fails on any mismatch, so
refactors meant to preserve the image are caught automatically.

- `sgx545.sha256` — SGX545 serial image (14400 B / 1800 instructions), built by
  `ukernel/build.py` with `UK_OVERLAP` unset.
- `sgx530.sha256` — SGX530 image (17248 B), built by
  `ukernel/build.py sgx530`. It is still being brought up, so it changes on
  purpose; the golden catches a shared change that moves it unintentionally.
- `sgx531.sha256`: SGX531 image (16848 B), built by
  `ukernel/build.py sgx531`. It runs transfers and native renders on an MT8377, and
  changes on purpose during bring-up.
- `sgx535.sha256`: SGX535 image (17640 B), built by
  `ukernel/build.py sgx535`: the image a CE4100 runs. Like the SGX530's, it
  changes on purpose during bring-up.
- `sgx544.sha256` — SGX544 image (20624 B), built by `ukernel/build.py
  sgx544` with its core file's defaults: the one-list TA/3D overlap image the
  SGX544MP2 board's default firmware runs. It assembles with `sgx2-asm`,
  which `ukernel/sgx-asm.sh` builds beside `sgx-asm`.

The golden is the image only. The `.usse` header around it
([docs/USSE-FORMAT.md](../../docs/USSE-FORMAT.md)) is outside the hash: the
build ID and the format word live there. `check.py` also checks the `.usse` the
builder writes beside the image with `tools/ukernel/usse-info.py` and confirms
its payload is these bytes. When the header changed for format 1 (the reserved
word at 0x30 became `format`, written as 0x00010000), the image bytes and both
hashes stayed the same.

Verify locally:

    python3 ukernel/golden/check.py
    python3 ukernel/golden/check.py sgx530
    python3 ukernel/golden/check.py sgx531
    python3 ukernel/golden/check.py sgx535
    python3 ukernel/golden/check.py sgx544

Regenerate after an intentional change:

    python3 ukernel/golden/check.py --write
    python3 ukernel/golden/check.py sgx530 --write
    python3 ukernel/golden/check.py sgx531 --write
    python3 ukernel/golden/check.py sgx535 --write

Debug a mismatch — build a reference from a known-good checkout, then diff:

    git worktree add /tmp/good <known-good-commit>
    python3 /tmp/good/ukernel/build.py /tmp/ref.bin /tmp/ref.json
    python3 ukernel/golden/check.py --ref /tmp/ref.bin   # prints the first differing word

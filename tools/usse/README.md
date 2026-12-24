# usse

The toolchain for USSE programs and the `.usse` files powervr_sgx loads.

```
pip install ./tools/usse          # or: PYTHONPATH=tools/usse python3 -m usse
usse asm ukernel/ukernel.usasm -c sgx545 -o sgx545.usse
usse info --core sgx545 sgx545.usse
usse disasm sgx545.usse
```

| Command | What it does |
|---|---|
| `asm` | Assembles a `.usasm` source into a `.usse` file. |
| `disasm` | Turns a `.usse` file or image back into a listing that `asm` reads. |
| `info` | Prints a header and checks it as the driver does. |
| `verify` | Runs `info --strict`, checks that every word decodes, and that the listing assembles back to the same image. |
| `diff` | Shows the instructions that differ between two images. |
| `emu` | Runs one task in the emulator, or `--check` for the microkernel's emulator tests. |
| `golden` | Rebuilds the microkernel and checks its golden hash. |
| `fmt` | Lays out `.usasm` sources. |
| `lint` | Assembles a source and reports likely mistakes. |

`usse COMMAND --help` describes each command's options. Errors print as
`file:line: error: ...`, followed by a note for each include or macro that
led there.

The package is pure Python with no dependencies. Encoding and decoding go
through the host tools generated from the ISA descriptions: `sgx-asm` and
`sgx-disasm` for USSE1, `sgx2-asm` and `sgx2-disasm` for USSE2.
`sh ukernel/sgx-asm.sh DIR` builds all four without a Mesa build, and
`SGX_ASM=DIR/sgx-asm` points `usse` at them. `info`, `fmt`,
`asm --syntax-only` and `verify --header-only` need no tools at all. `emu`
and `golden` run inside a checkout of the repository.

New to it? `docs/USSE-ASM.md` starts with a quick start: install, build the
encoder tools, then assemble and inspect a short program.

The language is described in `docs/USSE-ASM.md`, the file format in
`docs/USSE-FORMAT.md`, and the microkernel build in
`docs/UKERNEL-TOOLING.md`. The unit tests are run with
`python3 -m unittest discover -s tools/usse/tests`.

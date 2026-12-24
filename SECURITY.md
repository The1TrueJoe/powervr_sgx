# Security policy

powervr_sgx includes a kernel driver that runs with full privileges and talks to GPU
hardware, so we treat security reports seriously.

## Supported versions

| Version | Fixes |
|---|---|
| 0.3.x (`release/v0.3`) | Security and bug fixes, until 0.4.0 ships |
| `dev` | Everything, first |
| Older | None: please upgrade |

## Reporting a vulnerability

Please don't open a public issue for a security problem. Report it privately through
[GitHub's vulnerability reporting](https://github.com/The1TrueJoe/powervr_sgx/security/advisories/new)
(the Security tab, "Report a vulnerability"), or email **joseph@telaak.dev**, with:

- what is affected (the kernel driver, the microkernel, Mesa, the packages or the apt
  repository) and which version;
- how to reproduce it, and what an attacker gains (for example, a local user reaching kernel
  memory through the uAPI, or one GPU client reading another's buffers);
- your hardware, if it matters.

You'll get an answer within a week. We'll agree a disclosure date with you, fix the problem on
`dev` and `release/v0.3`, and credit you in the release notes unless you'd rather not be named.

## Scope

In scope: the `powervr_sgx` DRM driver and its uAPI, the open microkernel, the Mesa `sgx`
driver, the Debian packages, and the apt repository's signing. A GPU hang that the driver
recovers from is a bug, not a vulnerability: report it with the
[bug template](https://github.com/The1TrueJoe/powervr_sgx/issues/new?template=bug.yml).

Experimental cores run only with `powervr_sgx.allow_unisolated=1` where their clients aren't
isolated from each other. That's documented behavior, not a vulnerability.

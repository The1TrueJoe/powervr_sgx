# SPDX-License-Identifier: MIT OR Apache-2.0
# Copyright © 2026 Andrew Haines
"""Count the memory operations each microkernel handler makes in one task.

    python3 ukernel/stores.py [core]          # default sgx545; SGX_CORE and the UK_* variables also work

On the SGX544 a task the event PDS starts may make only ten memory
operations, loads and stores alike; the eleventh stalls it. A task started by
`emit` with bit 24 of the control word clear has no limit, and with EVENT_EMIT
(cores/sgx544/core.usasm) the handlers run in such a task, `worker`; the event
task itself makes none (docs/UKERNEL.md, "The SGX544"). This walks the assembled
program (build.program, after the front end has resolved every branch target
and lowered a USSE2 core's program) as a control-flow graph
(branches, the call to do_ta and its lapc, the end flag) and gives, per
handler, from its label to the end of the task: the most and the fewest `st`
on any path, the most `ld`, the most `ld` and `st` together, the most `str`
(core register writes; whether `ldr`/`str` count against the ten is not known)
and the most `idf`.

A loop that stores (a list walk) makes the count unbounded: it is shown as
"n+loop", n being the stores outside the loop's body plus one pass of it. A
path that branches back to `kick` to take the next command (raise_host_irq)
stops there: each further command taken in the same task adds its own count.
"""
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import build  # noqa: E402

# The handlers, in the order the event entry and the kick dispatch reach them.
ROOTS = ["event", "worker", "init", "kick", "k_getmiscinfo", "k_power", "k_ctxsuspend",
         "k_cleanup", "k_ta", "do_ta", "k_transfer", "k_oom", "k_oom_terminate",
         "ta_finished", "pixel_done", "free_done", "render_complete",
         "kick_adv", "kick_end", "complete_irq", "raise_host_irq"]

_PRED = re.compile(r"^\((!?)p\d\)\s*")
# the data fence: idf, or the word a USSE2 core writes for it (`.lower usse1,
# idf=f8200000`, cores/sgx544/core.usasm)
IDF_FORMS = ("idf", "f8200000")


def parse(text):
    t = text.strip()
    pred = bool(_PRED.match(t))
    body = _PRED.sub("", t)
    op = body.split(None, 1)[0]
    m = re.match(r"(ba|br)\s+#(-?\d+)", body)
    return op, pred, m, body


def graph(items):
    n = len(items)
    succ = [[] for _ in range(n)]
    kinds = []
    calls = []
    for i, it in enumerate(items):
        op, pred, br, body = parse(it.text) if it.raw is None else ("raw", False, None, "")
        kinds.append(op)
        if br:
            tgt = int(br.group(2)) if br.group(1) == "ba" else i + int(br.group(2))
            if "link" in body:
                calls.append(i)
            succ[i].append(tgt)
            if pred:
                succ[i].append(i + 1)
        elif op == "nop" and re.search(r"\bend\b", body):
            pass                                # end of the task
        elif op == "lapc":
            succ[i] = ["ret"]
        else:
            succ[i].append(i + 1)
    for i in range(n):
        if succ[i] == ["ret"]:
            succ[i] = [c + 1 for c in calls]
    return succ, kinds


def weights(kinds):
    return {
        "st": [1 if k.startswith("st.") else 0 for k in kinds],
        "ld": [1 if k.startswith("ld.") else 0 for k in kinds],
        "mem": [1 if k.startswith(("st.", "ld.")) else 0 for k in kinds],
        "str": [1 if k == "str" else 0 for k in kinds],
        "idf": [1 if k in IDF_FORMS else 0 for k in kinds],
    }


def sccs(succ):
    """Tarjan's, iterative: the component of each node, components in reverse
    topological order."""
    n = len(succ)
    index, low, on, stack, comp = {}, {}, set(), [], [None] * n
    comps = []
    counter = 0
    for root in range(n):
        if root in index:
            continue
        work = [(root, 0)]
        while work:
            v, pi = work.pop()
            if pi == 0:
                index[v] = low[v] = counter
                counter += 1
                stack.append(v)
                on.add(v)
            recurse = False
            for j in range(pi, len(succ[v])):
                w = succ[v][j]
                if w not in index:
                    work.append((v, j + 1))
                    work.append((w, 0))
                    recurse = True
                    break
                if w in on:
                    low[v] = min(low[v], index[w])
            if recurse:
                continue
            if low[v] == index[v]:
                c = []
                while True:
                    w = stack.pop()
                    on.discard(w)
                    comp[w] = len(comps)
                    c.append(w)
                    if w == v:
                        break
                comps.append(c)
            if work:
                u = work[-1][0]
                low[u] = min(low[u], low[v])
    return comp, comps


def main():
    core = build.select_core(sys.argv)
    p = build.program(core)
    items, offset = p.items, p.labels
    n = len(items)
    succ, kinds = graph(items)
    # cut the re-entries into `kick` from after it (raise_host_irq's drain)
    kick = offset["kick"]
    reenter = set()
    for i in range(n):
        if i > kick and kick in succ[i]:
            succ[i] = [s for s in succ[i] if s != kick]
            reenter.add(i)
    succ = [[s for s in ss if s < n] for ss in succ]
    comp, comps = sccs(succ)
    w = weights(kinds)
    cyc = [len(c) > 1 or any(v in succ[v] for v in c) for c in comps]
    csucc = [set() for _ in comps]
    for v in range(n):
        for s in succ[v]:
            if comp[s] != comp[v]:
                csucc[comp[v]].add(comp[s])
    res = {}
    for metric in ("st", "ld", "mem", "str", "idf"):
        cw = [sum(w[metric][v] for v in c) for c in comps]
        hi, lo, loop, re_ = [0] * len(comps), [0] * len(comps), [False] * len(comps), [False] * len(comps)
        for ci in range(len(comps)):                    # reverse topological order
            nxt = csucc[ci]
            hi[ci] = cw[ci] + max((hi[s] for s in nxt), default=0)
            lo[ci] = cw[ci] + min((lo[s] for s in nxt), default=0)
            loop[ci] = (cyc[ci] and cw[ci] > 0) or any(loop[s] for s in nxt)
            re_[ci] = any(v in reenter for v in comps[ci]) or any(re_[s] for s in nxt)
        res[metric] = (hi, lo, loop, re_)

    def fmt(metric, ci, which):
        hi, lo, loop, _ = res[metric]
        v = hi[ci] if which == "hi" else lo[ci]
        return f"{v}+loop" if loop[ci] and which == "hi" else str(v)

    print(f"{p.core}: memory operations per task, from each handler's label "
          f"to the task's end")
    print(f"{'handler':18} {'st max':>8} {'st min':>7} {'ld max':>8} {'ld+st':>8} "
          f"{'str max':>8} {'idf max':>8}  notes")
    for r in ROOTS:
        if r not in offset or offset[r] >= n:
            continue
        ci = comp[offset[r]]
        note = []
        if res["st"][3][ci]:
            note.append("may take the next command (re-enters kick)")
        print(f"{r:18} {fmt('st', ci, 'hi'):>8} {fmt('st', ci, 'lo'):>7} "
              f"{fmt('ld', ci, 'hi'):>8} {fmt('mem', ci, 'hi'):>8} "
              f"{fmt('str', ci, 'hi'):>8} {fmt('idf', ci, 'hi'):>8}  {'; '.join(note)}")


if __name__ == "__main__":
    main()

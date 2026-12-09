# Deferred work register

Changes proposed for flaco but not made, because they change data layout, control flow,
arithmetic, the interface or the files' boundaries, and so need their own proposal, before and
after measurements (speed on every target, sizes, stack, output bytes) and a way back. Nothing
here is needed because the code is compact or unconventional: each entry says what it would
gain. Add an entry before starting any of them; record the decision and the numbers here.

| # | Proposal | Why | Affects | Status |
|---|---|---|---|---|
| 1 | Group `Flaco`'s members by role (configuration, memory, bit writer, stream books, caches) | Easier to read the struct | Public struct layout: ABI, alignment, cache locality, `sizeof(Flaco)` on small targets | Not started; needs an interface decision (0.x may change it) |
| 2 | Rename the public member `Flaco.pmax` to `max_partition_order` | Same name as the level table and `setup` use since 0.1.1 | Source compatibility of code that reads the member | Not started; needs an interface decision |
| 3 | Typed views of the caller's memory (a struct of pointers set once in `flaco_init`) instead of `void *` casts (`e->lpc`, `e->vb`, `e->pcm`) | Fewer casts at the use sites | `Flaco` layout; codegen of hot loops | Not started |
| 4 | Small `static inline` helpers for repeated fragments (the channel-copy refresh in `res_pass` appears three times) | Shorter `res_pass` | Inlining and register use in the hottest function; must not split the fused pass | Not started; measure on Cortex-M3 and x86-64 first |
| 5 | Split `src/flaco.c` into several files with a generated single-file amalgamation for distribution | Navigation | Build files, the "one file" promise, cross-file inlining | Not started; the source map and section comments serve for now |
| 6 | More renames of short locals (`M`, `w`, `bsub`, `fp_`, `kk`) | Readability | None if done like 0.1.1's (`tools/gate`) | Open: each must be checked for its meaning first |
| 7 | `rice_est` starting hint from the partition above (about 3% at level 8 in one developer measurement) | Speed | Must give the same parameter, so the same bytes | Idea from the 0.1.0 speed pass |
| 8 | Collecting the four stereo kinds in one pass (`frame` calls `collect` four times) | Speed | Same `Stat`s; memory traffic | Idea from the 0.1.0 speed pass |
| 9 | Order-32 loops of level 10 on 24-bit audio | Speed | The best form differs per machine | Idea from the 0.1.0 speed pass |
| 10 | Write the implementation-defined arithmetic (docs/PORTABILITY.md) in fully defined forms | Strict C99 portability to unusual machines | Every kernel; speed; must keep the bytes | Not planned: every supported compiler defines it; a real target that needs it comes first, with a reproducer |
| 11 | Shorter usage line in the program (one line is 103 columns) | Formatting | The program's help text | Trivial; left as is so the help reads the same |

## Rules for any of them

- One change per commit or branch, never mixed with readability changes.
- Output: byte-identical for the same input, settings and build switches, unless the entry is
  explicitly an algorithm change (then its size and speed effect are the point and are measured).
- Speed: the same compiler and flags on the same host, alternating old and new, at least 10
  paired runs, median and spread; a slowdown over 1% is investigated, a confirmed one rejected.
- Sizes: object text size, `flaco_mem`, stack (Cortex-M3) must not grow without approval.

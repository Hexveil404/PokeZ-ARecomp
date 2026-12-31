// One AArch64 instruction at a time (runtime/hle/interp.c): for functions a code mod has changed, which can't run as
// translated C (the control flow around it: runtime/hle/interp_run.c).
#pragma once
#include <stdbool.h>
#include <stdint.h>

struct Cpu;

// Runs the one instruction w (at guest address pc) on c. Not for branches (b, bl, b.cond, cbz/cbnz, tbz/tbnz, br, blr,
// ret), svc, brk, udf: false for those. False, with nothing changed, for one it doesn't know. c NULL: only says whether
// it knows it.
bool interp_op(struct Cpu *c, uint32_t w, uint64_t pc);

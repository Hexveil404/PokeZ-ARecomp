// Code that isn't lifted, run from the guest's memory (interp_run.c)
#pragma once
#include "../cpu.h"

// Where to start, and the function around it: a jump inside [lo, hi) stays in the interpreter. Code a mod made: both ~0
typedef struct { uint64_t pc, lo, hi; } Interp;
void interp_run(Cpu *c);           // c->pc: the Interp's address
bool interp_known(uint32_t w);     // an instruction it can run

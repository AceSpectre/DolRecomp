#pragma once

#include "cpu.h"
#include "../frontend/decoder.h"

/* Runs one instruction. cpu->pc is what comes after it, or an exception. */
void ppc_execute(CPUState* cpu, const PPCInst* inst);
void ppc_interpret(CPUState* cpu, u32 raw, u32 address);

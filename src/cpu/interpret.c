// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ExpansionPak

/*
 * One instruction at a time, for code that was not there to be translated:
 * what a program loads or writes while it runs.
 */
#include "interpret.h"

#include <math.h>
#include <string.h>

#define XER_SO 0x80000000u
#define XER_CA 0x20000000u

static bool reg_in_wrapped_range(u8 start, u32 count, u8 reg) {
    for (u32 i = 0; i < count; i++) {
        if (((u32)start + i) % 32u == reg)
            return true;
    }
    return false;
}

static u32 cr_shift(u8 crf) {
    return 4u * (7u - (u32)crf);
}

static u32 get_cr_field(const CPUState* cpu, u8 crf) {
    return (cpu->cr >> cr_shift(crf)) & 0xFu;
}

static void set_cr_field(CPUState* cpu, u8 crf, u32 bits) {
    u32 shift = cr_shift(crf);
    cpu->cr = (cpu->cr & ~(0xFu << shift)) | ((bits & 0xFu) << shift);
}

static u32 mtcrf_mask(u8 crm) {
    u32 mask = 0;
    for (u32 crf = 0; crf < 8; crf++) {
        if (crm & (0x80u >> crf))
            mask |= 0xFu << cr_shift((u8)crf);
    }
    return mask;
}

static void set_cr0_from_gpr(CPUState* cpu, u8 reg) {
    s32 value = (s32)cpu->gpr[reg];
    u32 bits = 0;

    if (value < 0) bits |= 0x8u;
    if (value > 0) bits |= 0x4u;
    if (value == 0) bits |= 0x2u;
    bits |= (cpu->xer & XER_SO) ? 1u : 0u;

    set_cr_field(cpu, 0, bits);
}

static void compare_s32_values(CPUState* cpu, u8 crf, u32 lhs, u32 rhs) {
    s32 a = (s32)lhs;
    s32 b = (s32)rhs;
    u32 bits = 0;

    if (a < b) bits |= 0x8u;
    if (a > b) bits |= 0x4u;
    if (a == b) bits |= 0x2u;
    bits |= (cpu->xer & XER_SO) ? 1u : 0u;

    set_cr_field(cpu, crf, bits);
}

static void compare_u32_values(CPUState* cpu, u8 crf, u32 a, u32 b) {
    u32 bits = 0;

    if (a < b) bits |= 0x8u;
    if (a > b) bits |= 0x4u;
    if (a == b) bits |= 0x2u;
    bits |= (cpu->xer & XER_SO) ? 1u : 0u;

    set_cr_field(cpu, crf, bits);
}

static void set_ca(CPUState* cpu, bool ca) {
    cpu->xer = (cpu->xer & ~XER_CA) | (ca ? XER_CA : 0u);
}

static void set_ca_from_u64(CPUState* cpu, u64 value) {
    set_ca(cpu, ((value >> 32) & 1u) != 0);
}

static u32 dform_ea(CPUState* cpu, const PPCInst* inst, bool update) {
    if (inst->rA == 0 && !update)
        return (u32)(s32)inst->simm;
    return cpu->gpr[inst->rA] + (u32)(s32)inst->simm;
}

static u32 xform_ea(CPUState* cpu, const PPCInst* inst, bool update) {
    if (inst->rA == 0 && !update)
        return cpu->gpr[inst->rB];
    return cpu->gpr[inst->rA] + cpu->gpr[inst->rB];
}

static bool branch_condition(CPUState* cpu, u8 bo, u8 bi) {
    bool ctr_ok = true;
    bool cr_ok = true;

    if ((bo & 0x04u) == 0) {
        cpu->ctr--;
        ctr_ok = ((((cpu->ctr != 0) ? 1u : 0u) ^ ((bo >> 1) & 1u)) != 0);
    }

    if ((bo & 0x10u) == 0) {
        bool bit_set = (cpu->cr & (0x80000000u >> bi)) != 0;
        cr_ok = bit_set == (((bo >> 3) & 1u) != 0);
    }

    return ctr_ok && cr_ok;
}

static u32 mask32(u8 mb, u8 me) {
    u32 mask = 0;
    u8 bit = mb;

    for (;;) {
        mask |= 0x80000000u >> bit;
        if (bit == me)
            break;
        bit = (u8)((bit + 1) & 31);
    }

    return mask;
}

static u32 rotl32(u32 value, u32 sh) {
    sh &= 31u;
    return sh ? ((value << sh) | (value >> (32u - sh))) : value;
}

static f32 f32_from_bits(u32 bits) {
    f32 value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

static u32 f32_to_bits(f32 value) {
    u32 bits;
    memcpy(&bits, &value, sizeof(bits));
    return bits;
}

static f64 f64_from_bits(u64 bits) {
    f64 value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

static u64 f64_to_bits(f64 value) {
    u64 bits;
    memcpy(&bits, &value, sizeof(bits));
    return bits;
}

static f64 ps_round(f64 value) {
    return (f64)(f32)value;
}

static f64 ps_from_bits(u32 bits) {
    return (f64)f32_from_bits(bits);
}

static u32 ps_to_bits(f64 value) {
    return f32_to_bits((f32)value);
}

static void set_cr1_from_fpscr(CPUState* cpu) {
    set_cr_field(cpu, 1, (cpu->fpscr >> 28) & 0xFu);
}

static void compare_f32_values(CPUState* cpu, u8 crf, f32 a, f32 b) {
    u32 bits;

    if (a < b) bits = 0x8u;
    else if (a > b) bits = 0x4u;
    else if (a == b) bits = 0x2u;
    else bits = 0x1u;

    set_cr_field(cpu, crf, bits);
}

static u32 arith_shift_right(u32 value, u32 sh) {
    if (sh == 0)
        return value;
    if (sh > 31)
        return (value & 0x80000000u) ? 0xFFFFFFFFu : 0u;

    if ((value & 0x80000000u) == 0)
        return value >> sh;

    return (value >> sh) | ~(0xFFFFFFFFu >> sh);
}

static void update_sraw_ca(CPUState* cpu, u32 value, u32 sh) {
    bool ca = false;

    if (sh > 0) {
        if (sh > 31)
            ca = (value & 0x80000000u) != 0;
        else
            ca = (value & 0x80000000u) && ((value << (32u - sh)) != 0);
    }

    set_ca(cpu, ca);
}

static u32 cr_bit(const CPUState* cpu, u8 bit) {
    return (cpu->cr >> (31u - bit)) & 1u;
}

static void set_cr_bit(CPUState* cpu, u8 bit, u32 value) {
    u32 mask = 0x80000000u >> bit;
    cpu->cr = (cpu->cr & ~mask) | (value ? mask : 0u);
}

void ppc_execute(CPUState* cpu, const PPCInst* inst) {
    cpu->pc = inst->address + 4;

    switch (inst->op) {
    case PPC_OP_MULLI:
        cpu->gpr[inst->rD] = (u32)((s64)(s32)cpu->gpr[inst->rA] *
                                    (s64)(s32)inst->simm);
        break;

    case PPC_OP_SUBFIC: {
        u64 res = (u64)(u32)(s32)inst->simm + (u64)(~cpu->gpr[inst->rA]) + 1u;
        cpu->gpr[inst->rD] = (u32)res;
        set_ca_from_u64(cpu, res);
        break;
    }

    case PPC_OP_ADDI:
        cpu->gpr[inst->rD] = (inst->rA == 0)
            ? (u32)(s32)inst->simm
            : cpu->gpr[inst->rA] + (u32)(s32)inst->simm;
        break;

    case PPC_OP_ADDIC:
    case PPC_OP_ADDIC_DOT: {
        u64 res = (u64)cpu->gpr[inst->rA] + (u64)(u32)(s32)inst->simm;
        cpu->gpr[inst->rD] = (u32)res;
        set_ca_from_u64(cpu, res);
        if (inst->op == PPC_OP_ADDIC_DOT)
            set_cr0_from_gpr(cpu, inst->rD);
        break;
    }

    case PPC_OP_ADDIS:
        cpu->gpr[inst->rD] = (inst->rA == 0)
            ? ((u32)(s32)inst->simm << 16)
            : cpu->gpr[inst->rA] + ((u32)(s32)inst->simm << 16);
        break;

    case PPC_OP_CMPI:
        compare_s32_values(cpu, inst->crfD, cpu->gpr[inst->rA], (u32)(s32)inst->simm);
        break;

    case PPC_OP_CMPLI:
        compare_u32_values(cpu, inst->crfD, cpu->gpr[inst->rA], inst->uimm);
        break;

    case PPC_OP_CMP:
        compare_s32_values(cpu, inst->crfD, cpu->gpr[inst->rA], cpu->gpr[inst->rB]);
        break;

    case PPC_OP_CMPL:
        compare_u32_values(cpu, inst->crfD, cpu->gpr[inst->rA], cpu->gpr[inst->rB]);
        break;

    case PPC_OP_TWI:
        if (ppc_trap_condition(inst->to, cpu->gpr[inst->rA], (u32)(s32)inst->simm))
            ppc_program_exception(cpu, PPC_PROGRAM_TRAP, inst->address);
        break;

    case PPC_OP_ORI:
        cpu->gpr[inst->rA] = cpu->gpr[inst->rS] | inst->uimm;
        break;

    case PPC_OP_ORIS:
        cpu->gpr[inst->rA] = cpu->gpr[inst->rS] | ((u32)inst->uimm << 16);
        break;

    case PPC_OP_XORI:
        cpu->gpr[inst->rA] = cpu->gpr[inst->rS] ^ inst->uimm;
        break;

    case PPC_OP_XORIS:
        cpu->gpr[inst->rA] = cpu->gpr[inst->rS] ^ ((u32)inst->uimm << 16);
        break;

    case PPC_OP_ANDI:
        cpu->gpr[inst->rA] = cpu->gpr[inst->rS] & inst->uimm;
        set_cr0_from_gpr(cpu, inst->rA);
        break;

    case PPC_OP_ANDIS:
        cpu->gpr[inst->rA] = cpu->gpr[inst->rS] & ((u32)inst->uimm << 16);
        set_cr0_from_gpr(cpu, inst->rA);
        break;

    case PPC_OP_ADD:
    case PPC_OP_ADDO: {
        u32 a = cpu->gpr[inst->rA];
        u32 b = cpu->gpr[inst->rB];
        u32 res = a + b;
        cpu->gpr[inst->rD] = res;
        if (inst->oe) ppc_set_xer_ov(cpu, ppc_add_overflowed(a, b, res));
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rD);
        break;
    }

    case PPC_OP_ADDC:
    case PPC_OP_ADDCO: {
        u32 a = cpu->gpr[inst->rA];
        u32 b = cpu->gpr[inst->rB];
        u64 wide = (u64)a + (u64)b;
        u32 res = (u32)wide;
        cpu->gpr[inst->rD] = res;
        set_ca_from_u64(cpu, wide);
        if (inst->oe) ppc_set_xer_ov(cpu, ppc_add_overflowed(a, b, res));
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rD);
        break;
    }

    case PPC_OP_ADDE:
    case PPC_OP_ADDEO: {
        u32 carry = (cpu->xer & XER_CA) ? 1u : 0u;
        u32 a = cpu->gpr[inst->rA];
        u32 b = cpu->gpr[inst->rB];
        u64 wide = (u64)a + (u64)b + carry;
        u32 res = (u32)wide;
        cpu->gpr[inst->rD] = res;
        set_ca_from_u64(cpu, wide);
        if (inst->oe) ppc_set_xer_ov(cpu, ppc_add_overflowed(a, b, res));
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rD);
        break;
    }

    case PPC_OP_ADDME:
    case PPC_OP_ADDMEO: {
        u32 input = cpu->gpr[inst->rA];
        bool carry = (cpu->xer & XER_CA) != 0;
        u64 res = (u64)input + 0xFFFFFFFFull + (carry ? 1u : 0u);
        cpu->gpr[inst->rD] = (u32)res;
        set_ca_from_u64(cpu, res);
        if (inst->oe) ppc_set_xer_ov(cpu, ppc_add_overflowed(input, 0xFFFFFFFFu, (u32)res));
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rD);
        break;
    }

    case PPC_OP_ADDZE:
    case PPC_OP_ADDZEO: {
        u32 a = cpu->gpr[inst->rA];
        u64 wide = (u64)a + ((cpu->xer & XER_CA) ? 1u : 0u);
        u32 res = (u32)wide;
        cpu->gpr[inst->rD] = res;
        set_ca_from_u64(cpu, wide);
        if (inst->oe) ppc_set_xer_ov(cpu, ppc_add_overflowed(a, 0u, res));
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rD);
        break;
    }

    case PPC_OP_SUBF:
    case PPC_OP_SUBFO: {
        u32 a = ~cpu->gpr[inst->rA];
        u32 b = cpu->gpr[inst->rB];
        u32 res = a + b + 1u;
        cpu->gpr[inst->rD] = res;
        if (inst->oe) ppc_set_xer_ov(cpu, ppc_add_overflowed(a, b, res));
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rD);
        break;
    }

    case PPC_OP_SUBFC:
    case PPC_OP_SUBFCO: {
        u32 a = ~cpu->gpr[inst->rA];
        u32 b = cpu->gpr[inst->rB];
        u64 wide = (u64)b + (u64)a + 1u;
        u32 res = (u32)wide;
        cpu->gpr[inst->rD] = res;
        set_ca_from_u64(cpu, wide);
        if (inst->oe) ppc_set_xer_ov(cpu, ppc_add_overflowed(a, b, res));
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rD);
        break;
    }

    case PPC_OP_SUBFE:
    case PPC_OP_SUBFEO: {
        u32 a = ~cpu->gpr[inst->rA];
        u32 b = cpu->gpr[inst->rB];
        u32 carry = (cpu->xer & XER_CA) ? 1u : 0u;
        u64 wide = (u64)a + (u64)b + carry;
        u32 res = (u32)wide;
        cpu->gpr[inst->rD] = res;
        set_ca_from_u64(cpu, wide);
        if (inst->oe) ppc_set_xer_ov(cpu, ppc_add_overflowed(a, b, res));
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rD);
        break;
    }

    case PPC_OP_SUBFME:
    case PPC_OP_SUBFMEO: {
        u32 input = ~cpu->gpr[inst->rA];
        bool carry = (cpu->xer & XER_CA) != 0;
        u64 res = (u64)input + 0xFFFFFFFFull + (carry ? 1u : 0u);
        cpu->gpr[inst->rD] = (u32)res;
        set_ca_from_u64(cpu, res);
        if (inst->oe) ppc_set_xer_ov(cpu, ppc_add_overflowed(input, 0xFFFFFFFFu, (u32)res));
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rD);
        break;
    }

    case PPC_OP_SUBFZE:
    case PPC_OP_SUBFZEO: {
        u32 a = ~cpu->gpr[inst->rA];
        u64 wide = (u64)a + ((cpu->xer & XER_CA) ? 1u : 0u);
        u32 res = (u32)wide;
        cpu->gpr[inst->rD] = res;
        set_ca_from_u64(cpu, wide);
        if (inst->oe) ppc_set_xer_ov(cpu, ppc_add_overflowed(a, 0u, res));
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rD);
        break;
    }

    case PPC_OP_NEG:
    case PPC_OP_NEGO: {
        u32 a = cpu->gpr[inst->rA];
        cpu->gpr[inst->rD] = (~a) + 1u;
        if (inst->oe) ppc_set_xer_ov(cpu, a == 0x80000000u);
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rD);
        break;
    }

    case PPC_OP_MULLW:
    case PPC_OP_MULLWO: {
        s64 product = (s64)(s32)cpu->gpr[inst->rA] *
                      (s64)(s32)cpu->gpr[inst->rB];
        cpu->gpr[inst->rD] = (u32)product;
        if (inst->oe) ppc_set_xer_ov(cpu, product < -0x80000000ll || product > 0x7fffffffll);
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rD);
        break;
    }

    case PPC_OP_MULHW: {
        s64 product = (s64)(s32)cpu->gpr[inst->rA] *
                      (s64)(s32)cpu->gpr[inst->rB];
        cpu->gpr[inst->rD] = (u32)(product >> 32);
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rD);
        break;
    }

    case PPC_OP_MULHWU: {
        u64 product = (u64)cpu->gpr[inst->rA] * (u64)cpu->gpr[inst->rB];
        cpu->gpr[inst->rD] = (u32)(product >> 32);
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rD);
        break;
    }

    case PPC_OP_DIVW:
    case PPC_OP_DIVWO: {
        s32 dividend = (s32)cpu->gpr[inst->rA];
        s32 divisor = (s32)cpu->gpr[inst->rB];
        bool overflow = divisor == 0 || ((u32)dividend == 0x80000000u && divisor == -1);
        cpu->gpr[inst->rD] = overflow
            ? ((dividend < 0) ? 0xFFFFFFFFu : 0u)
            : (u32)(dividend / divisor);
        if (inst->oe) ppc_set_xer_ov(cpu, overflow);
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rD);
        break;
    }

    case PPC_OP_DIVWU:
    case PPC_OP_DIVWUO:
        cpu->gpr[inst->rD] = cpu->gpr[inst->rB] == 0
            ? 0u
            : cpu->gpr[inst->rA] / cpu->gpr[inst->rB];
        if (inst->oe) ppc_set_xer_ov(cpu, cpu->gpr[inst->rB] == 0);
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rD);
        break;

    case PPC_OP_AND:
        cpu->gpr[inst->rA] = cpu->gpr[inst->rS] & cpu->gpr[inst->rB];
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rA);
        break;

    case PPC_OP_ANDC:
        cpu->gpr[inst->rA] = cpu->gpr[inst->rS] & ~cpu->gpr[inst->rB];
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rA);
        break;

    case PPC_OP_OR:
        cpu->gpr[inst->rA] = cpu->gpr[inst->rS] | cpu->gpr[inst->rB];
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rA);
        break;

    case PPC_OP_ORC:
        cpu->gpr[inst->rA] = cpu->gpr[inst->rS] | ~cpu->gpr[inst->rB];
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rA);
        break;

    case PPC_OP_XOR:
        cpu->gpr[inst->rA] = cpu->gpr[inst->rS] ^ cpu->gpr[inst->rB];
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rA);
        break;

    case PPC_OP_NAND:
        cpu->gpr[inst->rA] = ~(cpu->gpr[inst->rS] & cpu->gpr[inst->rB]);
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rA);
        break;

    case PPC_OP_NOR:
        cpu->gpr[inst->rA] = ~(cpu->gpr[inst->rS] | cpu->gpr[inst->rB]);
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rA);
        break;

    case PPC_OP_EQV:
        cpu->gpr[inst->rA] = ~(cpu->gpr[inst->rS] ^ cpu->gpr[inst->rB]);
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rA);
        break;

    case PPC_OP_CNTLZW: {
        u32 n = 0;
        while (n < 32 && ((cpu->gpr[inst->rS] & (0x80000000u >> n)) == 0))
            n++;
        cpu->gpr[inst->rA] = n;
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rA);
        break;
    }

    case PPC_OP_EXTSB:
        cpu->gpr[inst->rA] = (u32)(s32)(s8)cpu->gpr[inst->rS];
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rA);
        break;

    case PPC_OP_EXTSH:
        cpu->gpr[inst->rA] = (u32)(s32)(s16)cpu->gpr[inst->rS];
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rA);
        break;

    case PPC_OP_SLW: {
        u32 sh = cpu->gpr[inst->rB] & 0x3Fu;
        cpu->gpr[inst->rA] = sh > 31 ? 0u : (cpu->gpr[inst->rS] << sh);
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rA);
        break;
    }

    case PPC_OP_SRW: {
        u32 sh = cpu->gpr[inst->rB] & 0x3Fu;
        cpu->gpr[inst->rA] = sh > 31 ? 0u : (cpu->gpr[inst->rS] >> sh);
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rA);
        break;
    }

    case PPC_OP_SRAW:
    case PPC_OP_SRAWI: {
        u32 sh = (inst->op == PPC_OP_SRAWI) ? inst->sh : (cpu->gpr[inst->rB] & 0x3Fu);
        u32 value = cpu->gpr[inst->rS];
        cpu->gpr[inst->rA] = arith_shift_right(value, sh);
        update_sraw_ca(cpu, value, sh);
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rA);
        break;
    }

    case PPC_OP_RLWINM:
        cpu->gpr[inst->rA] = rotl32(cpu->gpr[inst->rS], inst->sh) &
                             mask32(inst->mb, inst->me);
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rA);
        break;

    case PPC_OP_RLWNM:
        cpu->gpr[inst->rA] = rotl32(cpu->gpr[inst->rS], cpu->gpr[inst->rB]) &
                             mask32(inst->mb, inst->me);
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rA);
        break;

    case PPC_OP_RLWIMI: {
        u32 mask = mask32(inst->mb, inst->me);
        u32 rot = rotl32(cpu->gpr[inst->rS], inst->sh);
        cpu->gpr[inst->rA] = (cpu->gpr[inst->rA] & ~mask) | (rot & mask);
        if (inst->rc) set_cr0_from_gpr(cpu, inst->rA);
        break;
    }

    case PPC_OP_FADDS:
        cpu->fpr[inst->rD] = (f64)(f32)(cpu->fpr[inst->rA] + cpu->fpr[inst->rB]);
        break;

    case PPC_OP_FSUBS:
        cpu->fpr[inst->rD] = (f64)(f32)(cpu->fpr[inst->rA] - cpu->fpr[inst->rB]);
        break;

    case PPC_OP_FMULS:
        cpu->fpr[inst->rD] = (f64)(f32)(cpu->fpr[inst->rA] * cpu->fpr[inst->rC]);
        break;

    case PPC_OP_FDIVS:
        cpu->fpr[inst->rD] = (f64)(f32)(cpu->fpr[inst->rA] / cpu->fpr[inst->rB]);
        break;

    case PPC_OP_FRES:
        { f64 result; if (ppc_fres(cpu, cpu->fpr[inst->rB], &result)) cpu->fpr[inst->rD] = cpu->ps1[inst->rD] = result; }
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;

    case PPC_OP_FMADDS:
    case PPC_OP_FMSUBS:
    case PPC_OP_FNMADDS:
    case PPC_OP_FNMSUBS: {
        bool sub = inst->op == PPC_OP_FMSUBS || inst->op == PPC_OP_FNMSUBS;
        bool neg = inst->op == PPC_OP_FNMADDS || inst->op == PPC_OP_FNMSUBS;
        f64 result;
        if (ppc_fma(cpu, cpu->fpr[inst->rA], cpu->fpr[inst->rC],
                    cpu->fpr[inst->rB], true, sub, neg, &result))
            cpu->fpr[inst->rD] = cpu->ps1[inst->rD] = result;
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;
    }

    case PPC_OP_FADD:
        cpu->fpr[inst->rD] = cpu->fpr[inst->rA] + cpu->fpr[inst->rB];
        break;

    case PPC_OP_FSUB:
        cpu->fpr[inst->rD] = cpu->fpr[inst->rA] - cpu->fpr[inst->rB];
        break;

    case PPC_OP_FMUL:
        cpu->fpr[inst->rD] = cpu->fpr[inst->rA] * cpu->fpr[inst->rC];
        break;

    case PPC_OP_FDIV:
        cpu->fpr[inst->rD] = cpu->fpr[inst->rA] / cpu->fpr[inst->rB];
        break;

    case PPC_OP_FRSQRTE:
        { f64 result; if (ppc_frsqrte(cpu, cpu->fpr[inst->rB], &result)) cpu->fpr[inst->rD] = result; }
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;

    case PPC_OP_FMADD:
    case PPC_OP_FMSUB:
    case PPC_OP_FNMADD:
    case PPC_OP_FNMSUB: {
        bool sub = inst->op == PPC_OP_FMSUB || inst->op == PPC_OP_FNMSUB;
        bool neg = inst->op == PPC_OP_FNMADD || inst->op == PPC_OP_FNMSUB;
        f64 result;
        if (ppc_fma(cpu, cpu->fpr[inst->rA], cpu->fpr[inst->rC],
                    cpu->fpr[inst->rB], false, sub, neg, &result))
            cpu->fpr[inst->rD] = result;
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;
    }

    case PPC_OP_FCTIW:
    case PPC_OP_FCTIWZ:
        { u64 result; if (ppc_fctiw(cpu, cpu->fpr[inst->rB],
                                   inst->op == PPC_OP_FCTIWZ, &result))
              cpu->fpr[inst->rD] = f64_from_bits(result); }
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;

    case PPC_OP_FMR:
        cpu->fpr[inst->rD] = cpu->fpr[inst->rB];
        break;

    case PPC_OP_FNEG:
        cpu->fpr[inst->rD] = f64_from_bits(f64_to_bits(cpu->fpr[inst->rB]) ^ 0x8000000000000000ull);
        break;

    case PPC_OP_FABS:
        cpu->fpr[inst->rD] = f64_from_bits(f64_to_bits(cpu->fpr[inst->rB]) & 0x7FFFFFFFFFFFFFFFull);
        break;

    case PPC_OP_FNABS:
        cpu->fpr[inst->rD] = f64_from_bits(f64_to_bits(cpu->fpr[inst->rB]) | 0x8000000000000000ull);
        break;

    case PPC_OP_FRSP:
        cpu->fpr[inst->rD] = (f64)(f32)cpu->fpr[inst->rB];
        break;

    case PPC_OP_FSEL:
        cpu->fpr[inst->rD] = (cpu->fpr[inst->rA] >= 0.0) ?
            cpu->fpr[inst->rC] : cpu->fpr[inst->rB];
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;

    case PPC_OP_MTFSB0:
    case PPC_OP_MTFSB1: {
        u32 mask = 0x80000000u >> inst->rD;
        if (inst->op == PPC_OP_MTFSB0) {
            if (inst->rD != 1 && inst->rD != 2)
                cpu->fpscr &= ~mask;
        } else {
            if (inst->rD != 1 && inst->rD != 2)
                cpu->fpscr |= mask;
        }
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;
    }

    case PPC_OP_MFFS:
        cpu->fpr[inst->rD] = f64_from_bits(0xFFF8000000000000ull | cpu->fpscr);
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;

    case PPC_OP_MCRFS: {
        u32 src_shift = 4u * (7u - inst->crfS);
        u32 field = (cpu->fpscr >> src_shift) & 0xFu;
        cpu->fpscr &= ~((0xFu << src_shift) & 0x83F80700u);
        ppc_fpscr_updated(cpu);
        set_cr_field(cpu, inst->crfD, field);
        break;
    }

    case PPC_OP_MTFSFI: {
        u32 shift = 4u * (7u - inst->crfD);
        cpu->fpscr = (cpu->fpscr & ~(0xFu << shift)) | ((u32)inst->imm << shift);
        ppc_fpscr_updated(cpu);
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;
    }

    case PPC_OP_MTFSF: {
        u32 mask = 0;
        for (u32 i = 0; i < 8; i++) if (inst->fm & (1u << i)) mask |= 0xFu << (i * 4);
        u32 source = (u32)f64_to_bits(cpu->fpr[inst->rB]);
        cpu->fpscr = (cpu->fpscr & ~mask) | (source & mask);
        ppc_fpscr_updated(cpu);
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;
    }

    case PPC_OP_PS_ADD:
        cpu->fpr[inst->rD] = ps_round((f32)cpu->fpr[inst->rA] + (f32)cpu->fpr[inst->rB]);
        cpu->ps1[inst->rD] = ps_round((f32)cpu->ps1[inst->rA] + (f32)cpu->ps1[inst->rB]);
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;

    case PPC_OP_PS_SUB:
        cpu->fpr[inst->rD] = ps_round((f32)cpu->fpr[inst->rA] - (f32)cpu->fpr[inst->rB]);
        cpu->ps1[inst->rD] = ps_round((f32)cpu->ps1[inst->rA] - (f32)cpu->ps1[inst->rB]);
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;

    case PPC_OP_PS_MUL:
        cpu->fpr[inst->rD] = ps_round((f32)cpu->fpr[inst->rA] * (f32)cpu->fpr[inst->rC]);
        cpu->ps1[inst->rD] = ps_round((f32)cpu->ps1[inst->rA] * (f32)cpu->ps1[inst->rC]);
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;

    case PPC_OP_PS_DIV:
        cpu->fpr[inst->rD] = ps_round((f32)cpu->fpr[inst->rA] / (f32)cpu->fpr[inst->rB]);
        cpu->ps1[inst->rD] = ps_round((f32)cpu->ps1[inst->rA] / (f32)cpu->ps1[inst->rB]);
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;

    case PPC_OP_PS_RES:
        { f64 a, b; ppc_ps_res(cpu, cpu->fpr[inst->rB], cpu->ps1[inst->rB], &a, &b);
          cpu->fpr[inst->rD] = ps_round(a); cpu->ps1[inst->rD] = ps_round(b); }
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;

    case PPC_OP_PS_RSQRTE:
        { f64 a, b; ppc_ps_rsqrte(cpu, cpu->fpr[inst->rB], cpu->ps1[inst->rB], &a, &b);
          cpu->fpr[inst->rD] = ps_round(a); cpu->ps1[inst->rD] = ps_round(b); }
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;

    case PPC_OP_PS_MADD:
    case PPC_OP_PS_MSUB:
    case PPC_OP_PS_NMADD:
    case PPC_OP_PS_NMSUB: {
        f32 ps0 = (f32)cpu->fpr[inst->rA] * (f32)cpu->fpr[inst->rC];
        f32 ps1 = (f32)cpu->ps1[inst->rA] * (f32)cpu->ps1[inst->rC];

        if (inst->op == PPC_OP_PS_MADD || inst->op == PPC_OP_PS_NMADD) {
            ps0 += (f32)cpu->fpr[inst->rB];
            ps1 += (f32)cpu->ps1[inst->rB];
        } else {
            ps0 -= (f32)cpu->fpr[inst->rB];
            ps1 -= (f32)cpu->ps1[inst->rB];
        }
        if (inst->op == PPC_OP_PS_NMADD || inst->op == PPC_OP_PS_NMSUB) {
            ps0 = -ps0;
            ps1 = -ps1;
        }

        cpu->fpr[inst->rD] = ps_round(ps0);
        cpu->ps1[inst->rD] = ps_round(ps1);
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;
    }

    case PPC_OP_PS_NEG:
        cpu->fpr[inst->rD] = ps_from_bits(ps_to_bits(cpu->fpr[inst->rB]) ^ 0x80000000u);
        cpu->ps1[inst->rD] = ps_from_bits(ps_to_bits(cpu->ps1[inst->rB]) ^ 0x80000000u);
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;

    case PPC_OP_PS_ABS:
        cpu->fpr[inst->rD] = ps_from_bits(ps_to_bits(cpu->fpr[inst->rB]) & 0x7FFFFFFFu);
        cpu->ps1[inst->rD] = ps_from_bits(ps_to_bits(cpu->ps1[inst->rB]) & 0x7FFFFFFFu);
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;

    case PPC_OP_PS_NABS:
        cpu->fpr[inst->rD] = ps_from_bits(ps_to_bits(cpu->fpr[inst->rB]) | 0x80000000u);
        cpu->ps1[inst->rD] = ps_from_bits(ps_to_bits(cpu->ps1[inst->rB]) | 0x80000000u);
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;

    case PPC_OP_PS_MR:
        cpu->fpr[inst->rD] = cpu->fpr[inst->rB];
        cpu->ps1[inst->rD] = cpu->ps1[inst->rB];
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;

    case PPC_OP_PS_SUM0:
        cpu->fpr[inst->rD] = ps_round((f32)cpu->fpr[inst->rA] + (f32)cpu->ps1[inst->rB]);
        cpu->ps1[inst->rD] = ps_round(cpu->ps1[inst->rC]);
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;

    case PPC_OP_PS_SUM1:
        cpu->fpr[inst->rD] = ps_round(cpu->fpr[inst->rC]);
        cpu->ps1[inst->rD] = ps_round((f32)cpu->fpr[inst->rA] + (f32)cpu->ps1[inst->rB]);
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;

    case PPC_OP_PS_MULS0:
        cpu->fpr[inst->rD] = ps_round((f32)cpu->fpr[inst->rA] * (f32)cpu->fpr[inst->rC]);
        cpu->ps1[inst->rD] = ps_round((f32)cpu->ps1[inst->rA] * (f32)cpu->fpr[inst->rC]);
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;

    case PPC_OP_PS_MULS1:
        cpu->fpr[inst->rD] = ps_round((f32)cpu->fpr[inst->rA] * (f32)cpu->ps1[inst->rC]);
        cpu->ps1[inst->rD] = ps_round((f32)cpu->ps1[inst->rA] * (f32)cpu->ps1[inst->rC]);
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;

    case PPC_OP_PS_MADDS0:
        cpu->fpr[inst->rD] = ps_round((f32)cpu->fpr[inst->rA] * (f32)cpu->fpr[inst->rC] + (f32)cpu->fpr[inst->rB]);
        cpu->ps1[inst->rD] = ps_round((f32)cpu->ps1[inst->rA] * (f32)cpu->fpr[inst->rC] + (f32)cpu->ps1[inst->rB]);
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;

    case PPC_OP_PS_MADDS1:
        cpu->fpr[inst->rD] = ps_round((f32)cpu->fpr[inst->rA] * (f32)cpu->ps1[inst->rC] + (f32)cpu->fpr[inst->rB]);
        cpu->ps1[inst->rD] = ps_round((f32)cpu->ps1[inst->rA] * (f32)cpu->ps1[inst->rC] + (f32)cpu->ps1[inst->rB]);
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;

    case PPC_OP_PS_MERGE00:
        cpu->fpr[inst->rD] = ps_round(cpu->fpr[inst->rA]);
        cpu->ps1[inst->rD] = ps_round(cpu->fpr[inst->rB]);
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;

    case PPC_OP_PS_MERGE01:
        cpu->fpr[inst->rD] = ps_round(cpu->fpr[inst->rA]);
        cpu->ps1[inst->rD] = ps_round(cpu->ps1[inst->rB]);
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;

    case PPC_OP_PS_MERGE10:
        cpu->fpr[inst->rD] = ps_round(cpu->ps1[inst->rA]);
        cpu->ps1[inst->rD] = ps_round(cpu->fpr[inst->rB]);
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;

    case PPC_OP_PS_MERGE11:
        cpu->fpr[inst->rD] = ps_round(cpu->ps1[inst->rA]);
        cpu->ps1[inst->rD] = ps_round(cpu->ps1[inst->rB]);
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;

    case PPC_OP_PS_CMPU0:
    case PPC_OP_PS_CMPO0:
        compare_f32_values(cpu, inst->crfD, (f32)cpu->fpr[inst->rA], (f32)cpu->fpr[inst->rB]);
        break;

    case PPC_OP_PS_CMPU1:
    case PPC_OP_PS_CMPO1:
        compare_f32_values(cpu, inst->crfD, (f32)cpu->ps1[inst->rA], (f32)cpu->ps1[inst->rB]);
        break;

    case PPC_OP_PS_SEL:
        cpu->fpr[inst->rD] = ((f32)cpu->fpr[inst->rA] >= 0.0f) ?
            cpu->fpr[inst->rC] : cpu->fpr[inst->rB];
        cpu->ps1[inst->rD] = ((f32)cpu->ps1[inst->rA] >= 0.0f) ?
            cpu->ps1[inst->rC] : cpu->ps1[inst->rB];
        if (inst->rc) set_cr1_from_fpscr(cpu);
        break;

    case PPC_OP_FCMPU:
    case PPC_OP_FCMPO: {
        f64 a = cpu->fpr[inst->rA];
        f64 b = cpu->fpr[inst->rB];
        u32 bits;
        if (a < b) bits = 0x8u;
        else if (a > b) bits = 0x4u;
        else if (a == b) bits = 0x2u;
        else bits = 0x1u;
        set_cr_field(cpu, inst->crfD, bits);
        break;
    }

    case PPC_OP_LWZ:
    case PPC_OP_LWZU: {
        bool update = inst->op == PPC_OP_LWZU;
        u32 ea = dform_ea(cpu, inst, update);
        cpu->gpr[inst->rD] = mem_read32(cpu, ea);
        if (update) cpu->gpr[inst->rA] = ea;
        break;
    }

    case PPC_OP_LBZ:
    case PPC_OP_LBZU: {
        bool update = inst->op == PPC_OP_LBZU;
        u32 ea = dform_ea(cpu, inst, update);
        cpu->gpr[inst->rD] = mem_read8(cpu, ea);
        if (update) cpu->gpr[inst->rA] = ea;
        break;
    }

    case PPC_OP_LHZ:
    case PPC_OP_LHZU: {
        bool update = inst->op == PPC_OP_LHZU;
        u32 ea = dform_ea(cpu, inst, update);
        cpu->gpr[inst->rD] = mem_read16(cpu, ea);
        if (update) cpu->gpr[inst->rA] = ea;
        break;
    }

    case PPC_OP_LHA:
    case PPC_OP_LHAU: {
        bool update = inst->op == PPC_OP_LHAU;
        u32 ea = dform_ea(cpu, inst, update);
        cpu->gpr[inst->rD] = (u32)(s32)(s16)mem_read16(cpu, ea);
        if (update) cpu->gpr[inst->rA] = ea;
        break;
    }

    case PPC_OP_LWZX:
    case PPC_OP_LWZUX: {
        bool update = inst->op == PPC_OP_LWZUX;
        u32 ea = xform_ea(cpu, inst, update);
        cpu->gpr[inst->rD] = mem_read32(cpu, ea);
        if (update) cpu->gpr[inst->rA] = ea;
        break;
    }

    case PPC_OP_LBZX:
    case PPC_OP_LBZUX: {
        bool update = inst->op == PPC_OP_LBZUX;
        u32 ea = xform_ea(cpu, inst, update);
        cpu->gpr[inst->rD] = mem_read8(cpu, ea);
        if (update) cpu->gpr[inst->rA] = ea;
        break;
    }

    case PPC_OP_LHZX:
    case PPC_OP_LHZUX: {
        bool update = inst->op == PPC_OP_LHZUX;
        u32 ea = xform_ea(cpu, inst, update);
        cpu->gpr[inst->rD] = mem_read16(cpu, ea);
        if (update) cpu->gpr[inst->rA] = ea;
        break;
    }

    case PPC_OP_LHAX:
    case PPC_OP_LHAUX: {
        bool update = inst->op == PPC_OP_LHAUX;
        u32 ea = xform_ea(cpu, inst, update);
        cpu->gpr[inst->rD] = (u32)(s32)(s16)mem_read16(cpu, ea);
        if (update) cpu->gpr[inst->rA] = ea;
        break;
    }

    case PPC_OP_LWBRX: {
        u32 ea = xform_ea(cpu, inst, false);
        cpu->gpr[inst->rD] = bswap32(mem_read32(cpu, ea));
        break;
    }

    case PPC_OP_LHBRX: {
        u32 ea = xform_ea(cpu, inst, false);
        cpu->gpr[inst->rD] = bswap16(mem_read16(cpu, ea));
        break;
    }

    case PPC_OP_LFS:
    case PPC_OP_LFSU: {
        bool update = inst->op == PPC_OP_LFSU;
        u32 ea = dform_ea(cpu, inst, update);
        f64 value = (f64)f32_from_bits(mem_read32(cpu, ea));
        cpu->fpr[inst->rD] = value;
        cpu->ps1[inst->rD] = value;
        if (update) cpu->gpr[inst->rA] = ea;
        break;
    }

    case PPC_OP_LFD:
    case PPC_OP_LFDU: {
        bool update = inst->op == PPC_OP_LFDU;
        u32 ea = dform_ea(cpu, inst, update);
        cpu->fpr[inst->rD] = f64_from_bits(mem_read64(cpu, ea));
        if (update) cpu->gpr[inst->rA] = ea;
        break;
    }

    case PPC_OP_LFSX:
    case PPC_OP_LFSUX: {
        bool update = inst->op == PPC_OP_LFSUX;
        u32 ea = xform_ea(cpu, inst, update);
        f64 value = (f64)f32_from_bits(mem_read32(cpu, ea));
        cpu->fpr[inst->rD] = value;
        cpu->ps1[inst->rD] = value;
        if (update) cpu->gpr[inst->rA] = ea;
        break;
    }

    case PPC_OP_LFDX:
    case PPC_OP_LFDUX: {
        bool update = inst->op == PPC_OP_LFDUX;
        u32 ea = xform_ea(cpu, inst, update);
        cpu->fpr[inst->rD] = f64_from_bits(mem_read64(cpu, ea));
        if (update) cpu->gpr[inst->rA] = ea;
        break;
    }

    case PPC_OP_PSQ_L:
    case PPC_OP_PSQ_LU: {
        bool update = inst->op == PPC_OP_PSQ_LU;
        u32 ea = dform_ea(cpu, inst, update);
        ppc_psq_load(cpu, inst->rD, ea, inst->w, inst->i, false, inst->address);
        if (cpu->exception) break;
        if (update) cpu->gpr[inst->rA] = ea;
        break;
    }

    case PPC_OP_PSQ_LX:
    case PPC_OP_PSQ_LUX: {
        bool update = inst->op == PPC_OP_PSQ_LUX;
        u32 ea = xform_ea(cpu, inst, update);
        ppc_psq_load(cpu, inst->rD, ea, inst->w, inst->i, true, inst->address);
        if (cpu->exception) break;
        if (update) cpu->gpr[inst->rA] = ea;
        break;
    }

    case PPC_OP_STW:
    case PPC_OP_STWU: {
        bool update = inst->op == PPC_OP_STWU;
        u32 ea = dform_ea(cpu, inst, update);
        mem_write32(cpu, ea, cpu->gpr[inst->rS]);
        if (update) cpu->gpr[inst->rA] = ea;
        break;
    }

    case PPC_OP_STB:
    case PPC_OP_STBU: {
        bool update = inst->op == PPC_OP_STBU;
        u32 ea = dform_ea(cpu, inst, update);
        mem_write8(cpu, ea, (u8)cpu->gpr[inst->rS]);
        if (update) cpu->gpr[inst->rA] = ea;
        break;
    }

    case PPC_OP_STH:
    case PPC_OP_STHU: {
        bool update = inst->op == PPC_OP_STHU;
        u32 ea = dform_ea(cpu, inst, update);
        mem_write16(cpu, ea, (u16)cpu->gpr[inst->rS]);
        if (update) cpu->gpr[inst->rA] = ea;
        break;
    }

    case PPC_OP_STWX:
    case PPC_OP_STWUX: {
        bool update = inst->op == PPC_OP_STWUX;
        u32 ea = xform_ea(cpu, inst, update);
        mem_write32(cpu, ea, cpu->gpr[inst->rS]);
        if (update) cpu->gpr[inst->rA] = ea;
        break;
    }

    case PPC_OP_STBX:
    case PPC_OP_STBUX: {
        bool update = inst->op == PPC_OP_STBUX;
        u32 ea = xform_ea(cpu, inst, update);
        mem_write8(cpu, ea, (u8)cpu->gpr[inst->rS]);
        if (update) cpu->gpr[inst->rA] = ea;
        break;
    }

    case PPC_OP_STHX:
    case PPC_OP_STHUX: {
        bool update = inst->op == PPC_OP_STHUX;
        u32 ea = xform_ea(cpu, inst, update);
        mem_write16(cpu, ea, (u16)cpu->gpr[inst->rS]);
        if (update) cpu->gpr[inst->rA] = ea;
        break;
    }

    case PPC_OP_STWBRX: {
        u32 ea = xform_ea(cpu, inst, false);
        mem_write32(cpu, ea, bswap32(cpu->gpr[inst->rS]));
        break;
    }

    case PPC_OP_STHBRX: {
        u32 ea = xform_ea(cpu, inst, false);
        mem_write16(cpu, ea, bswap16((u16)cpu->gpr[inst->rS]));
        break;
    }

    case PPC_OP_STFS:
    case PPC_OP_STFSU: {
        bool update = inst->op == PPC_OP_STFSU;
        u32 ea = dform_ea(cpu, inst, update);
        mem_write32(cpu, ea, f32_to_bits((f32)cpu->fpr[inst->rS]));
        if (update) cpu->gpr[inst->rA] = ea;
        break;
    }

    case PPC_OP_STFD:
    case PPC_OP_STFDU: {
        bool update = inst->op == PPC_OP_STFDU;
        u32 ea = dform_ea(cpu, inst, update);
        mem_write64(cpu, ea, f64_to_bits(cpu->fpr[inst->rS]));
        if (update) cpu->gpr[inst->rA] = ea;
        break;
    }

    case PPC_OP_STFSX:
    case PPC_OP_STFSUX: {
        bool update = inst->op == PPC_OP_STFSUX;
        u32 ea = xform_ea(cpu, inst, update);
        mem_write32(cpu, ea, f32_to_bits((f32)cpu->fpr[inst->rS]));
        if (update) cpu->gpr[inst->rA] = ea;
        break;
    }

    case PPC_OP_STFDX:
    case PPC_OP_STFDUX: {
        bool update = inst->op == PPC_OP_STFDUX;
        u32 ea = xform_ea(cpu, inst, update);
        mem_write64(cpu, ea, f64_to_bits(cpu->fpr[inst->rS]));
        if (update) cpu->gpr[inst->rA] = ea;
        break;
    }

    case PPC_OP_PSQ_ST:
    case PPC_OP_PSQ_STU: {
        bool update = inst->op == PPC_OP_PSQ_STU;
        u32 ea = dform_ea(cpu, inst, update);
        ppc_psq_store(cpu, inst->rS, ea, inst->w, inst->i, false, inst->address);
        if (cpu->exception) break;
        if (update) cpu->gpr[inst->rA] = ea;
        break;
    }

    case PPC_OP_PSQ_STX:
    case PPC_OP_PSQ_STUX: {
        bool update = inst->op == PPC_OP_PSQ_STUX;
        u32 ea = xform_ea(cpu, inst, update);
        ppc_psq_store(cpu, inst->rS, ea, inst->w, inst->i, true, inst->address);
        if (cpu->exception) break;
        if (update) cpu->gpr[inst->rA] = ea;
        break;
    }

    case PPC_OP_LSWI:
    case PPC_OP_LSWX: {
        u32 ea = (inst->rA ? cpu->gpr[inst->rA] : 0u) +
                 (inst->op == PPC_OP_LSWX ? cpu->gpr[inst->rB] : 0u);
        u32 count = inst->op == PPC_OP_LSWI ? (inst->nb ? inst->nb : 32u) : (cpu->xer & 0x7Fu);
        if (inst->op == PPC_OP_LSWX) {
            u32 reg_count = (count + 3u) / 4u;
            if (reg_in_wrapped_range(inst->rD, reg_count, inst->rA) ||
                reg_in_wrapped_range(inst->rD, reg_count, inst->rB)) {
                ppc_program_exception(cpu, PPC_PROGRAM_ILLEGAL, inst->address);
                break;
            }
        }
        for (u32 n = 0; n < count; n++) {
            u32 reg = (inst->rD + n / 4u) & 31u;
            if ((n & 3u) == 0) cpu->gpr[reg] = 0;
            cpu->gpr[reg] |= (u32)mem_read8(cpu, ea + n) << (24u - 8u * (n & 3u));
        }
        break;
    }

    case PPC_OP_STSWI:
    case PPC_OP_STSWX: {
        u32 ea = (inst->rA ? cpu->gpr[inst->rA] : 0u) +
                 (inst->op == PPC_OP_STSWX ? cpu->gpr[inst->rB] : 0u);
        u32 count = inst->op == PPC_OP_STSWI ? (inst->nb ? inst->nb : 32u) : (cpu->xer & 0x7Fu);
        for (u32 n = 0; n < count; n++) {
            u32 reg = (inst->rS + n / 4u) & 31u;
            mem_write8(cpu, ea + n, (u8)(cpu->gpr[reg] >> (24u - 8u * (n & 3u))));
        }
        break;
    }

    case PPC_OP_LWARX: {
        u32 ea = xform_ea(cpu, inst, false);
        cpu->gpr[inst->rD] = mem_read32(cpu, ea);
        cpu->reserve_addr = ea;
        cpu->reserve_valid = true;
        break;
    }

    case PPC_OP_STWCX: {
        u32 ea = xform_ea(cpu, inst, false);
        bool success = cpu->reserve_valid;
        cpu->reserve_valid = false;
        if (success) mem_write32(cpu, ea, cpu->gpr[inst->rS]);
        set_cr_field(cpu, 0, (success ? 2u : 0u) | ((cpu->xer & XER_SO) ? 1u : 0u));
        break;
    }

    case PPC_OP_STFIWX: {
        u32 ea = xform_ea(cpu, inst, false);
        mem_write32(cpu, ea, (u32)f64_to_bits(cpu->fpr[inst->rS]));
        break;
    }

    case PPC_OP_LMW: {
        u32 ea = dform_ea(cpu, inst, false);
        for (u32 r = inst->rD; r < 32; r++, ea += 4)
            cpu->gpr[r] = mem_read32(cpu, ea);
        break;
    }

    case PPC_OP_STMW: {
        u32 ea = dform_ea(cpu, inst, false);
        for (u32 r = inst->rS; r < 32; r++, ea += 4)
            mem_write32(cpu, ea, cpu->gpr[r]);
        break;
    }

    case PPC_OP_DCBZ: {
        u32 ea = xform_ea(cpu, inst, false) & ~31u;
        for (u32 i = 0; i < 32; i += 4)
            mem_write32(cpu, ea + i, 0);
        break;
    }

    case PPC_OP_DCBZ_L:
        ppc_dcbz_l(cpu, xform_ea(cpu, inst, false), inst->address);
        break;

    case PPC_OP_DCBST:
    case PPC_OP_DCBF:
    case PPC_OP_DCBI:
    case PPC_OP_ICBI:
        ppc_cache_control(cpu, inst->op == PPC_OP_DCBST ? PPC_CACHE_DCBST
                             : inst->op == PPC_OP_DCBF  ? PPC_CACHE_DCBF
                             : inst->op == PPC_OP_DCBI  ? PPC_CACHE_DCBI
                                                        : PPC_CACHE_ICBI,
                          xform_ea(cpu, inst, false), inst->address);
        break;

    case PPC_OP_DCBTST:
    case PPC_OP_DCBT:
        break;

    case PPC_OP_SYNC:
    case PPC_OP_EIEIO:
    case PPC_OP_ISYNC:
    case PPC_OP_TLBSYNC:
        break;

    case PPC_OP_TLBIE:
        ppc_tlbie(cpu, cpu->gpr[inst->rB], inst->address);
        break;

    case PPC_OP_ECIWX: {
        u32 value = ppc_eciwx(cpu, xform_ea(cpu, inst, false), inst->address);
        if (!cpu->exception)
            cpu->gpr[inst->rD] = value;
        break;
    }

    case PPC_OP_ECOWX:
        ppc_ecowx(cpu, xform_ea(cpu, inst, false), cpu->gpr[inst->rS], inst->address);
        break;

    case PPC_OP_B:
        if (inst->lk)
            cpu->lr = inst->address + 4;
        cpu->pc = inst->branch_target;
        break;

    case PPC_OP_BC:
        if (branch_condition(cpu, inst->bo, inst->bi)) {
            if (inst->lk)
                cpu->lr = inst->address + 4;
            cpu->pc = inst->branch_target;
        }
        break;

    case PPC_OP_BCLR:
        if (branch_condition(cpu, inst->bo, inst->bi)) {
            u32 target = cpu->lr & ~3u;
            if (inst->lk)
                cpu->lr = inst->address + 4;
            cpu->pc = target;
        }
        break;

    case PPC_OP_BCCTR:
        if (branch_condition(cpu, inst->bo, inst->bi)) {
            u32 target = cpu->ctr & ~3u;
            if (inst->lk)
                cpu->lr = inst->address + 4;
            cpu->pc = target;
        }
        break;

    case PPC_OP_SC:
        ppc_system_call_exception(cpu, inst->address);
        break;

    case PPC_OP_RFI:
        ppc_rfi(cpu, inst->address);
        break;

    case PPC_OP_TW:
        if (ppc_trap_condition(inst->to, cpu->gpr[inst->rA], cpu->gpr[inst->rB]))
            ppc_program_exception(cpu, PPC_PROGRAM_TRAP, inst->address);
        break;

    case PPC_OP_CRAND:
        set_cr_bit(cpu, inst->rD, cr_bit(cpu, inst->rA) & cr_bit(cpu, inst->rB));
        break;

    case PPC_OP_CRANDC:
        set_cr_bit(cpu, inst->rD, cr_bit(cpu, inst->rA) & !cr_bit(cpu, inst->rB));
        break;

    case PPC_OP_CREQV:
        set_cr_bit(cpu, inst->rD, !(cr_bit(cpu, inst->rA) ^ cr_bit(cpu, inst->rB)));
        break;

    case PPC_OP_CRNAND:
        set_cr_bit(cpu, inst->rD, !(cr_bit(cpu, inst->rA) & cr_bit(cpu, inst->rB)));
        break;

    case PPC_OP_CRNOR:
        set_cr_bit(cpu, inst->rD, !(cr_bit(cpu, inst->rA) | cr_bit(cpu, inst->rB)));
        break;

    case PPC_OP_CROR:
        set_cr_bit(cpu, inst->rD, cr_bit(cpu, inst->rA) | cr_bit(cpu, inst->rB));
        break;

    case PPC_OP_CRORC:
        set_cr_bit(cpu, inst->rD, cr_bit(cpu, inst->rA) | !cr_bit(cpu, inst->rB));
        break;

    case PPC_OP_CRXOR:
        set_cr_bit(cpu, inst->rD, cr_bit(cpu, inst->rA) ^ cr_bit(cpu, inst->rB));
        break;

    case PPC_OP_MCRF:
        set_cr_field(cpu, inst->crfD, get_cr_field(cpu, inst->crfS));
        break;

    case PPC_OP_MCRXR:
        set_cr_field(cpu, inst->crfD, cpu->xer >> 28);
        cpu->xer &= ~0xE0000000u;
        break;

    case PPC_OP_MFCR:
        cpu->gpr[inst->rD] = cpu->cr;
        break;

    case PPC_OP_MTCRF: {
        u32 mask = mtcrf_mask(inst->crm);
        cpu->cr = (cpu->cr & ~mask) | (cpu->gpr[inst->rS] & mask);
        break;
    }

    case PPC_OP_MFMSR:
        cpu->gpr[inst->rD] = cpu->msr;
        break;

    case PPC_OP_MTMSR:
        cpu->msr = cpu->gpr[inst->rS];
        break;

    case PPC_OP_MFSR:
        cpu->gpr[inst->rD] = cpu->sr[inst->sr];
        break;

    case PPC_OP_MFSRIN:
        cpu->gpr[inst->rD] = cpu->sr[(cpu->gpr[inst->rB] >> 28) & 0xFu];
        break;

    case PPC_OP_MTSR:
        cpu->sr[inst->sr] = cpu->gpr[inst->rS];
        break;

    case PPC_OP_MTSRIN:
        cpu->sr[(cpu->gpr[inst->rB] >> 28) & 0xFu] = cpu->gpr[inst->rS];
        break;

    case PPC_OP_MFTB:
        cpu->gpr[inst->rD] = ppc_mftb(cpu, inst->spr, inst->address);
        break;

    case PPC_OP_MFSPR:
        cpu->gpr[inst->rD] = ppc_mfspr(cpu, inst->spr, inst->address);
        break;

    case PPC_OP_MTSPR:
        ppc_mtspr(cpu, inst->spr, cpu->gpr[inst->rS], inst->address);
        break;

    default:
        ppc_fallback_instruction(cpu, inst->raw, inst->address);
        break;
    }
}

void ppc_interpret(CPUState* cpu, u32 raw, u32 address) {
    const PPCInst inst = ppc_decode(raw, address);
    if (ppc_op_uses_fpu(inst.op) && !ppc_fp_available(cpu, address))
        return;
    ppc_execute(cpu, &inst);
}

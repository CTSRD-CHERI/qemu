/*
 * RISC-V CPU helpers for qemu.
 *
 * Copyright (c) 2016-2017 Sagar Karandikar, sagark@eecs.berkeley.edu
 * Copyright (c) 2017-2018 SiFive, Inc.
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms and conditions of the GNU General Public License,
 * version 2 or later, as published by the Free Software Foundation.
 *
 * This program is distributed in the hope it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "cpu.h"
#include "pmu.h"
#include "exec/exec-all.h"
#include "exec/log_instr.h"
#include "instmap.h"
#include "tcg/tcg-op.h"
#include "trace.h"
#include "semihosting/common-semi.h"
#include "disas/disas.h"
#include "helper_utils.h"
#ifdef TARGET_CHERI
#include "cheri-helper-utils.h"
#endif
#include "cpu_bits.h"

#ifdef TARGET_CHERI
#define COPY_SPECIAL_REG(env, dst, cheri_dst, src, cheri_src)   \
    do {                                                        \
        (env)->cheri_dst = (env)->cheri_src;                    \
    } while (false)
#else
#define COPY_SPECIAL_REG(env, dst, cheri_dst, src, cheri_src)   \
    do {                                                        \
        (env)->dst = (env)->src;                                \
    } while (false)
#endif

int riscv_cpu_mmu_index(CPURISCVState *env, bool ifetch)
{
#ifdef CONFIG_USER_ONLY
    return 0;
#else
    return env->priv;
#endif
}

void riscv_cpu_get_tb_cpu_state(CPURISCVState *env, target_ulong *pc,
                           target_ulong *cs_base, target_ulong *pcc_base,
                           target_ulong *pcc_top, uint32_t *cheri_flags,
                           uint32_t *pflags)
{
    CPUState *cs = env_cpu(env);
    RISCVCPU *cpu = RISCV_CPU(cs);

    uint32_t flags = 0;
    *pc = env->xl == MXL_RV32 ? PC_ADDR(env) & UINT32_MAX : PC_ADDR(env);
#ifdef TARGET_CHERI
    cheri_cpu_get_tb_cpu_state(env, &env->pcc, &env->ddc, pcc_base, pcc_top,
                               cheri_flags);
#endif
    *cs_base = 0;

    if (riscv_has_ext(env, RVV) || cpu->cfg.ext_zve32f || cpu->cfg.ext_zve64f) {
        /*
         * If env->vl equals to VLMAX, we can use generic vector operation
         * expanders (GVEC) to accerlate the vector operations.
         * However, as LMUL could be a fractional number. The maximum
         * vector size can be operated might be less than 8 bytes,
         * which is not supported by GVEC. So we set vl_eq_vlmax flag to true
         * only when maxsz >= 8 bytes.
         */
        uint32_t vlmax = vext_get_vlmax(env_archcpu(env), env->vtype);
        uint32_t sew = FIELD_EX64(env->vtype, VTYPE, VSEW);
        uint32_t maxsz = vlmax << sew;
        bool vl_eq_vlmax = (env->vstart == 0) && (vlmax == env->vl) &&
                           (maxsz >= 8);
        flags = FIELD_DP32(flags, TB_FLAGS, VILL, env->vill);
        flags = FIELD_DP32(flags, TB_FLAGS, SEW, sew);
        flags = FIELD_DP32(flags, TB_FLAGS, LMUL,
                    FIELD_EX64(env->vtype, VTYPE, VLMUL));
        flags = FIELD_DP32(flags, TB_FLAGS, VL_EQ_VLMAX, vl_eq_vlmax);
        flags = FIELD_DP32(flags, TB_FLAGS, VTA,
                    FIELD_EX64(env->vtype, VTYPE, VTA));
        flags = FIELD_DP32(flags, TB_FLAGS, VMA,
                    FIELD_EX64(env->vtype, VTYPE, VMA));
    } else {
        flags = FIELD_DP32(flags, TB_FLAGS, VILL, 1);
    }

#ifdef CONFIG_USER_ONLY
    flags |= TB_FLAGS_MSTATUS_FS;
    flags |= TB_FLAGS_MSTATUS_VS;
#else
    flags |= cpu_mmu_index(env, 0);
    if (riscv_cpu_fp_enabled(env)) {
        flags |= env->mstatus & MSTATUS_FS;
    }

    if (riscv_cpu_vector_enabled(env)) {
        flags |= env->mstatus & MSTATUS_VS;
    }

    if (riscv_has_ext(env, RVH)) {
        if (env->priv == PRV_M ||
            (env->priv == PRV_S && !riscv_cpu_virt_enabled(env)) ||
            (env->priv == PRV_U && !riscv_cpu_virt_enabled(env) &&
                get_field(env->hstatus, HSTATUS_HU))) {
            flags = FIELD_DP32(flags, TB_FLAGS, HLSX, 1);
        }

        flags = FIELD_DP32(flags, TB_FLAGS, MSTATUS_HS_FS,
                           get_field(env->mstatus_hs, MSTATUS_FS));

        flags = FIELD_DP32(flags, TB_FLAGS, MSTATUS_HS_VS,
                           get_field(env->mstatus_hs, MSTATUS_VS));
    }
#endif

    flags = FIELD_DP32(flags, TB_FLAGS, XL, env->xl);
    if (env->cur_pmmask < (env->xl == MXL_RV32 ? UINT32_MAX : UINT64_MAX)) {
        flags = FIELD_DP32(flags, TB_FLAGS, PM_MASK_ENABLED, 1);
    }
    if (env->cur_pmbase != 0) {
        flags = FIELD_DP32(flags, TB_FLAGS, PM_BASE_ENABLED, 1);
    }

    *pflags = flags;
}

void riscv_cpu_update_mask(CPURISCVState *env)
{
    target_ulong mask = -1, base = 0;
    /*
     * TODO: Current RVJ spec does not specify
     * how the extension interacts with XLEN.
     */
#ifndef CONFIG_USER_ONLY
    if (riscv_has_ext(env, RVJ)) {
        switch (env->priv) {
        case PRV_M:
            if (env->mmte & M_PM_ENABLE) {
                mask = env->mpmmask;
                base = env->mpmbase;
            }
            break;
        case PRV_S:
            if (env->mmte & S_PM_ENABLE) {
                mask = env->spmmask;
                base = env->spmbase;
            }
            break;
        case PRV_U:
            if (env->mmte & U_PM_ENABLE) {
                mask = env->upmmask;
                base = env->upmbase;
            }
            break;
        default:
            g_assert_not_reached();
        }
    }
#endif
    if (env->xl == MXL_RV32) {
        env->cur_pmmask = mask & UINT32_MAX;
        env->cur_pmbase = base & UINT32_MAX;
    } else {
        env->cur_pmmask = mask;
        env->cur_pmbase = base;
    }
}

#ifndef CONFIG_USER_ONLY

/*
 * The HS-mode is allowed to configure priority only for the
 * following VS-mode local interrupts:
 *
 * 0  (Reserved interrupt, reads as zero)
 * 1  Supervisor software interrupt
 * 4  (Reserved interrupt, reads as zero)
 * 5  Supervisor timer interrupt
 * 8  (Reserved interrupt, reads as zero)
 * 13 (Reserved interrupt)
 * 14 "
 * 15 "
 * 16 "
 * 17 "
 * 18 "
 * 19 "
 * 20 "
 * 21 "
 * 22 "
 * 23 "
 */

static const int hviprio_index2irq[] = {
    0, 1, 4, 5, 8, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23 };
static const int hviprio_index2rdzero[] = {
    1, 0, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };

int riscv_cpu_hviprio_index2irq(int index, int *out_irq, int *out_rdzero)
{
    if (index < 0 || ARRAY_SIZE(hviprio_index2irq) <= index) {
        return -EINVAL;
    }

    if (out_irq) {
        *out_irq = hviprio_index2irq[index];
    }

    if (out_rdzero) {
        *out_rdzero = hviprio_index2rdzero[index];
    }

    return 0;
}

/*
 * Default priorities of local interrupts are defined in the
 * RISC-V Advanced Interrupt Architecture specification.
 *
 * ----------------------------------------------------------------
 *  Default  |
 *  Priority | Major Interrupt Numbers
 * ----------------------------------------------------------------
 *  Highest  | 47, 23, 46, 45, 22, 44,
 *           | 43, 21, 42, 41, 20, 40
 *           |
 *           | 11 (0b),  3 (03),  7 (07)
 *           |  9 (09),  1 (01),  5 (05)
 *           | 12 (0c)
 *           | 10 (0a),  2 (02),  6 (06)
 *           |
 *           | 39, 19, 38, 37, 18, 36,
 *  Lowest   | 35, 17, 34, 33, 16, 32
 * ----------------------------------------------------------------
 */
static const uint8_t default_iprio[64] = {
 /* Custom interrupts 48 to 63 */
 [63] = IPRIO_MMAXIPRIO,
 [62] = IPRIO_MMAXIPRIO,
 [61] = IPRIO_MMAXIPRIO,
 [60] = IPRIO_MMAXIPRIO,
 [59] = IPRIO_MMAXIPRIO,
 [58] = IPRIO_MMAXIPRIO,
 [57] = IPRIO_MMAXIPRIO,
 [56] = IPRIO_MMAXIPRIO,
 [55] = IPRIO_MMAXIPRIO,
 [54] = IPRIO_MMAXIPRIO,
 [53] = IPRIO_MMAXIPRIO,
 [52] = IPRIO_MMAXIPRIO,
 [51] = IPRIO_MMAXIPRIO,
 [50] = IPRIO_MMAXIPRIO,
 [49] = IPRIO_MMAXIPRIO,
 [48] = IPRIO_MMAXIPRIO,

 /* Custom interrupts 24 to 31 */
 [31] = IPRIO_MMAXIPRIO,
 [30] = IPRIO_MMAXIPRIO,
 [29] = IPRIO_MMAXIPRIO,
 [28] = IPRIO_MMAXIPRIO,
 [27] = IPRIO_MMAXIPRIO,
 [26] = IPRIO_MMAXIPRIO,
 [25] = IPRIO_MMAXIPRIO,
 [24] = IPRIO_MMAXIPRIO,

 [47] = IPRIO_DEFAULT_UPPER,
 [23] = IPRIO_DEFAULT_UPPER + 1,
 [46] = IPRIO_DEFAULT_UPPER + 2,
 [45] = IPRIO_DEFAULT_UPPER + 3,
 [22] = IPRIO_DEFAULT_UPPER + 4,
 [44] = IPRIO_DEFAULT_UPPER + 5,

 [43] = IPRIO_DEFAULT_UPPER + 6,
 [21] = IPRIO_DEFAULT_UPPER + 7,
 [42] = IPRIO_DEFAULT_UPPER + 8,
 [41] = IPRIO_DEFAULT_UPPER + 9,
 [20] = IPRIO_DEFAULT_UPPER + 10,
 [40] = IPRIO_DEFAULT_UPPER + 11,

 [11] = IPRIO_DEFAULT_M,
 [3]  = IPRIO_DEFAULT_M + 1,
 [7]  = IPRIO_DEFAULT_M + 2,

 [9]  = IPRIO_DEFAULT_S,
 [1]  = IPRIO_DEFAULT_S + 1,
 [5]  = IPRIO_DEFAULT_S + 2,

 [12] = IPRIO_DEFAULT_SGEXT,

 [10] = IPRIO_DEFAULT_VS,
 [2]  = IPRIO_DEFAULT_VS + 1,
 [6]  = IPRIO_DEFAULT_VS + 2,

 [39] = IPRIO_DEFAULT_LOWER,
 [19] = IPRIO_DEFAULT_LOWER + 1,
 [38] = IPRIO_DEFAULT_LOWER + 2,
 [37] = IPRIO_DEFAULT_LOWER + 3,
 [18] = IPRIO_DEFAULT_LOWER + 4,
 [36] = IPRIO_DEFAULT_LOWER + 5,

 [35] = IPRIO_DEFAULT_LOWER + 6,
 [17] = IPRIO_DEFAULT_LOWER + 7,
 [34] = IPRIO_DEFAULT_LOWER + 8,
 [33] = IPRIO_DEFAULT_LOWER + 9,
 [16] = IPRIO_DEFAULT_LOWER + 10,
 [32] = IPRIO_DEFAULT_LOWER + 11,
};

uint8_t riscv_cpu_default_priority(int irq)
{
    if (irq < 0 || irq > 63) {
        return IPRIO_MMAXIPRIO;
    }

    return default_iprio[irq] ? default_iprio[irq] : IPRIO_MMAXIPRIO;
};

static int riscv_cpu_pending_to_irq(CPURISCVState *env,
                                    int extirq, unsigned int extirq_def_prio,
                                    uint64_t pending, uint8_t *iprio)
{
    RISCVCPU *cpu = env_archcpu(env);
    int irq, best_irq = RISCV_EXCP_NONE;
    unsigned int prio, best_prio = UINT_MAX;

    if (!pending) {
        return RISCV_EXCP_NONE;
    }

    irq = ctz64(pending);
    if (!((extirq == IRQ_M_EXT) ? cpu->cfg.ext_smaia : cpu->cfg.ext_ssaia)) {
        return irq;
    }

    pending = pending >> irq;
    while (pending) {
        prio = iprio[irq];
        if (!prio) {
            if (irq == extirq) {
                prio = extirq_def_prio;
            } else {
                prio = (riscv_cpu_default_priority(irq) < extirq_def_prio) ?
                       1 : IPRIO_MMAXIPRIO;
            }
        }
        if ((pending & 0x1) && (prio <= best_prio)) {
            best_irq = irq;
            best_prio = prio;
        }
        irq++;
        pending = pending >> 1;
    }

    return best_irq;
}

uint64_t riscv_cpu_all_pending(CPURISCVState *env)
{
    uint32_t gein = get_field(env->hstatus, HSTATUS_VGEIN);
    uint64_t vsgein = (env->hgeip & (1ULL << gein)) ? MIP_VSEIP : 0;
    uint64_t vstip = (env->vstime_irq) ? MIP_VSTIP : 0;

    return (env->mip | vsgein | vstip) & env->mie;
}

int riscv_cpu_mirq_pending(CPURISCVState *env)
{
    uint64_t irqs = riscv_cpu_all_pending(env) & ~env->mideleg &
                    ~(MIP_SGEIP | MIP_VSSIP | MIP_VSTIP | MIP_VSEIP);

    return riscv_cpu_pending_to_irq(env, IRQ_M_EXT, IPRIO_DEFAULT_M,
                                    irqs, env->miprio);
}

int riscv_cpu_sirq_pending(CPURISCVState *env)
{
    uint64_t irqs = riscv_cpu_all_pending(env) & env->mideleg &
                    ~(MIP_VSSIP | MIP_VSTIP | MIP_VSEIP);

    return riscv_cpu_pending_to_irq(env, IRQ_S_EXT, IPRIO_DEFAULT_S,
                                    irqs, env->siprio);
}

int riscv_cpu_vsirq_pending(CPURISCVState *env)
{
    uint64_t irqs = riscv_cpu_all_pending(env) & env->mideleg &
                    (MIP_VSSIP | MIP_VSTIP | MIP_VSEIP);

    return riscv_cpu_pending_to_irq(env, IRQ_S_EXT, IPRIO_DEFAULT_S,
                                    irqs >> 1, env->hviprio);
}

static int riscv_cpu_local_irq_pending(CPURISCVState *env)
{
    int virq;
    uint64_t irqs, pending, mie, hsie, vsie;

    /* Determine interrupt enable state of all privilege modes */
    if (riscv_cpu_virt_enabled(env)) {
        mie = 1;
        hsie = 1;
        vsie = (env->priv < PRV_S) ||
               (env->priv == PRV_S && get_field(env->mstatus, MSTATUS_SIE));
    } else {
        mie = (env->priv < PRV_M) ||
              (env->priv == PRV_M && get_field(env->mstatus, MSTATUS_MIE));
        hsie = (env->priv < PRV_S) ||
               (env->priv == PRV_S && get_field(env->mstatus, MSTATUS_SIE));
        vsie = 0;
    }

    /* Determine all pending interrupts */
    pending = riscv_cpu_all_pending(env);

    /* Check M-mode interrupts */
    irqs = pending & ~env->mideleg & -mie;
    if (irqs) {
        return riscv_cpu_pending_to_irq(env, IRQ_M_EXT, IPRIO_DEFAULT_M,
                                        irqs, env->miprio);
    }

    /* Check HS-mode interrupts */
    irqs = pending & env->mideleg & ~env->hideleg & -hsie;
    if (irqs) {
        return riscv_cpu_pending_to_irq(env, IRQ_S_EXT, IPRIO_DEFAULT_S,
                                        irqs, env->siprio);
    }

    /* Check VS-mode interrupts */
    irqs = pending & env->mideleg & env->hideleg & -vsie;
    if (irqs) {
        virq = riscv_cpu_pending_to_irq(env, IRQ_S_EXT, IPRIO_DEFAULT_S,
                                        irqs >> 1, env->hviprio);
        return (virq <= 0) ? virq : virq + 1;
    }

    /* Indicate no pending interrupt */
    return RISCV_EXCP_NONE;
}

bool riscv_cpu_exec_interrupt(CPUState *cs, int interrupt_request)
{
    if (interrupt_request & CPU_INTERRUPT_HARD) {
        RISCVCPU *cpu = RISCV_CPU(cs);
        CPURISCVState *env = &cpu->env;
        int interruptno = riscv_cpu_local_irq_pending(env);
        if (interruptno >= 0) {
            cs->exception_index = RISCV_EXCP_INT_FLAG | interruptno;
            riscv_cpu_do_interrupt(cs);
            return true;
        }
    }
    return false;
}

/* Return true is floating point support is currently enabled */
bool riscv_cpu_fp_enabled(CPURISCVState *env)
{
    if (env->mstatus & MSTATUS_FS) {
        if (riscv_cpu_virt_enabled(env) && !(env->mstatus_hs & MSTATUS_FS)) {
            return false;
        }
        return true;
    }

    return false;
}

/* Return true is vector support is currently enabled */
bool riscv_cpu_vector_enabled(CPURISCVState *env)
{
    if (env->mstatus & MSTATUS_VS) {
        if (riscv_cpu_virt_enabled(env) && !(env->mstatus_hs & MSTATUS_VS)) {
            return false;
        }
        return true;
    }

    return false;
}

void riscv_cpu_swap_hypervisor_regs(CPURISCVState *env, bool hs_mode_trap)
{
    uint64_t mstatus_mask = MSTATUS_MXR | MSTATUS_SUM |
                            MSTATUS_SPP | MSTATUS_SPIE | MSTATUS_SIE |
                            MSTATUS64_UXL | MSTATUS_VS;

    if (riscv_has_ext(env, RVF)) {
        mstatus_mask |= MSTATUS_FS;
    }
    bool current_virt = riscv_cpu_virt_enabled(env);
#if defined(TARGET_CHERI_RISCV_STD_093)
    mstatus_mask |= MSTATUS64_UCRG;
#elif defined(TARGET_CHERI_RISCV_RVY) && !defined(TARGET_RISCV32)
    if (env_archcpu(env)->cfg.ext_svyrg) {
        mstatus_mask |= MSTATUS64_YRGE | MSTATUS64_SYRG | MSTATUS64_UYRG;
    }
#endif
    g_assert(riscv_has_ext(env, RVH));

    if (current_virt) {
        /* Current V=1 and we are about to change to V=0 */
        env->vsstatus = env->mstatus & mstatus_mask;
        env->mstatus &= ~mstatus_mask;
        env->mstatus |= env->mstatus_hs;
        riscv_log_instr_csr_changed(env, CSR_VSSTATUS);
        /* mstatus may be modified again by do_interrupt */

        COPY_SPECIAL_REG(env, vstvec, vstvecc, stvec, stvecc);
        COPY_SPECIAL_REG(env, stvec, stvecc, stvec_hs, stcc_hs);
        riscv_log_instr_csr_changed(env, CSR_VSTVEC);
        riscv_log_instr_csr_changed(env, CSR_STVEC);

        COPY_SPECIAL_REG(env, vsscratch, vsscratchc, sscratch, sscratchc);
        COPY_SPECIAL_REG(env, sscratch, sscratchc, sscratch_hs, sscratchc_hs);

        riscv_log_instr_csr_changed(env, CSR_VSSCRATCH);
        riscv_log_instr_csr_changed(env, CSR_SSCRATCH);

        COPY_SPECIAL_REG(env, vsepc, vsepcc, sepc, sepcc);
        COPY_SPECIAL_REG(env, sepc, sepcc, sepc_hs, sepcc_hs);
        riscv_log_instr_csr_changed(env, CSR_VSEPC);
        riscv_log_instr_csr_changed(env, CSR_SEPC);

        env->vscause = env->scause;
        env->scause = env->scause_hs;
        riscv_log_instr_csr_changed(env, CSR_VSCAUSE);
        if (!hs_mode_trap) {
            /* scause is modified again when trapping to HS-mode */
            riscv_log_instr_csr_changed(env, CSR_SCAUSE);
        }

        env->vstval = env->stval;
        env->stval = env->stval_hs;
        riscv_log_instr_csr_changed(env, CSR_VSTVAL);
        if (!hs_mode_trap) {
            /* stval is modified again when trapping to HS-mode */
            riscv_log_instr_csr_changed(env, CSR_STVAL);
        }

#ifdef TARGET_CHERI_RISCV_STD_093
        env->vstval2 = env->stval2;
        env->stval2 = env->stval2_hs;
        if (!hs_mode_trap) {
            /* stval2 will be modified again when trapping to HS-mode */
            riscv_log_instr_csr_changed(env, CSR_STVAL2);
        }
#endif

        env->vsatp = env->satp;
        env->satp = env->satp_hs;
        riscv_log_instr_csr_changed(env, CSR_VSATP);
        riscv_log_instr_csr_changed(env, CSR_SATP);

#ifdef TARGET_CHERI
        env->vstidc = env->stidc;
        env->stidc = env->stidc_hs;
        riscv_log_instr_csr_changed(env, CSR_VSTIDC);
        riscv_log_instr_csr_changed(env, CSR_STIDC);
#endif
    } else {
        /* Current V=0 and we are about to change to V=1 */
        /*
         * TODO(am2419): Not sure whether we should log assignments to
         * *_hs register variants.
         */
        env->mstatus_hs = env->mstatus & mstatus_mask;
        env->mstatus &= ~mstatus_mask;
        env->mstatus |= env->vsstatus;

        COPY_SPECIAL_REG(env, stvec_hs, stcc_hs, stvec, stvecc);
        COPY_SPECIAL_REG(env, stvec, stvecc, vstvec, vstvecc);
        riscv_log_instr_csr_changed(env, CSR_STVEC);

        COPY_SPECIAL_REG(env, sscratch_hs, sscratchc_hs, sscratch, sscratchc);
        COPY_SPECIAL_REG(env, sscratch, sscratchc, vsscratch, vsscratchc);

        riscv_log_instr_csr_changed(env, CSR_SSCRATCH);

        COPY_SPECIAL_REG(env, sepc_hs, sepcc_hs, sepc, sepcc);
        COPY_SPECIAL_REG(env, sepc, sepcc, vsepc, vsepcc);
        riscv_log_instr_csr_changed(env, CSR_SEPC);

        env->scause_hs = env->scause;
        env->scause = env->vscause;
        riscv_log_instr_csr_changed(env, CSR_SCAUSE);

        env->stval_hs = env->stval;
        env->stval = env->vstval;
        riscv_log_instr_csr_changed(env, CSR_STVAL);

#ifdef TARGET_CHERI_RISCV_STD_093
        env->stval2_hs = env->stval2;
        env->stval2 = env->vstval2;
        riscv_log_instr_csr_changed(env, CSR_STVAL2);
#endif

        env->satp_hs = env->satp;
        env->satp = env->vsatp;
        riscv_log_instr_csr_changed(env, CSR_SATP);
#ifdef TARGET_CHERI
        env->stidc_hs = env->stidc;
        env->stidc = env->vstidc;
        riscv_log_instr_csr_changed(env, CSR_VSTIDC);
        riscv_log_instr_csr_changed(env, CSR_STIDC);
#endif
    }
}

target_ulong riscv_cpu_get_geilen(CPURISCVState *env)
{
    if (!riscv_has_ext(env, RVH)) {
        return 0;
    }

    return env->geilen;
}

void riscv_cpu_set_geilen(CPURISCVState *env, target_ulong geilen)
{
    if (!riscv_has_ext(env, RVH)) {
        return;
    }

    if (geilen > (TARGET_LONG_BITS - 1)) {
        return;
    }

    env->geilen = geilen;
}

bool riscv_cpu_virt_enabled(CPURISCVState *env)
{
    if (!riscv_has_ext(env, RVH)) {
        return false;
    }

    return get_field(env->virt, VIRT_ONOFF);
}

void riscv_cpu_set_virt_enabled(CPURISCVState *env, bool enable)
{
    if (!riscv_has_ext(env, RVH)) {
        return;
    }

    /* Flush the TLB on all virt mode changes. */
    if (get_field(env->virt, VIRT_ONOFF) != enable) {
        tlb_flush(env_cpu(env));
    }

    env->virt = set_field(env->virt, VIRT_ONOFF, enable);

    if (enable) {
        /*
         * The guest external interrupts from an interrupt controller are
         * delivered only when the Guest/VM is running (i.e. V=1). This means
         * any guest external interrupt which is triggered while the Guest/VM
         * is not running (i.e. V=0) will be missed on QEMU resulting in guest
         * with sluggish response to serial console input and other I/O events.
         *
         * To solve this, we check and inject interrupt after setting V=1.
         */
        riscv_cpu_update_mip(env_archcpu(env), 0, 0);
    }
}

bool riscv_cpu_two_stage_lookup(int mmu_idx)
{
    return mmu_idx & TB_FLAGS_PRIV_HYP_ACCESS_MASK;
}

int riscv_cpu_claim_interrupts(RISCVCPU *cpu, uint64_t interrupts)
{
    CPURISCVState *env = &cpu->env;
    if (env->miclaim & interrupts) {
        return -1;
    } else {
        env->miclaim |= interrupts;
        return 0;
    }
}

uint64_t riscv_cpu_update_mip(RISCVCPU *cpu, uint64_t mask, uint64_t value)
{
    CPURISCVState *env = &cpu->env;
    CPUState *cs = CPU(cpu);
    uint64_t gein, vsgein = 0, vstip = 0, old = env->mip;
    bool locked = false;

    if (riscv_cpu_virt_enabled(env)) {
        gein = get_field(env->hstatus, HSTATUS_VGEIN);
        vsgein = (env->hgeip & (1ULL << gein)) ? MIP_VSEIP : 0;
    }

    /* No need to update mip for VSTIP */
    mask = ((mask == MIP_VSTIP) && env->vstime_irq) ? 0 : mask;
    vstip = env->vstime_irq ? MIP_VSTIP : 0;

    if (!qemu_mutex_iothread_locked()) {
        locked = true;
        qemu_mutex_lock_iothread();
    }

    env->mip = (env->mip & ~mask) | (value & mask);

    if (env->mip | vsgein | vstip) {
        cpu_interrupt(cs, CPU_INTERRUPT_HARD);
    } else {
        cpu_reset_interrupt(cs, CPU_INTERRUPT_HARD);
    }

    if (locked) {
        qemu_mutex_unlock_iothread();
    }

    return old;
}

void riscv_cpu_set_rdtime_fn(CPURISCVState *env, uint64_t (*fn)(void *),
                             void *arg)
{
    env->rdtime_fn = fn;
    env->rdtime_fn_arg = arg;
}

void riscv_cpu_set_aia_ireg_rmw_fn(CPURISCVState *env, uint32_t priv,
                                   int (*rmw_fn)(void *arg,
                                                 target_ulong reg,
                                                 target_ulong *val,
                                                 target_ulong new_val,
                                                 target_ulong write_mask),
                                   void *rmw_fn_arg)
{
    if (priv <= PRV_M) {
        env->aia_ireg_rmw_fn[priv] = rmw_fn;
        env->aia_ireg_rmw_fn_arg[priv] = rmw_fn_arg;
    }
}

void riscv_cpu_set_mode(CPURISCVState *env, target_ulong newpriv)
{
    if (newpriv > PRV_M) {
        g_assert_not_reached();
    }
    if (newpriv == PRV_H) {
        newpriv = PRV_U;
    }
    /* tlb_flush is unnecessary as mode is contained in mmu_idx */
    env->priv = newpriv;
    env->xl = cpu_recompute_xl(env);
    riscv_cpu_update_mask(env);

    /*
     * Clear the load reservation - otherwise a reservation placed in one
     * context/process can be used by another, resulting in an SC succeeding
     * incorrectly. Version 2.2 of the ISA specification explicitly requires
     * this behaviour, while later revisions say that the kernel "should" use
     * an SC instruction to force the yielding of a load reservation on a
     * preemptive context switch. As a result, do both.
     */
    env->load_res = -1;

#ifdef CONFIG_TCG_LOG_INSTR
    qemu_log_instr_cpu_mode_t mode;

    switch (newpriv) {
    case PRV_M:
        mode = RISCV_LOG_INSTR_CPU_M;
        break;
    case PRV_S:
        mode = RISCV_LOG_INSTR_CPU_S;
        break;
    case PRV_H:
        mode = RISCV_LOG_INSTR_CPU_H;
        break;
    default:
        mode = RISCV_LOG_INSTR_CPU_U;
    }
    qemu_log_instr_mode_switch(env, mode, cpu_get_recent_pc(env));
#endif
}

#ifdef CONFIG_RVFI_DII
extern bool rvfi_debug_output;
#endif

#ifndef RISCV_PTE_TRAPPY
/*
 * The PTW logic below supports trapping on any subset of PTE_A, PTE_D, PTE_CD
 * being clear during an access that would have them be set.  The RISC-V spec
 * says that PTE_A and PTE_D always go together, and it's probably most sensible
 * that PTE_CD implies PTE_A and PTE_D.  So, sensible values for this constant
 * are 0, (PTE_A | PTE_D), or (PTE_A | PTE_D | PTE_CD).
 */
#define RISCV_PTE_TRAPPY 0
#endif

/*
 * get_physical_address_pmp - check PMP permission for this physical address
 *
 * Match the PMP region and check permission for this physical address and it's
 * TLB page. Returns 0 if the permission checking was successful
 *
 * @env: CPURISCVState
 * @prot: The returned protection attributes
 * @tlb_size: TLB page size containing addr. It could be modified after PMP
 *            permission checking. NULL if not set TLB page for addr.
 * @addr: The physical address to be checked permission
 * @access_type: The type of MMU access
 * @mode: Indicates current privilege level.
 */
static int get_physical_address_pmp(CPURISCVState *env, int *prot,
                                    target_ulong *tlb_size, hwaddr addr,
                                    int size, MMUAccessType access_type,
                                    int mode)
{
    pmp_priv_t pmp_priv;
    target_ulong tlb_size_pmp = 0;

    if (!riscv_feature(env, RISCV_FEATURE_PMP)) {
        *prot = PAGE_READ | PAGE_WRITE | PAGE_EXEC;
        return TRANSLATE_SUCCESS;
    }

    if (!pmp_hart_has_privs(env, addr, size,
                            access_type_to_pmp_priv(access_type), &pmp_priv,
                            mode)) {
        *prot = 0;
        return TRANSLATE_PMP_FAIL;
    }

    *prot = pmp_priv_to_page_prot(pmp_priv);
    if (tlb_size != NULL) {
        if (pmp_is_range_in_tlb(env, addr & ~(*tlb_size - 1), &tlb_size_pmp)) {
            *tlb_size = tlb_size_pmp;
        }
    }

    return TRANSLATE_SUCCESS;
}

static void pte_print(target_ulong pte, int level)
{
    qemu_log_mask(
        CPU_LOG_MMU, "PTE - " TARGET_FMT_lx " %s%s%s%s%s%s%s%s%s%s%s %d\n",
        pte,
#if defined(TARGET_CHERI_RISCV_RVY) && !defined(TARGET_RISCV32)
        pte & PTE_YR ? "YR," : "", pte & PTE_YRG ? "YRG," : "",
        pte & PTE_YW ? "YW," : "", pte & PTE_YD ? "YD," : "",
#elif defined(TARGET_CHERI) && !defined(TARGET_RISCV32)
        pte & PTE_CRG ? "CRG" : "", pte & PTE_CW ? "CW" : "", "", "",
#else
        "", "", "", "",
#endif
        pte & PTE_R ? "R" : "", pte & PTE_W ? "W" : "", pte & PTE_X ? "X" : "",
        pte & PTE_A ? "A" : "", pte & PTE_U ? "U" : "", pte & PTE_D ? "D" : "",
        pte & PTE_V ? "V" : "", level);
}

#if defined(TARGET_CHERI_RISCV_RVY) && !defined(TARGET_RISCV32)
/*
 * RVY 0.9.10 Section 21 ("Svyrg" Extension): "The Svyrg extension is enabled
 * when the sstatus.YRGE bit is set to 1. When sstatus.YRGE=0, only pte.rvy[3]
 * (pte.y) has meaning... When sstatus.YRGE=1, the entire pte.rvy field is
 * redefined".
 */
static bool riscv_cpu_svyrg_active(CPURISCVState *env, bool first_stage,
                                   uint64_t status)
{
    return first_stage && env_archcpu(env)->cfg.ext_svyrg &&
           (status & MSTATUS64_YRGE);
}

/*
 * RVY 0.9.10 Section 21.2, Table 67:
 * - "When pte.yw is set to 0, capability stores or AMOs where the to-be-stored
 *   capability is valid will raise a CHERI Store/AMO Page Fault."
 * - "Capability dirty tracking must be triggered when pte.yw=1 and pte.yd=0
 *   and the to-be-stored capability is valid... For Svade, take a CHERI
 *   Store/AMO Page Fault."
 * RVY 0.9.10 Section 19.2, Table 63: when Svyrg is disabled, "If pte.y=0
 * then... All capability stores of valid capabilities raise a CHERI
 * Store/AMO Page Fault."
 */
static bool rvy_cap_store_perm_fault(CPURISCVState *env, target_ulong pte,
                                     bool first_stage, uint64_t status)
{
    if (riscv_cpu_svyrg_active(env, first_stage, status)) {
        return !(pte & PTE_YW);
    }
    return !(pte & PTE_Y);
}

static bool rvy_cap_store_dirty_fault(CPURISCVState *env, target_ulong pte,
                                      bool first_stage, uint64_t status)
{
    return riscv_cpu_svyrg_active(env, first_stage, status) && !(pte & PTE_YD);
}

static bool rvy_cap_store_page_fault(CPURISCVState *env, target_ulong pte,
                                     bool first_stage, uint64_t status)
{
    return rvy_cap_store_perm_fault(env, pte, first_stage, status) ||
           rvy_cap_store_dirty_fault(env, pte, first_stage, status);
}
#endif

/* get_physical_address - get the physical address for this virtual address
 *
 * Do a page table walk to obtain the physical address corresponding to a
 * virtual address. Returns 0 if the translation was successful
 *
 * Adapted from Spike's mmu_t::translate and mmu_t::walk
 *
 * @env: CPURISCVState
 * @physical: This will be set to the calculated physical address
 * @prot: The returned protection attributes
 * @addr: The virtual address to be translated
 * @fault_pte_addr: If not NULL, this will be set to fault pte address
 *                  when a error occurs on pte address translation.
 *                  This will already be shifted to match htval.
 * @access_type: The type of MMU access
 * @mmu_idx: Indicates current privilege level
 * @first_stage: Are we in first stage translation?
 *               Second stage is used for hypervisor guest translation
 * @two_stage: Are we going to perform two stage translation
 * @is_debug: Is this access from a debugger or the monitor?
 */
static int get_physical_address(CPURISCVState *env, hwaddr *physical,
                                int *prot, target_ulong addr,
                                target_ulong *fault_pte_addr,
                                int access_type, int mmu_idx,
                                bool first_stage, bool two_stage,
                                bool is_debug)
{
    /* NOTE: the env->pc value visible here will not be
     * correct, but the value visible to the exception handler
     * (riscv_cpu_do_interrupt) is correct */
    MemTxResult res;
    MemTxAttrs attrs = MEMTXATTRS_UNSPECIFIED;
    int mode = mmu_idx & TB_FLAGS_PRIV_MMU_MASK;
    bool use_background = false;
#ifdef CONFIG_RVFI_DII
    if (env->rvfi_dii_have_injected_insn && access_type == MMU_INST_FETCH) {
        /*
         * Pretend we have a 1:1 mapping and never fail for instruction
         * fetches since the instruction is injected directly via
         * env->rvfi_dii_injected_insn.
         */
        *physical = addr;
        *prot = PAGE_EXEC;
        return TRANSLATE_SUCCESS;
    }
#endif
    hwaddr ppn;
#if !defined(TARGET_CHERI_RISCV_V9)
    RISCVCPU *cpu = env_archcpu(env);
#endif
    int napot_bits = 0;
    target_ulong napot_mask;

    /*
     * Check if we should use the background registers for the two
     * stage translation. We don't need to check if we actually need
     * two stage translation as that happened before this function
     * was called. Background registers will be used if the guest has
     * forced a two stage translation to be on (in HS or M mode).
     */
    if (!riscv_cpu_virt_enabled(env) && two_stage) {
        use_background = true;
    }

    /* MPRV does not affect the virtual-machine load/store
       instructions, HLV, HLVX, and HSV. */
    if (riscv_cpu_two_stage_lookup(mmu_idx)) {
        mode = get_field(env->hstatus, HSTATUS_SPVP);
    } else if (mode == PRV_M && access_type != MMU_INST_FETCH) {
        if (get_field(env->mstatus, MSTATUS_MPRV)) {
            mode = get_field(env->mstatus, MSTATUS_MPP);
        }
    }

    if (first_stage == false) {
        /* We are in stage 2 translation, this is similar to stage 1. */
        /* Stage 2 is always taken as U-mode */
        mode = PRV_U;
    }

    if (mode == PRV_M || !riscv_feature(env, RISCV_FEATURE_MMU)) {
        *physical = addr;
        *prot = PAGE_READ | PAGE_WRITE | PAGE_EXEC;
        return TRANSLATE_SUCCESS;
    }

    *prot = 0;

    hwaddr base;
    int levels, ptidxbits, ptesize, vm, sum, mxr, widened;

    if (first_stage == true) {
        mxr = get_field(env->mstatus, MSTATUS_MXR);
    } else {
        mxr = get_field(env->vsstatus, MSTATUS_MXR);
    }

    if (first_stage == true) {
        if (use_background) {
            if (riscv_cpu_mxl(env) == MXL_RV32) {
                base = (hwaddr)get_field(env->vsatp, SATP32_PPN) << PGSHIFT;
                vm = get_field(env->vsatp, SATP32_MODE);
            } else {
                base = (hwaddr)get_field(env->vsatp, SATP64_PPN) << PGSHIFT;
                vm = get_field(env->vsatp, SATP64_MODE);
            }
        } else {
            if (riscv_cpu_mxl(env) == MXL_RV32) {
                base = (hwaddr)get_field(env->satp, SATP32_PPN) << PGSHIFT;
                vm = get_field(env->satp, SATP32_MODE);
            } else {
                base = (hwaddr)get_field(env->satp, SATP64_PPN) << PGSHIFT;
                vm = get_field(env->satp, SATP64_MODE);
            }
        }
        widened = 0;
    } else {
        if (riscv_cpu_mxl(env) == MXL_RV32) {
            base = (hwaddr)get_field(env->hgatp, SATP32_PPN) << PGSHIFT;
            vm = get_field(env->hgatp, SATP32_MODE);
        } else {
            base = (hwaddr)get_field(env->hgatp, SATP64_PPN) << PGSHIFT;
            vm = get_field(env->hgatp, SATP64_MODE);
        }
        widened = 2;
    }
    /* status.SUM will be ignored if execute on background */
    sum = get_field(env->mstatus, MSTATUS_SUM) || use_background || is_debug;
    switch (vm) {
    case VM_1_10_SV32:
      levels = 2; ptidxbits = 10; ptesize = 4; break;
    case VM_1_10_SV39:
      levels = 3; ptidxbits = 9; ptesize = 8; break;
    case VM_1_10_SV48:
      levels = 4; ptidxbits = 9; ptesize = 8; break;
    case VM_1_10_SV57:
      levels = 5; ptidxbits = 9; ptesize = 8; break;
    case VM_1_10_MBARE:
        *physical = addr;
        *prot = PAGE_READ | PAGE_WRITE | PAGE_EXEC;
        return TRANSLATE_SUCCESS;
    default:
      g_assert_not_reached();
    }

    CPUState *cs = env_cpu(env);
    int va_bits = PGSHIFT + levels * ptidxbits + widened;
    target_ulong mask, masked_msbs;

    if (TARGET_LONG_BITS > (va_bits - 1)) {
        mask = (1L << (TARGET_LONG_BITS - (va_bits - 1))) - 1;
    } else {
        mask = 0;
    }
    masked_msbs = (addr >> (va_bits - 1)) & mask;

    if (masked_msbs != 0 && masked_msbs != mask) {
        qemu_log_mask(CPU_LOG_MMU,
                      "%s Translate fail: top bits not a sign extension\n",
                      __func__);
        return TRANSLATE_FAIL;
    }

    int ptshift = (levels - 1) * ptidxbits;
    int i;

#if !TCG_OVERSIZED_GUEST
restart:
#endif
    for (i = 0; i < levels; i++, ptshift -= ptidxbits) {
        target_ulong idx;
        if (i == 0) {
            idx = (addr >> (PGSHIFT + ptshift)) &
                           ((1 << (ptidxbits + widened)) - 1);
        } else {
            idx = (addr >> (PGSHIFT + ptshift)) &
                           ((1 << ptidxbits) - 1);
        }

        /* check that physical address of PTE is legal */
        hwaddr pte_addr;

        if (two_stage && first_stage) {
            int vbase_prot;
            hwaddr vbase;

            /* Do the second stage translation on the base PTE address. */
            int vbase_ret = get_physical_address(env, &vbase, &vbase_prot,
                                                 base, NULL, MMU_DATA_LOAD,
                                                 mmu_idx, false, true,
                                                 is_debug);

            if (vbase_ret != TRANSLATE_SUCCESS) {
                if (fault_pte_addr) {
                    *fault_pte_addr = (base + idx * ptesize) >> 2;
                }
                return TRANSLATE_G_STAGE_FAIL;
            }

            pte_addr = vbase + idx * ptesize;
        } else {
            pte_addr = base + idx * ptesize;
        }

        int pmp_prot;
        int pmp_ret = get_physical_address_pmp(env, &pmp_prot, NULL, pte_addr,
                                               sizeof(target_ulong),
                                               MMU_DATA_LOAD, PRV_S);
        if (pmp_ret != TRANSLATE_SUCCESS) {
            return TRANSLATE_PMP_FAIL;
        }

        target_ulong pte;
        if (riscv_cpu_mxl(env) == MXL_RV32) {
            pte = address_space_ldl(cs->as, pte_addr, attrs, &res);
        } else {
            pte = address_space_ldq(cs->as, pte_addr, attrs, &res);
        }
        pte_print(pte, i);
        if (res != MEMTX_OK) {
            qemu_log_mask(
                CPU_LOG_MMU,
                "%s Translate fail: could not load pte at " TARGET_FMT_plx "\n",
                __func__, pte_addr);
            return TRANSLATE_FAIL;
        }

        if (riscv_cpu_sxl(env) == MXL_RV32) {
            ppn = pte >> PTE_PPN_SHIFT;
        } else {
            if (pte & PTE_RESERVED) {
                qemu_log_mask(
                    CPU_LOG_MMU,
                    "%s Translate fail: reserved bit set: " TARGET_FMT_lx "\n",
                    __func__, (pte & ~(target_ulong)PTE_PPN_MASK));
                return TRANSLATE_FAIL;
            }
#if !defined(TARGET_RISCV32)
            /*
             * The top ten bits of the PTE are reserved.  While there may
             * eventually be a RISCV system with more than 44 bits of ppn (that is,
             * a 56-bit physical address space, or 64 PiB), we aren't one, yet.
             */
            ppn = (pte & (target_ulong)PTE_PPN_MASK) >> PTE_PPN_SHIFT;
#else
            ppn = pte >> PTE_PPN_SHIFT;
#endif
        }

        if (!(pte & PTE_V)) {
            /* Invalid PTE */
            qemu_log_mask(CPU_LOG_MMU, "%s Translate fail: V not set\n",
                          __func__);
            return TRANSLATE_FAIL;
#if !defined(TARGET_CHERI_RISCV_V9)
        } else if ((!cpu->cfg.ext_svpbmt && (pte & PTE_PBMT)) ||
                   (!cpu->cfg.ext_svnapot && (pte & PTE_N))) {
            qemu_log_mask(CPU_LOG_MMU,
                          "%s Translate fail: reserved PBMT/N bits set\n",
                          __func__);
            return TRANSLATE_FAIL;
#endif
        } else if (!(pte & (PTE_R | PTE_W | PTE_X))) {
            /* Inner PTE, continue walking */
#if defined(TARGET_CHERI_RISCV_RVY) && !defined(TARGET_RISCV32)
            if (pte & PTE_RVY_FIELD) {
                /* The rvy field is reserved in non-leaf PTEs. */
                qemu_log_mask(CPU_LOG_MMU,
                              "%s Translate fail: rvy set in non-leaf PTE\n",
                              __func__);
                return TRANSLATE_FAIL;
            }
#elif defined(TARGET_CHERI_RISCV_STD_093) && !defined(TARGET_RISCV32)
            if (pte & PTE_CW) {
                /* This bit on a leaf node is illegal regardless of cheripte */
                qemu_log_mask(CPU_LOG_MMU,
                              "%s Translate fail: Reserved CW set\n", __func__);
                return TRANSLATE_FAIL;
            }
#endif
            if (pte & (PTE_D | PTE_A | PTE_U | PTE_ATTR)) {
                qemu_log_mask(CPU_LOG_MMU,
                              "%s Translate fail: Reserved bits set\n",
                              __func__);
                return TRANSLATE_FAIL;
            }
            base = ppn << PGSHIFT;
        } else if ((pte & (PTE_R | PTE_W | PTE_X)) == PTE_W) {
            /* Reserved leaf PTE flags: PTE_W */
            qemu_log_mask(CPU_LOG_MMU, "%s Translate fail: Reserved WRX 100\n",
                          __func__);
            return TRANSLATE_FAIL;
        } else if ((pte & (PTE_R | PTE_W | PTE_X)) == (PTE_W | PTE_X)) {
            /* Reserved leaf PTE flags: PTE_W + PTE_X */
            qemu_log_mask(CPU_LOG_MMU, "%s Translate fail: Reserved WRX 011\n",
                          __func__);
            return TRANSLATE_FAIL;
#if defined(TARGET_CHERI_RISCV_V9) && !defined(TARGET_RISCV32)
        } else if ((pte & (PTE_CR | PTE_CRG)) == PTE_CRG) {
            /* Reserved CHERI PTE flags: no CR but CRG */
            qemu_log_mask(CPU_LOG_MMU,
                          "%s Translate fail: Reserved CR=0 CRG=1\n",
                          __func__);
            return TRANSLATE_CHERI_FAIL;
        } else if ((pte & (PTE_CR | PTE_CRM | PTE_CRG)) == (PTE_CR | PTE_CRG)) {
            /* Reserved CHERI PTE flags: CR and no CRM but CRG */
            qemu_log_mask(CPU_LOG_MMU,
                          "%s Translate fail: Reserved CR=0 CRG=1 CRM=1\n",
                          __func__);
            return TRANSLATE_CHERI_FAIL;
#elif defined(TARGET_CHERI_RISCV_STD_093) && !defined(TARGET_RISCV32)
        } else if (!cpu->cfg.ext_svyrg && (pte & PTE_CRG)) {
            /* Reserved CHERI PTE flags: Svyrg disabled but CRG */
            qemu_log_mask(CPU_LOG_MMU,
                          "%s Translate fail: Reserved CRG without Svyrg\n",
                          __func__);
            return TRANSLATE_FAIL;
#elif defined(TARGET_CHERI_RISCV_RVY) && !defined(TARGET_RISCV32)
        } else if (!riscv_cpu_svyrg_active(env, first_stage,
                                           use_background ? env->vsstatus
                                                          : env->mstatus) &&
                   (pte & PTE_RVY_RESERVED)) {
            /* Reserved CHERI PTE flags: Svyrg disabled but YR|YW|YRG */
            qemu_log_mask(CPU_LOG_MMU,
                          "%s Translate fail: Reserved YR,YW,YRG without Svyrg\n",
                          __func__);
            return TRANSLATE_FAIL;
#endif
        } else if ((pte & PTE_U) && ((mode != PRV_U) &&
                   (!sum || access_type == MMU_INST_FETCH))) {
            /* User PTE flags when not U mode and mstatus.SUM is not set,
               or the access type is an instruction fetch */
            qemu_log_mask(CPU_LOG_MMU,
                          "%s Translate fail: U set but no SUM in S/M mode\n",
                          __func__);
            return TRANSLATE_FAIL;
        } else if (!(pte & PTE_U) && (mode != PRV_S)) {
            /* Supervisor PTE flags when not S mode */
            qemu_log_mask(CPU_LOG_MMU,
                          "%s Translate fail: user accessing non user page\n",
                          __func__);
            return TRANSLATE_FAIL;
        } else if (ppn & ((1ULL << ptshift) - 1)) {
            /* Misaligned PPN */
            qemu_log_mask(CPU_LOG_MMU, "%s Translate fail: misaligned PPN\n",
                          __func__);
            return TRANSLATE_FAIL;
#if defined(TARGET_CHERI_RISCV_RVY) && !defined(TARGET_RISCV32)
        } else if (access_type == MMU_DATA_CAP_STORE &&
                   rvy_cap_store_perm_fault(env, pte, first_stage,
                                            use_background ? env->vsstatus
                                                           : env->mstatus)) {
            qemu_log_mask(CPU_LOG_MMU,
                          "%s Translate fail: capability store denied by "
                          "pte.rvy on level %d\n", __func__, i);
            return TRANSLATE_CHERI_FAIL;
#endif
        } else if ((access_type == MMU_DATA_LOAD ||
                    access_type == MMU_DATA_CAP_LOAD) &&
                   !((pte & PTE_R) || ((pte & PTE_X) && mxr))) {
            /* Read access check failed */
            qemu_log_mask(CPU_LOG_MMU,
                          "%s Translate fail: read access check failed\n",
                          __func__);
            return TRANSLATE_FAIL;
        } else if ((access_type == MMU_DATA_STORE ||
                    access_type == MMU_DATA_CAP_STORE) && !(pte & PTE_W)) {
            /* Write access check failed */
            qemu_log_mask(CPU_LOG_MMU,
                          "%s Translate fail: write access check failed\n",
                          __func__);
            return TRANSLATE_FAIL;
        } else if (access_type == MMU_INST_FETCH && !(pte & PTE_X)) {
            /* Fetch access check failed */
            qemu_log_mask(CPU_LOG_MMU, "%s Translate fail: X bit not set\n",
                          __func__);
            return TRANSLATE_FAIL;
#if defined(TARGET_CHERI_RISCV_RVY) && !defined(TARGET_RISCV32)
        } else if (access_type == MMU_DATA_CAP_STORE &&
                   rvy_cap_store_dirty_fault(env, pte, first_stage,
                                             use_background ? env->vsstatus
                                                            : env->mstatus)) {
            qemu_log_mask(CPU_LOG_MMU,
                          "%s Translate fail: capability store denied by "
                          "pte.rvy on level %d\n", __func__, i);
            return TRANSLATE_CHERI_FAIL;
#elif defined(TARGET_CHERI) && !defined(TARGET_RISCV32)
        } else if (access_type == MMU_DATA_CAP_STORE && !(pte & PTE_CW)
#if defined(TARGET_CHERI_RISCV_STD_093)
                   && cpu->cfg.ext_svyrg
#endif
        ) {
            /* CW inhibited */
            qemu_log_mask(CPU_LOG_MMU,
                          "%s Translate fail: CW bit not set on level %d\n",
                          __func__, i);
            return TRANSLATE_CHERI_FAIL;
#endif
#if RISCV_PTE_TRAPPY
        } else if (!(pte & PTE_A)) {
            /* PTE not marked as accessed */
            qemu_log_mask(CPU_LOG_MMU, "%s Translate fail: A not set\n",
                          __func__);
            return TRANSLATE_FAIL;
#endif
#if RISCV_PTE_TRAPPY
        } else if ((access_type == MMU_DATA_STORE) && !(pte & PTE_D)) {
            /* PTE not marked as dirty */
            qemu_log_mask(CPU_LOG_MMU, "%s Translate fail: D not set\n",
                          __func__);
            return TRANSLATE_FAIL;
#endif
#if defined(TARGET_CHERI)
#if RISCV_PTE_TRAPPY
        } else if (access_type == MMU_DATA_CAP_STORE && !(pte & PTE_D)) {
            /* PTE not marked as dirty for cap store */
            qemu_log_mask(CPU_LOG_MMU, "%s Translate fail: D not set (cap)\n",
                          __func__);
            return TRANSLATE_FAIL;
#endif
#if defined(TARGET_CHERI_RISCV_V9) && RISCV_PTE_TRAPPY
        } else if (access_type == MMU_DATA_CAP_STORE && !(pte & PTE_CD)) {
            /* CD clear; force the software trap handler to get involved */
            return TRANSLATE_CHERI_FAIL;
#endif
#endif
        } else {
            /* if necessary, set accessed and dirty bits. */
            target_ulong updated_pte = pte | PTE_A;
            switch (access_type) {
#if defined(TARGET_CHERI_RISCV_V9) && !defined(TARGET_RISCV32)
            case MMU_DATA_CAP_STORE:
                updated_pte |= PTE_CD;
                QEMU_FALLTHROUGH;
#endif
            case MMU_DATA_STORE:
                updated_pte |= PTE_D;
                break;
            }

            /* Page table updates need to be atomic with MTTCG enabled */
            if (updated_pte != pte) {
                /*
                 * - if accessed or dirty bits need updating, and the PTE is
                 *   in RAM, then we do so atomically with a compare and swap.
                 * - if the PTE is in IO space or ROM, then it can't be updated
                 *   and we return TRANSLATE_FAIL.
                 * - if the PTE changed by the time we went to update it, then
                 *   it is no longer valid and we must re-walk the page table.
                 */
                MemoryRegion *mr;
                hwaddr l = sizeof(target_ulong), addr1;
                mr = address_space_translate(cs->as, pte_addr,
                    &addr1, &l, false, MEMTXATTRS_UNSPECIFIED);
                if (memory_region_is_ram(mr)) {
                    target_ulong *pte_pa =
                        qemu_map_ram_ptr(mr->ram_block, addr1);
#if TCG_OVERSIZED_GUEST
                    /* MTTCG is not enabled on oversized TCG guests so
                     * page table updates do not need to be atomic */
                    *pte_pa = pte = updated_pte;
#else
                    target_ulong old_pte =
                        qatomic_cmpxchg(pte_pa, pte, updated_pte);
                    if (old_pte != pte) {
                        goto restart;
                    } else {
                        pte = updated_pte;
                    }
#endif
                } else {
                    /* misconfigured PTE in ROM (AD bits are not preset) or
                     * PTE is in IO space and can't be updated atomically */
                    qemu_log_mask(CPU_LOG_MMU,
                                  "%s Translate fail: PTE in IO space\n",
                                  __func__);
                    return TRANSLATE_FAIL;
                }
            }

            /* for superpage mappings, make a fake leaf PTE for the TLB's
               benefit. */
            target_ulong vpn = addr >> PGSHIFT;

#if !defined(TARGET_CHERI_RISCV_V9)
            if (cpu->cfg.ext_svnapot && (pte & PTE_N)) {
                napot_bits = ctzl(ppn) + 1;
                if ((i != (levels - 1)) || (napot_bits != 4)) {
                    return TRANSLATE_FAIL;
                }
            }
#endif

            napot_mask = (1 << napot_bits) - 1;
            *physical = (((ppn & ~napot_mask) | (vpn & napot_mask) |
                          (vpn & (((target_ulong)1 << ptshift) - 1))
                         ) << PGSHIFT) | (addr & ~TARGET_PAGE_MASK);

            /* set permissions on the TLB entry */
            if ((pte & PTE_R) || ((pte & PTE_X) && mxr)) {
                *prot |= PAGE_READ;
            }
            if ((pte & PTE_X)) {
                *prot |= PAGE_EXEC;
            }
            /* add write permission on stores or if the page is already dirty,
               so that we TLB miss on later writes to update the dirty bit.

               This test could be equivalently written as
                 (pte & (PTE_W | PTE_D)) == (PTE_W | PTE_D)
               because MMU_DATA_STORE / MMU_DATA_CAP_STORE accesses will reach
               this point only if PTE_W and PTE_D are both already set prior to
               this get_physical_address call or PTE_W was already set and PTE_D
               has just been set above.
             */
            if ((pte & PTE_W) &&
                ((access_type == MMU_DATA_STORE) ||
                 (access_type == MMU_DATA_CAP_STORE) || (pte & PTE_D))) {
                *prot |= PAGE_WRITE;
            }
#if defined(TARGET_CHERI) && !defined(TARGET_RISCV32)
#if defined(TARGET_CHERI_RISCV_V9)
            if ((pte & PTE_CR) == 0) {
                if ((pte & PTE_CRM) == 0) {
                    *prot |= PAGE_LC_CLEAR;
                } else {
                    *prot |= PAGE_LC_TRAP;
                }
            } else {
                if (pte & PTE_CRM) {
                    /* Cap-loads checked against [SU]GCLG in CCSR using PTE_U */
                    target_ulong gclgmask =
                        (pte & PTE_U) ? SCCSR_UGCLG : SCCSR_SGCLG;
                    bool gclg = (env->sccsr & gclgmask) != 0;
                    bool lclg = (pte & PTE_CRG) != 0;

                    if (gclg != lclg) {
                        *prot |= PAGE_LC_TRAP;
                    }
                }
            }

            /*
             * Flag this TLB entry as requiring a trap on cap-store if either
             * CD or CW is clear, paralleling the existing logic around W and D
             * above.  As with PTE_D, the (CHERI-augmented) TCG TLB logic will
             * translate again during a cap store before actually trapping,
             * giving us an opportunity to set CD.
             */
            if ((pte & (PTE_CD | PTE_CW)) != (PTE_CD | PTE_CW)) {
                *prot |= PAGE_SC_TRAP;
            }
#elif defined(TARGET_CHERI_RISCV_RVY) && !defined(TARGET_RISCV32)
            uint64_t status = use_background ? env->vsstatus : env->mstatus;
            if (riscv_cpu_svyrg_active(env, first_stage, status)) {
                /*
                 * RVY 0.9.10 Section 21.1, Table 66:
                 * "When pte.yr is set to 0, pte.yrg selects the behavior of
                 * capability loads: if pte.yrg is set to 0, the loaded
                 * capability tag is written to rd as zero; if pte.yrg is set
                 * to 1, the load operates as normal. When pte.yr is set to 1,
                 * pte.yrg can be used to trap on capability loads or AMOs
                 * when it does not match the Capability Read Generation value
                 * that is represented by the value of sstatus.UYRG for
                 * userspace pages (pte.u=1) or sstatus.SYRG for kernel pages
                 * (pte.u=0)."
                 */
                if (!(pte & PTE_YR)) {
                    if (!(pte & PTE_YRG)) {
                        *prot |= PAGE_LC_CLEAR;
                    }
                } else {
                    target_ulong xyrg_bit =
                        (pte & PTE_U) ? MSTATUS64_UYRG : MSTATUS64_SYRG;
                    if (!!(pte & PTE_YRG) != !!(status & xyrg_bit)) {
                        *prot |= PAGE_LC_TRAP;
                    }
                }
            } else if (!(pte & PTE_Y)) {
                /*
                 * RVY 0.9.10 Section 19.2, Table 63: "If pte.y=0 then: All
                 * capability loads set the loaded capability tag to zero".
                 */
                *prot |= PAGE_LC_CLEAR;
            }
            if (rvy_cap_store_page_fault(env, pte, first_stage, status)) {
                *prot |= PAGE_SC_TRAP;
            }
#elif defined(TARGET_CHERI_RISCV_STD_093) && !defined(TARGET_RISCV32)
            bool pte_crg = (pte & PTE_CRG);
            bool status_ucrg = (env->mstatus & SSTATUS64_UCRG);
            /* TODO: Probably shouldn't update the TLB if we are trapping */
            if (cpu->cfg.ext_svyrg) {
                if (!(pte & PTE_CW)) {
                    /* CW inhibited */
                    *prot |= PAGE_LC_CLEAR;
                } else if ((pte & PTE_U) && (status_ucrg != pte_crg)) {
                    *prot |= PAGE_LC_TRAP;
                }

                if (!(pte & PTE_CW)) {
                    if (pte_crg) {
                        /*
                         * Page fault or update. Trap for now, when we merge in
                         * upstream with svadu support we will update this.
                         */
                        *prot |= PAGE_SC_TRAP;
                    } else {
                        /* No cw or crg, so trap. */
                        *prot |= PAGE_SC_TRAP;
                    }
                }
            }
#endif
#endif
            return TRANSLATE_SUCCESS;
        }
    }
    qemu_log_mask(CPU_LOG_MMU, "%s Translate fail: fall through?\n", __func__);
    return TRANSLATE_FAIL;
}

static void rvfi_dii_update_mem_addr(CPURISCVState *env,
                                     MMUAccessType access_type, vaddr addr)
{
#if defined(CONFIG_RVFI_DII)
    /*
     * For non-ifetch, we log the mem_addr here to match sail which logs it
     * for all accesses that go down to the physical level (i.e. the ones
     * that passed CHERI and MMU checks) even if they fail then.
     */
    if (access_type != MMU_INST_FETCH) {
        env->rvfi_dii_trace.MEM.rvfi_mem_addr = addr;
        env->rvfi_dii_trace.available_fields |= RVFI_MEM_DATA;
    }
#endif
}

static void raise_mmu_exception(CPURISCVState *env, target_ulong address,
                                MMUAccessType access_type, bool pmp_violation,
#if defined(TARGET_CHERI) && !defined(TARGET_RISCV32)
                                bool cheri_violation,
#endif
                                bool first_stage, bool two_stage,
                                bool two_stage_indirect)
{
    CPUState *cs = env_cpu(env);
    int page_fault_exceptions, vm;
    uint64_t stap_mode;

    if (riscv_cpu_mxl(env) == MXL_RV32) {
        stap_mode = SATP32_MODE;
    } else {
        stap_mode = SATP64_MODE;
    }

    if (first_stage) {
        vm = get_field(env->satp, stap_mode);
    } else {
        vm = get_field(env->hgatp, stap_mode);
    }

    page_fault_exceptions = vm != VM_1_10_MBARE && !pmp_violation;

#if defined(TARGET_CHERI_RISCV_STD_093) && !defined(TARGET_RISCV32)
    /*
     * The 0.9.3 spec also defines both CHERI+normal page fault and reporting
     * a value of 2 for that case. However, detecting both cases requires
     * more invasive changes that will go away once we no longer support 0.9.3.
     */
    env->last_cap_cause = cheri_violation ? 1 : 0;
#endif

    switch (access_type) {
    case MMU_INST_FETCH:
        if (riscv_cpu_virt_enabled(env) && !first_stage) {
            cs->exception_index = RISCV_EXCP_INST_GUEST_PAGE_FAULT;
        } else {
            cs->exception_index = page_fault_exceptions ?
                RISCV_EXCP_INST_PAGE_FAULT : RISCV_EXCP_INST_ACCESS_FAULT;
        }
        break;
    case MMU_DATA_LOAD:
#if defined(TARGET_CHERI)
    case MMU_DATA_CAP_LOAD:
#endif
        if (two_stage && !first_stage) {
            cs->exception_index = RISCV_EXCP_LOAD_GUEST_ACCESS_FAULT;
#if defined(TARGET_CHERI) && !defined(TARGET_RISCV32)
        } else if (cheri_violation) {
#ifdef TARGET_CHERI_RISCV_STD_093
            cs->exception_index = RISCV_EXCP_LOAD_PAGE_FAULT;
#else
            cs->exception_index = RISCV_EXCP_LOAD_CAP_PAGE_FAULT;
#endif
#endif
        } else {
            cs->exception_index = page_fault_exceptions ?
                RISCV_EXCP_LOAD_PAGE_FAULT : RISCV_EXCP_LOAD_ACCESS_FAULT;
        }
        break;
    case MMU_DATA_STORE:
#if defined(TARGET_CHERI)
    case MMU_DATA_CAP_STORE:
#endif
        if (two_stage && !first_stage) {
            cs->exception_index = RISCV_EXCP_STORE_GUEST_AMO_ACCESS_FAULT;
#if defined(TARGET_CHERI) && !defined(TARGET_RISCV32)
        } else if (cheri_violation) {
#ifdef TARGET_CHERI_RISCV_STD_093
            cs->exception_index = RISCV_EXCP_STORE_PAGE_FAULT;
#else
            cs->exception_index = RISCV_EXCP_STORE_AMO_CAP_PAGE_FAULT;
#endif
#endif
        } else {
            cs->exception_index = page_fault_exceptions
                                      ? RISCV_EXCP_STORE_PAGE_FAULT
                                      : RISCV_EXCP_STORE_AMO_ACCESS_FAULT;
        }
        break;
    default:
        g_assert_not_reached();
    }
    if (pmp_violation) {
        /* CHERI and MMU checks passed, so we update mem_addr to match sail. */
        rvfi_dii_update_mem_addr(env, access_type, address);
    }
    env->badaddr = address;
    env->two_stage_lookup = two_stage;
    env->two_stage_indirect_lookup = two_stage_indirect;
}

hwaddr riscv_cpu_get_phys_page_debug(CPUState *cs, vaddr addr)
{
    RISCVCPU *cpu = RISCV_CPU(cs);
    CPURISCVState *env = &cpu->env;
    hwaddr phys_addr;
    int prot;
    int mmu_idx = cpu_mmu_index(&cpu->env, false);

    if (get_physical_address(env, &phys_addr, &prot, addr, NULL, 0, mmu_idx,
                             true, riscv_cpu_virt_enabled(env), true)) {
        return -1;
    }

    if (riscv_cpu_virt_enabled(env)) {
        if (get_physical_address(env, &phys_addr, &prot, phys_addr, NULL,
                                 0, mmu_idx, false, true, true)) {
            return -1;
        }
    }

    return phys_addr & TARGET_PAGE_MASK;
}

void riscv_cpu_do_transaction_failed(CPUState *cs, hwaddr physaddr,
                                     vaddr addr, unsigned size,
                                     MMUAccessType access_type,
                                     int mmu_idx, MemTxAttrs attrs,
                                     MemTxResult response, uintptr_t retaddr)
{
    RISCVCPU *cpu = RISCV_CPU(cs);
    CPURISCVState *env = &cpu->env;

    if (access_type == MMU_DATA_STORE) {
        cs->exception_index = RISCV_EXCP_STORE_AMO_ACCESS_FAULT;
    } else if (access_type == MMU_DATA_LOAD) {
        cs->exception_index = RISCV_EXCP_LOAD_ACCESS_FAULT;
    } else {
        cs->exception_index = RISCV_EXCP_INST_ACCESS_FAULT;
    }

    env->badaddr = addr;
    env->two_stage_lookup = riscv_cpu_virt_enabled(env) ||
                            riscv_cpu_two_stage_lookup(mmu_idx);
    /* CHERI and MMU checks passed, so we update mem_addr to match sail. */
    rvfi_dii_update_mem_addr(env, mmu_idx, addr);
    env->two_stage_indirect_lookup = false;
    cpu_loop_exit_restore(cs, retaddr);
}

void riscv_cpu_do_unaligned_access(CPUState *cs, vaddr addr,
                                   MMUAccessType access_type, int mmu_idx,
                                   uintptr_t retaddr)
{
    RISCVCPU *cpu = RISCV_CPU(cs);
    CPURISCVState *env = &cpu->env;
    switch (access_type) {
    case MMU_INST_FETCH:
        cs->exception_index = RISCV_EXCP_INST_ADDR_MIS;
        break;
    case MMU_DATA_LOAD:
        cs->exception_index = RISCV_EXCP_LOAD_ADDR_MIS;
        break;
    case MMU_DATA_STORE:
        cs->exception_index = RISCV_EXCP_STORE_AMO_ADDR_MIS;
        break;
    default:
        g_assert_not_reached();
    }
    env->badaddr = addr;
    env->two_stage_lookup = riscv_cpu_virt_enabled(env) ||
                            riscv_cpu_two_stage_lookup(mmu_idx);
    env->two_stage_indirect_lookup = false;
    cpu_loop_exit_restore(cs, retaddr);
}

static inline int rvfi_dii_check_addr(CPURISCVState *env, int ret, hwaddr *pa,
                                      vaddr address, int size, int *prot,
                                      MMUAccessType access_type)
{
#ifdef CONFIG_RVFI_DII
    // For RVFI-DII we have to reject all memory accesses outside of the RAM
    // region (even if there is a valid ROM there)
    // However, we still have to allow MMU_INST_FETCH accesess since they are
    // triggered by tb_find().
    if (env->rvfi_dii_have_injected_insn && ret == TRANSLATE_SUCCESS) {
        if (access_type == MMU_INST_FETCH) {
            // Avoid filling the QEMU guest->host TLB with read/write entries
            // for the faked instr fetch translation
            *prot &= PAGE_EXEC;
        } else if (*pa < RVFI_DII_RAM_START ||
                   (*pa + size) > RVFI_DII_RAM_END) {
            if (rvfi_debug_output) {
                fprintf(stderr,
                        "Rejecting memory access to " TARGET_FMT_plx
                        " since it is outside the RVFI-DII range",
                        address);
            }
            qemu_log_mask(CPU_LOG_MMU,
                          "%s Translate fail: va=" TARGET_FMT_plx
                          " pa=" TARGET_FMT_plx
                          " is outside the RVFI-DII range\n",
                          __func__, address, *pa);
            return TRANSLATE_PMP_FAIL;
        }
    }
#endif
    return ret;
}

static void pmu_tlb_fill_incr_ctr(RISCVCPU *cpu, MMUAccessType access_type)
{
    enum riscv_pmu_event_idx pmu_event_type;

    switch (access_type) {
    case MMU_INST_FETCH:
        pmu_event_type = RISCV_PMU_EVENT_CACHE_ITLB_PREFETCH_MISS;
        break;
    case MMU_DATA_LOAD:
        pmu_event_type = RISCV_PMU_EVENT_CACHE_DTLB_READ_MISS;
        break;
    case MMU_DATA_STORE:
        pmu_event_type = RISCV_PMU_EVENT_CACHE_DTLB_WRITE_MISS;
        break;
    default:
        return;
    }

    riscv_pmu_incr_ctr(cpu, pmu_event_type);
}

bool riscv_cpu_tlb_fill(CPUState *cs, vaddr address, int size,
                        MMUAccessType access_type, int mmu_idx,
                        bool probe, uintptr_t retaddr)
{
    RISCVCPU *cpu = RISCV_CPU(cs);
    CPURISCVState *env = &cpu->env;
    vaddr im_address;
    hwaddr pa = 0;
    int prot, prot2, prot_pmp, prot_lc_preserve, prot_sc_preserve;
    bool pmp_violation = false;
    bool first_stage_error = true;
    bool two_stage_lookup = false;
    bool two_stage_indirect_error = false;
    int ret = TRANSLATE_FAIL;
    int mode = mmu_idx;
    /* default TLB page size */
    target_ulong tlb_size = TARGET_PAGE_SIZE;

#if defined(TARGET_CHERI) && !defined(TARGET_RISCV32)
    prot_lc_preserve = PAGE_LC_TRAP | PAGE_LC_CLEAR;
    prot_sc_preserve = PAGE_SC_TRAP;
#else
    prot_lc_preserve = 0;
    prot_sc_preserve = 0;
#endif

    env->guest_phys_fault_addr = 0;

    qemu_log_mask(CPU_LOG_MMU, "%s ad %" VADDR_PRIx " rw %d mmu_idx %d\n",
                  __func__, address, access_type, mmu_idx);

#ifdef TARGET_CHERI
    if (access_type == MMU_INST_FETCH && !probe) {
        const cap_register_t *pcc = _cheri_get_pcc_unchecked(env);
        unsigned min_insn_size = (address == PC_ADDR(env) &&
                                  !riscv_has_ext(env, RVC)) ? 4 : 2;
        if (!pcc->cr_tag) {
            raise_cheri_exception_impl(env, CapEx_TagViolation,
                                       CHERI_EXC_REGNUM_PCC, address, true,
                                       retaddr, CHERI_ACCESS_FETCH);
        } else if (!cap_is_unsealed(pcc)) {
            raise_cheri_exception_impl(env, CapEx_SealViolation,
                                       CHERI_EXC_REGNUM_PCC, address, true,
                                       retaddr, CHERI_ACCESS_FETCH);
        } else if (!cap_has_perms(pcc, CAP_PERM_EXECUTE)) {
            raise_cheri_exception_impl(env, CapEx_PermitExecuteViolation,
                                       CHERI_EXC_REGNUM_PCC, address, true,
                                       retaddr, CHERI_ACCESS_FETCH);
        } else if (!cap_is_in_bounds(pcc, address, min_insn_size)) {
            raise_cheri_exception_impl(env, CapEx_LengthViolation,
                                       CHERI_EXC_REGNUM_PCC, address, true,
                                       retaddr, CHERI_ACCESS_FETCH);
        }
    }
#endif

    /* MPRV does not affect the virtual-machine load/store
       instructions, HLV, HLVX, and HSV. */
    if (riscv_cpu_two_stage_lookup(mmu_idx)) {
        mode = get_field(env->hstatus, HSTATUS_SPVP);
    } else if (mode == PRV_M && access_type != MMU_INST_FETCH &&
               get_field(env->mstatus, MSTATUS_MPRV)) {
        mode = get_field(env->mstatus, MSTATUS_MPP);
        if (riscv_has_ext(env, RVH) && get_field(env->mstatus, MSTATUS_MPV)) {
            two_stage_lookup = true;
        }
    }

    if (riscv_cpu_virt_enabled(env) ||
        ((riscv_cpu_two_stage_lookup(mmu_idx) || two_stage_lookup) &&
         access_type != MMU_INST_FETCH)) {
        /* Two stage lookup */
        ret = get_physical_address(env, &pa, &prot, address,
                                   &env->guest_phys_fault_addr, access_type,
                                   mmu_idx, true, true, false);

        /*
         * A G-stage exception may be triggered during two state lookup.
         * And the env->guest_phys_fault_addr has already been set in
         * get_physical_address().
         */
        if (ret == TRANSLATE_G_STAGE_FAIL) {
            first_stage_error = false;
            two_stage_indirect_error = true;
            access_type = MMU_DATA_LOAD;
        }

        qemu_log_mask(CPU_LOG_MMU,
                      "%s 1st-stage address=%" VADDR_PRIx " ret %d physical "
                      TARGET_FMT_plx " prot %d\n",
                      __func__, address, ret, pa, prot);
        ret = rvfi_dii_check_addr(env, ret, &pa, address, size, &prot, access_type);

        if (ret == TRANSLATE_SUCCESS) {
            /* Second stage lookup */
            im_address = pa;

            ret = get_physical_address(env, &pa, &prot2, im_address, NULL,
                                       access_type, mmu_idx, false, true,
                                       false);

            qemu_log_mask(CPU_LOG_MMU,
                    "%s 2nd-stage address=%" VADDR_PRIx " ret %d physical "
                    TARGET_FMT_plx " prot %d\n",
                    __func__, im_address, ret, pa, prot2);

            /*
             * CHERI's load-side caveats are enforced only on the guest
             * tables at the moment.  Because we are about to AND the two
             * prot words together, *set* both caveats in prot2 so that
             * either bit will be preserved from prot.
             *
             * XXX Eventually we probably want to permit the hypervisor to be
             * able to force tag clearing or trapping.  That probably looks
             * something like this (but details are subject to change):
             *
             *   Host     Guest    Action on tagged load
             *   -------- -------- ---------------------
             *
             *   Clear    _        Clear tag
             *   _        Clear    Clear tag
             *
             *   Accept   Accept   Accept
             *   Accept   Trap     Supervisor (VS/S) fault
             *
             *   Trap     _        Hypervisor (HS) fault
             *
             * The rest of the bits are AND-ed together as before, and
             * get_physical_address already handles the store-side CHERI
             * extensions.
             */
            prot &= prot2 | prot_lc_preserve;

            if (ret == TRANSLATE_SUCCESS) {
                ret = get_physical_address_pmp(env, &prot_pmp, &tlb_size, pa,
                                               size, access_type, mode);

                qemu_log_mask(CPU_LOG_MMU,
                              "%s PMP address=" TARGET_FMT_plx " ret %d prot"
                              " %d tlb_size " TARGET_FMT_lu "\n",
                              __func__, pa, ret, prot_pmp, tlb_size);

                /* PMP has no CHERI permissions; preserve trap/clear */
                prot &= prot_pmp | prot_lc_preserve | prot_sc_preserve;
            }

            if (ret != TRANSLATE_SUCCESS) {
                /*
                 * Guest physical address translation failed, this is a HS
                 * level exception
                 */
                first_stage_error = false;
                env->guest_phys_fault_addr = (im_address |
                                              (address &
                                               (TARGET_PAGE_SIZE - 1))) >> 2;
            }
        }
    } else {
        pmu_tlb_fill_incr_ctr(cpu, access_type);
        /* Single stage lookup */
        ret = get_physical_address(env, &pa, &prot, address, NULL,
                                   access_type, mmu_idx, true, false, false);
        ret = rvfi_dii_check_addr(env, ret, &pa, address, size, &prot, access_type);

        qemu_log_mask(CPU_LOG_MMU,
                      "%s address=%" VADDR_PRIx " ret %d physical "
                      TARGET_FMT_plx " prot %d\n",
                      __func__, address, ret, pa, prot);

        if (ret == TRANSLATE_SUCCESS) {
            ret = get_physical_address_pmp(env, &prot_pmp, &tlb_size, pa,
                                           size, access_type, mode);

            qemu_log_mask(CPU_LOG_MMU,
                          "%s PMP address=" TARGET_FMT_plx " ret %d prot"
                          " %d tlb_size " TARGET_FMT_lu "\n",
                          __func__, pa, ret, prot_pmp, tlb_size);

            /* PMP has no CHERI permissions; preserve trap/clear */
            prot &= prot_pmp | prot_lc_preserve | prot_sc_preserve;
        }
    }

    if (ret == TRANSLATE_PMP_FAIL) {
        pmp_violation = true;
    }

    if (ret == TRANSLATE_SUCCESS) {
        MemTxAttrs attrs = MEMTXATTRS_UNSPECIFIED;
#ifdef TARGET_CHERI
        attrs.tag_setting = access_type == MMU_DATA_CAP_STORE;
#endif
        tlb_set_page_with_attrs(cs, address & ~(tlb_size - 1), pa & ~(tlb_size - 1),
                                attrs, prot, mmu_idx, tlb_size);
        return true;
    } else if (probe) {
        return false;
    } else {
        raise_mmu_exception(env, address, access_type, pmp_violation,
#if defined(TARGET_CHERI) && !defined(TARGET_RISCV32)
                            ret == TRANSLATE_CHERI_FAIL,
#endif
                            first_stage_error,
                            riscv_cpu_virt_enabled(env) ||
                                riscv_cpu_two_stage_lookup(mmu_idx),
                            two_stage_indirect_error);
        cpu_loop_exit_restore(cs, retaddr);
    }

    return true;
}

static target_ulong riscv_transformed_insn(CPURISCVState *env,
                                           target_ulong insn,
                                           target_ulong taddr)
{
    target_ulong xinsn = 0;
    target_ulong access_rs1 = 0, access_imm = 0, access_size = 0;

    /*
     * Only Quadrant 0 and Quadrant 2 of RVC instruction space need to
     * be uncompressed. The Quadrant 1 of RVC instruction space need
     * not be transformed because these instructions won't generate
     * any load/store trap.
     */

    if ((insn & 0x3) != 0x3) {
        /* Transform 16bit instruction into 32bit instruction */
        switch (GET_C_OP(insn)) {
        case OPC_RISC_C_OP_QUAD0: /* Quadrant 0 */
            switch (GET_C_FUNC(insn)) {
            case OPC_RISC_C_FUNC_FLD_LQ:
                if (riscv_cpu_xlen(env) != 128) { /* C.FLD (RV32/64) */
                    xinsn = OPC_RISC_FLD;
                    xinsn = SET_RD(xinsn, GET_C_RS2S(insn));
                    access_rs1 = GET_C_RS1S(insn);
                    access_imm = GET_C_LD_IMM(insn);
                    access_size = 8;
                }
                break;
            case OPC_RISC_C_FUNC_LW: /* C.LW */
                xinsn = OPC_RISC_LW;
                xinsn = SET_RD(xinsn, GET_C_RS2S(insn));
                access_rs1 = GET_C_RS1S(insn);
                access_imm = GET_C_LW_IMM(insn);
                access_size = 4;
                break;
            case OPC_RISC_C_FUNC_FLW_LD:
                if (riscv_cpu_xlen(env) == 32) { /* C.FLW (RV32) */
                    xinsn = OPC_RISC_FLW;
                    xinsn = SET_RD(xinsn, GET_C_RS2S(insn));
                    access_rs1 = GET_C_RS1S(insn);
                    access_imm = GET_C_LW_IMM(insn);
                    access_size = 4;
                } else { /* C.LD (RV64/RV128) */
                    xinsn = OPC_RISC_LD;
                    xinsn = SET_RD(xinsn, GET_C_RS2S(insn));
                    access_rs1 = GET_C_RS1S(insn);
                    access_imm = GET_C_LD_IMM(insn);
                    access_size = 8;
                }
                break;
            case OPC_RISC_C_FUNC_FSD_SQ:
                if (riscv_cpu_xlen(env) != 128) { /* C.FSD (RV32/64) */
                    xinsn = OPC_RISC_FSD;
                    xinsn = SET_RS2(xinsn, GET_C_RS2S(insn));
                    access_rs1 = GET_C_RS1S(insn);
                    access_imm = GET_C_SD_IMM(insn);
                    access_size = 8;
                }
                break;
            case OPC_RISC_C_FUNC_SW: /* C.SW */
                xinsn = OPC_RISC_SW;
                xinsn = SET_RS2(xinsn, GET_C_RS2S(insn));
                access_rs1 = GET_C_RS1S(insn);
                access_imm = GET_C_SW_IMM(insn);
                access_size = 4;
                break;
            case OPC_RISC_C_FUNC_FSW_SD:
                if (riscv_cpu_xlen(env) == 32) { /* C.FSW (RV32) */
                    xinsn = OPC_RISC_FSW;
                    xinsn = SET_RS2(xinsn, GET_C_RS2S(insn));
                    access_rs1 = GET_C_RS1S(insn);
                    access_imm = GET_C_SW_IMM(insn);
                    access_size = 4;
                } else { /* C.SD (RV64/RV128) */
                    xinsn = OPC_RISC_SD;
                    xinsn = SET_RS2(xinsn, GET_C_RS2S(insn));
                    access_rs1 = GET_C_RS1S(insn);
                    access_imm = GET_C_SD_IMM(insn);
                    access_size = 8;
                }
                break;
            default:
                break;
            }
            break;
        case OPC_RISC_C_OP_QUAD2: /* Quadrant 2 */
            switch (GET_C_FUNC(insn)) {
            case OPC_RISC_C_FUNC_FLDSP_LQSP:
                if (riscv_cpu_xlen(env) != 128) { /* C.FLDSP (RV32/64) */
                    xinsn = OPC_RISC_FLD;
                    xinsn = SET_RD(xinsn, GET_C_RD(insn));
                    access_rs1 = 2;
                    access_imm = GET_C_LDSP_IMM(insn);
                    access_size = 8;
                }
                break;
            case OPC_RISC_C_FUNC_LWSP: /* C.LWSP */
                xinsn = OPC_RISC_LW;
                xinsn = SET_RD(xinsn, GET_C_RD(insn));
                access_rs1 = 2;
                access_imm = GET_C_LWSP_IMM(insn);
                access_size = 4;
                break;
            case OPC_RISC_C_FUNC_FLWSP_LDSP:
                if (riscv_cpu_xlen(env) == 32) { /* C.FLWSP (RV32) */
                    xinsn = OPC_RISC_FLW;
                    xinsn = SET_RD(xinsn, GET_C_RD(insn));
                    access_rs1 = 2;
                    access_imm = GET_C_LWSP_IMM(insn);
                    access_size = 4;
                } else { /* C.LDSP (RV64/RV128) */
                    xinsn = OPC_RISC_LD;
                    xinsn = SET_RD(xinsn, GET_C_RD(insn));
                    access_rs1 = 2;
                    access_imm = GET_C_LDSP_IMM(insn);
                    access_size = 8;
                }
                break;
            case OPC_RISC_C_FUNC_FSDSP_SQSP:
                if (riscv_cpu_xlen(env) != 128) { /* C.FSDSP (RV32/64) */
                    xinsn = OPC_RISC_FSD;
                    xinsn = SET_RS2(xinsn, GET_C_RS2(insn));
                    access_rs1 = 2;
                    access_imm = GET_C_SDSP_IMM(insn);
                    access_size = 8;
                }
                break;
            case OPC_RISC_C_FUNC_SWSP: /* C.SWSP */
                xinsn = OPC_RISC_SW;
                xinsn = SET_RS2(xinsn, GET_C_RS2(insn));
                access_rs1 = 2;
                access_imm = GET_C_SWSP_IMM(insn);
                access_size = 4;
                break;
            case 7:
                if (riscv_cpu_xlen(env) == 32) { /* C.FSWSP (RV32) */
                    xinsn = OPC_RISC_FSW;
                    xinsn = SET_RS2(xinsn, GET_C_RS2(insn));
                    access_rs1 = 2;
                    access_imm = GET_C_SWSP_IMM(insn);
                    access_size = 4;
                } else { /* C.SDSP (RV64/RV128) */
                    xinsn = OPC_RISC_SD;
                    xinsn = SET_RS2(xinsn, GET_C_RS2(insn));
                    access_rs1 = 2;
                    access_imm = GET_C_SDSP_IMM(insn);
                    access_size = 8;
                }
                break;
            default:
                break;
            }
            break;
        default:
            break;
        }

        /*
         * Clear Bit1 of transformed instruction to indicate that
         * original insruction was a 16bit instruction
         */
        xinsn &= ~((target_ulong)0x2);
    } else {
        /* Transform 32bit (or wider) instructions */
        switch (MASK_OP_MAJOR(insn)) {
        case OPC_RISC_ATOMIC:
            xinsn = insn;
            access_rs1 = GET_RS1(insn);
            access_size = 1 << GET_FUNCT3(insn);
            break;
        case OPC_RISC_LOAD:
        case OPC_RISC_FP_LOAD:
            xinsn = SET_I_IMM(insn, 0);
            access_rs1 = GET_RS1(insn);
            access_imm = GET_IMM(insn);
            access_size = 1 << GET_FUNCT3(insn);
            break;
        case OPC_RISC_STORE:
        case OPC_RISC_FP_STORE:
            xinsn = SET_S_IMM(insn, 0);
            access_rs1 = GET_RS1(insn);
            access_imm = GET_STORE_IMM(insn);
            access_size = 1 << GET_FUNCT3(insn);
            break;
        case OPC_RISC_SYSTEM:
            if (MASK_OP_SYSTEM(insn) == OPC_RISC_HLVHSV) {
                xinsn = insn;
                access_rs1 = GET_RS1(insn);
                access_size = 1 << ((GET_FUNCT7(insn) >> 1) & 0x3);
                access_size = 1 << access_size;
            }
            break;
        default:
            break;
        }
    }

    if (access_size) {
        xinsn = SET_RS1(xinsn, (taddr - (gpr_int_value(env, access_rs1) +
                                         access_imm)) & (access_size - 1));
    }

    return xinsn;
}
#endif /* !CONFIG_USER_ONLY */

#ifdef TARGET_CHERI
/* TODO(am2419): do we log PCC as a changed register? */
#define riscv_update_pc_for_exc_handler(env, src_cap, new_pc)           \
    do {                                                                \
        cheri_update_pcc_for_exc_handler(&env->pcc, src_cap, new_pc);   \
        qemu_log_instr_dbg_cap(env, "PCC", &env->pcc);                  \
    } while (false)
#else
/*
 * TODO(am2419): We don't have a register ID for pc, move to a separate
 * logging helper that maps hwreg id to names for extra registers.
 * TODO(am2419): do we log PCC as a changed register?
 */
#define riscv_update_pc_for_exc_handler(env, src_cap, new_pc)                  \
    do {                                                                       \
        riscv_update_pc(env, new_pc, env->xl,                                  \
                        /*can_be_unrepresentable=*/true);                      \
        qemu_log_instr_dbg_reg(env, "pc", new_pc);                             \
    } while (false)
#endif /* TARGET_CHERI */

/*
 * Handle Traps
 *
 * Adapted from Spike's processor_t::take_trap.
 *
 */
void riscv_cpu_do_interrupt(CPUState *cs)
{
#if !defined(CONFIG_USER_ONLY)

    RISCVCPU *cpu = RISCV_CPU(cs);
    CPURISCVState *env = &cpu->env;
    bool write_gva = false;
    tcg_debug_assert(pc_is_current(env));
    uint64_t s;

    /* cs->exception is 32-bits wide unlike mcause which is XLEN-bits wide
     * so we mask off the MSB and separate into trap type and cause.
     */
    bool async = !!(cs->exception_index & RISCV_EXCP_INT_FLAG);
    target_ulong cause = cs->exception_index & RISCV_EXCP_INT_MASK;
    uint64_t deleg = async ? env->mideleg : env->medeleg;
    target_ulong tval = 0;
    target_ulong tinst = 0;
    target_ulong htval = 0;
    target_ulong mtval2 = 0;
#ifdef TARGET_CHERI_RISCV_STD_093
    target_ulong cheri_exc_info = 0;
#endif

    if  (cause == RISCV_EXCP_SEMIHOST) {
        do_common_semihosting(cs);
        riscv_update_pc(env, PC_ADDR(env) + 4, env->xl,
                        /*can_be_unrepresentable=*/false);
        return;
    }

    if (!async) {
        /* set tval to badaddr for traps with address information */
        switch (cause) {
        case RISCV_EXCP_LOAD_GUEST_ACCESS_FAULT:
        case RISCV_EXCP_STORE_GUEST_AMO_ACCESS_FAULT:
        case RISCV_EXCP_LOAD_ADDR_MIS:
        case RISCV_EXCP_STORE_AMO_ADDR_MIS:
        case RISCV_EXCP_LOAD_ACCESS_FAULT:
        case RISCV_EXCP_STORE_AMO_ACCESS_FAULT:
        case RISCV_EXCP_LOAD_PAGE_FAULT:
        case RISCV_EXCP_STORE_PAGE_FAULT:
#if defined(TARGET_CHERI_RISCV_RVY) ||                                         \
    (defined(TARGET_CHERI_RISCV_V9) && !defined(TARGET_RISCV32))
        case RISCV_EXCP_LOAD_CAP_PAGE_FAULT:
        case RISCV_EXCP_STORE_AMO_CAP_PAGE_FAULT:
#endif
            write_gva = env->two_stage_lookup;
            tval = env->badaddr;
            if (env->two_stage_indirect_lookup) {
                /*
                 * special pseudoinstruction for G-stage fault taken while
                 * doing VS-stage page table walk.
                 */
                tinst = (riscv_cpu_xlen(env) == 32) ? 0x00002000 : 0x00003000;
            } else {
                /*
                 * The "Addr. Offset" field in transformed instruction is
                 * non-zero only for misaligned access.
                 */
                tinst = riscv_transformed_insn(env, env->bins, tval);
            }
            break;
        case RISCV_EXCP_INST_GUEST_PAGE_FAULT:
        case RISCV_EXCP_INST_ADDR_MIS:
        case RISCV_EXCP_INST_ACCESS_FAULT:
        case RISCV_EXCP_INST_PAGE_FAULT:
            write_gva = env->two_stage_lookup;
            tval = env->badaddr;
            if (env->two_stage_indirect_lookup) {
                /*
                 * special pseudoinstruction for G-stage fault taken while
                 * doing VS-stage page table walk.
                 */
                tinst = (riscv_cpu_xlen(env) == 32) ? 0x00002000 : 0x00003000;
            }
            break;
        case RISCV_EXCP_ILLEGAL_INST:
        case RISCV_EXCP_VIRT_INSTRUCTION_FAULT:
            tval = env->bins;
            break;
#ifdef TARGET_CHERI
#if defined(TARGET_CHERI_RISCV_RVY)
        case RISCV_EXCP_CHERI_INST:
        case RISCV_EXCP_CHERI_LOAD:
        case RISCV_EXCP_CHERI_STORE:
#else
        case RISCV_EXCP_CHERI:
#endif
            qemu_log_instr_or_mask_msg(
                env, CPU_LOG_INT, "Got CHERI trap %s, caused by register %d\n",
                cheri_cause_str(env->last_cap_cause), env->last_cap_index);
            tcg_debug_assert(env->last_cap_cause < 32);
            tcg_debug_assert(env->last_cap_index < 64);
#if defined(TARGET_CHERI_RISCV_RVY)
            tval = env->badaddr;
#elif defined(TARGET_CHERI_RISCV_STD_093)
            /* Older versions of the standard used the tval2 CSRs */
            tcg_debug_assert(env->last_cap_type <= CapEx093_Type_Last);
            /* Remap cap causes to the 0.9.3 values. */
            cheri_exc_info = cheri093_cap_cause(env->last_cap_cause);
            tcg_debug_assert(cheri_exc_info <= CapEx093_Last);
            cheri_exc_info |= env->last_cap_type << 16;
            env->last_cap_type = CapEx093_Type_None;
#else
            /* ISAv9 does not report the address, but instead cap cause+reg. */
            tval = env->last_cap_cause | env->last_cap_index << 5;
#endif
            env->last_cap_cause = -1;
            env->last_cap_index = -1;
            break;
#endif
        default:
            break;
        }
        /* ecall is dispatched as one cause so translate based on mode */
        if (cause == RISCV_EXCP_U_ECALL) {
            assert(env->priv <= 3);

            if (env->priv == PRV_M) {
                cause = RISCV_EXCP_M_ECALL;
            } else if (env->priv == PRV_S && riscv_cpu_virt_enabled(env)) {
                cause = RISCV_EXCP_VS_ECALL;
            } else if (env->priv == PRV_S && !riscv_cpu_virt_enabled(env)) {
                cause = RISCV_EXCP_S_ECALL;
            } else if (env->priv == PRV_U) {
                cause = RISCV_EXCP_U_ECALL;
            }
        }
    }

    trace_riscv_trap(env->mhartid, async, cause, PC_ADDR(env), tval,
                     riscv_cpu_get_trap_name(cause, async));

    qemu_log_mask(CPU_LOG_INT,
                  "%s: hart:"TARGET_FMT_ld", async:%d, cause:"TARGET_FMT_lx", "
                  "epc:0x"TARGET_FMT_lx", tval:0x"TARGET_FMT_lx", desc=%s\n",
                  __func__, env->mhartid, async, cause, PC_ADDR(env), tval,
                  riscv_cpu_get_trap_name(cause, async));

    if (env->priv <= PRV_S &&
            cause < 64 && ((deleg >> cause) & 1)) {
        /* handle the trap in S-mode */
        if (riscv_has_ext(env, RVH)) {
            uint64_t hdeleg = async ? env->hideleg : env->hedeleg;

            if (riscv_cpu_virt_enabled(env) && ((hdeleg >> cause) & 1)) {
                /* Trap to VS mode */
                /*
                 * See if we need to adjust cause. Yes if its VS mode interrupt
                 * no if hypervisor has delegated one of hs mode's interrupt
                 */
                if (cause == IRQ_VS_TIMER || cause == IRQ_VS_SOFT ||
                    cause == IRQ_VS_EXT) {
                    cause = cause - 1;
                }
                write_gva = false;
            } else if (riscv_cpu_virt_enabled(env)) {
                /* Trap into HS mode, from virt */
                riscv_cpu_swap_hypervisor_regs(env, /*hs_mode_trap*/true);
                env->hstatus = set_field(env->hstatus, HSTATUS_SPVP,
                                         env->priv);
                env->hstatus = set_field(env->hstatus, HSTATUS_SPV,
                                         riscv_cpu_virt_enabled(env));


                htval = env->guest_phys_fault_addr;

                riscv_cpu_set_virt_enabled(env, 0);
            } else {
                /* Trap into HS mode */
                env->hstatus = set_field(env->hstatus, HSTATUS_SPV, false);
                htval = env->guest_phys_fault_addr;
            }
            env->hstatus = set_field(env->hstatus, HSTATUS_GVA, write_gva);
        }
        riscv_log_instr_csr_changed(env, CSR_HSTATUS);

        s = env->mstatus;
        s = set_field(s, MSTATUS_SPIE, get_field(s, MSTATUS_SIE));
        s = set_field(s, MSTATUS_SPP, env->priv);
        s = set_field(s, MSTATUS_SIE, 0);
        env->mstatus = s;
        riscv_log_instr_csr_changed(env, CSR_MSTATUS);
        env->scause = cause | ((target_ulong)async << (TARGET_LONG_BITS - 1));
        riscv_log_instr_csr_changed(env, CSR_SCAUSE);

        COPY_SPECIAL_REG(env, sepc, sepcc, pc, pcc);
        riscv_log_instr_csr_changed(env, CSR_SEPC);

        env->stval = tval;
        riscv_log_instr_csr_changed(env, CSR_STVAL);
        env->htval = htval;
        env->htinst = tinst;
        riscv_log_instr_csr_changed(env, CSR_HTVAL);

#ifdef TARGET_CHERI_RISCV_STD_093
        if (cause == RISCV_EXCP_CHERI) {
            env->stval2 = cheri_exc_info;
            riscv_log_instr_csr_changed(env, CSR_STVAL2);
        } else if (cause == RISCV_EXCP_LOAD_PAGE_FAULT ||
                   cause == RISCV_EXCP_STORE_PAGE_FAULT) {
            /* 0.9.3 reports 0/1/2 in mtval2 to report CHERI page faults */
            assert(env->last_cap_cause == 0 || env->last_cap_cause == 1);
            env->stval2 = env->last_cap_cause;
        }
#endif

        target_ulong stvec = GET_SPECIAL_REG_ADDR(env, stvec, stvecc);
        target_ulong new_pc = (stvec >> 2 << 2) +
            ((async && (stvec & 3) == 1) ? cause * 4 : 0);
        riscv_update_pc_for_exc_handler(env, &env->stvecc, new_pc);
        riscv_cpu_set_mode(env, PRV_S);
    } else {
        /* handle the trap in M-mode */
        if (riscv_has_ext(env, RVH)) {
            if (riscv_cpu_virt_enabled(env)) {
                riscv_cpu_swap_hypervisor_regs(env, /*hs_mode_trap*/false);
            }
            env->mstatus = set_field(env->mstatus, MSTATUS_MPV,
                                     riscv_cpu_virt_enabled(env));
            if (riscv_cpu_virt_enabled(env) && tval) {
                env->mstatus = set_field(env->mstatus, MSTATUS_GVA, 1);
            }

            mtval2 = env->guest_phys_fault_addr;

            /* Trapping to M mode, virt is disabled */
            riscv_cpu_set_virt_enabled(env, 0);
        }

        s = env->mstatus;
        s = set_field(s, MSTATUS_MPIE, get_field(s, MSTATUS_MIE));
        s = set_field(s, MSTATUS_MPP, env->priv);
        s = set_field(s, MSTATUS_MIE, 0);
        env->mstatus = s;
        riscv_log_instr_csr_changed(env, CSR_MSTATUS);
        env->mcause = cause | ~(((target_ulong)-1) >> async);
        riscv_log_instr_csr_changed(env, CSR_MCAUSE);

        COPY_SPECIAL_REG(env, mepc, mepcc, pc, pcc);
        riscv_log_instr_csr_changed(env, CSR_MEPC);

        env->mtval = tval;
        riscv_log_instr_csr_changed(env, CSR_MTVAL);
        env->mtval2 = mtval2;
        env->mtinst = tinst;
#ifdef TARGET_CHERI_RISCV_STD_093
        /*
         * We do not set the mtval2 to guest_phys_fault_add in the
         * cheri exception case and report cause/type instead.
         */
        if (cause == RISCV_EXCP_CHERI) {
            env->mtval2 = cheri_exc_info;
        } else if (cause == RISCV_EXCP_LOAD_PAGE_FAULT ||
                   cause == RISCV_EXCP_STORE_PAGE_FAULT) {
            /* 0.9.3 reports 0/1/2 in mtval2 to report CHERI page faults */
            assert(env->last_cap_cause == 0 || env->last_cap_cause == 1);
            env->mtval2 = env->last_cap_cause;
        }
#endif
        riscv_log_instr_csr_changed(env, CSR_MTVAL2);

        target_ulong mtvec = GET_SPECIAL_REG_ADDR(env, mtvec, mtvecc);
        target_ulong new_pc = (mtvec >> 2 << 2) +
            ((async && (mtvec & 3) == 1) ? cause * 4 : 0);

        /*
         * This checks that the exception handler is at the same address that
         * caused the exception and the exception is related to reading an
         * instruction. We know up front that going into the handler will
         * trigger the same exception again.
         */
        if ((cause == RISCV_EXCP_INST_ACCESS_FAULT ||
             cause == RISCV_EXCP_ILLEGAL_INST) &&
#ifdef CONFIG_RVFI_DII
            !rvfi_dii_enabled() &&
#endif
#ifdef TARGET_CHERI
            cap_exactly_equal(&env->pcc, &env->mtvecc)) {
#else
            (env->pc == new_pc)) {
#endif
            error_report("*** infinite exception loop detected ***");
            exit(EXIT_FAILURE);
        }

        riscv_update_pc_for_exc_handler(env, &env->mtvecc, new_pc);
        riscv_cpu_set_mode(env, PRV_M);
    }

#ifdef CONFIG_TCG_LOG_INSTR
    if (qemu_log_instr_enabled(env)) {
        if (async) {
            qemu_log_instr_interrupt(env, cause,
                GET_SPECIAL_REG_ADDR(env, pc, pcc));
        } else {
            qemu_log_instr_exception(env, cause,
                GET_SPECIAL_REG_ADDR(env, pc, pcc), tval);
        }
    }
#endif

#ifdef CONFIG_RVFI_DII
    if (unlikely(env->rvfi_dii_have_injected_insn)) {
        qemu_log_mask(CPU_LOG_INT, "%s: Got real exception %d\n", __func__,
                      cs->exception_index);
        env->rvfi_dii_trace.INST.rvfi_trap = true;
        rvfi_dii_communicate(env_cpu(env), env, true);
    }
#endif
    /* NOTE: it is not necessary to yield load reservations here. It is only
     * necessary for an SC from "another hart" to cause a load reservation
     * to be yielded. Refer to the memory consistency model section of the
     * RISC-V ISA Specification.
     */

    env->two_stage_lookup = false;
    env->two_stage_indirect_lookup = false;
#endif
    cs->exception_index = RISCV_EXCP_NONE; /* mark handled to qemu */
}

#ifdef TARGET_CHERI
void update_special_register(CPURISCVState *env, cap_register_t *scr,
                             const char *name, target_ulong new_value)
{
    /* The new behaviour is that SCR updates affect the address. */
    target_ulong new_cursor = new_value;
    if (!CHERI_NO_RELOCATION(env)) {
        /*
         * Legacy behaviour: with relocation enabled, updates to the SCRs update
         * the offset since updates to the architectural PC affect offset:
         * This shall be equivalent to a CSetOffset instruction, but with any
         * exception condition instead just clearing the tag of the SCR.
         */
        target_ulong current_offset = cap_get_offset(scr);
        target_ulong diff = new_value - current_offset;
        new_cursor = cap_get_cursor(scr) + diff;
    }

    if (!cap_is_unsealed(scr)) {
        error_report("Attempting to modify sealed %s: " PRINT_CAP_FMTSTR "\r\n",
                     name, PRINT_CAP_ARGS(scr));
        qemu_log_instr_extra(env, "Attempting to modify sealed %s: "
            PRINT_CAP_FMTSTR "\n", name, PRINT_CAP_ARGS(scr));
        // Clear the tag bit and update the cursor:
        cap_mark_unrepresentable(new_cursor, scr);
    } else if (!is_representable_cap_with_addr(scr, new_cursor)) {
        error_report(
            "Attempting to set unrepresentable cursor (0x" TARGET_FMT_lx
            ") on %s: " PRINT_CAP_FMTSTR "\r\n",
            new_cursor, name, PRINT_CAP_ARGS(scr));
        qemu_log_instr_extra(env, "Attempting to set unrepresentable cursor (0x"
            TARGET_FMT_lx ") on %s: " PRINT_CAP_FMTSTR "\r\n", new_cursor,
            name, PRINT_CAP_ARGS(scr));
        cap_mark_unrepresentable(new_cursor, scr);
    } else {
        scr->_cr_cursor = new_cursor;
    }
}
#endif

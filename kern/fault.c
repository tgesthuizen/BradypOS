#include <kern/debug.h>
#include <kern/fault.h>
#include <kern/hardware.h>
#include <kern/memory.h>
#include <kern/mpu.h>
#include <kern/platform.h>
#include <kern/softirq.h>
#include <kern/thread.h>
#include <l4/ipc.h>
#include <l4/thread.h>
#include <l4/utcb.h>
#include <stddef.h>

/* EXC_RETURN bits on ARMv6-M (RP2040): bit 2 = SPSEL (0=MSP, 1=PSP),
 * bit 3 = Mode (0=Handler, 1=Thread). See kern/memory.c history and
 * ARM DDI0419E B1.5.8. */
#define EXC_RETURN_SPSEL_BIT 2
#define EXC_RETURN_MODE_BIT 3

/* L4 X.2 §7.3 (p. 82) pagefault message tag: u=2, t=0, flags=0; the
 * label field (bits 16..31) carries -2 in its top 12 bits (bits 20..31
 * = 0xFFE) and the fault reason rwx in bits 16..19 (r=bit 18, w=bit 17,
 * x=bit 16 -- the same bit order as fpage rights, so the L4 rights
 * constants can be shifted into place directly). */
#define PAGEFAULT_LABEL_TOP 0xFFEu

static unsigned pagefault_tag(unsigned rwx)
{
    return (PAGEFAULT_LABEL_TOP << 20) | ((rwx & 0x7u) << 16) | 2u /* u */;
}

/* --- Thumb-1 load/store decoder ---------------------------------------
 *
 * ARMv6-M has no fault-address register, so the address of a faulting
 * data access is recovered by decoding the faulting instruction. All
 * Thumb-1 load/store forms are covered; r4-r11 (not stacked by
 * hardware) are taken from the isr_hardfault wrapper's save block.
 * Anything undecodable returns false and the caller kills the thread.
 */

struct decode_ctx
{
    const unsigned *frame; /* stacked r0-r3, r12, lr, pc, xPSR */
    const unsigned *saved; /* {r8, r9, r10, r11, r4, r5, r6, r7} */
    unsigned sp;           /* SP before exception entry */
    unsigned pc;           /* faulting instruction address */
};

static unsigned decode_reg(const struct decode_ctx *ctx, unsigned n)
{
    if (n < 4)
        return ctx->frame[n];
    if (n < 8)
        return ctx->saved[4 + (n - 4)];
    if (n < 12)
        return ctx->saved[n - 8];
    switch (n)
    {
    case 12:
        return ctx->frame[THREAD_CTX_STACK_R12];
    case 13:
        return ctx->sp;
    case 14:
        return ctx->frame[THREAD_CTX_STACK_LR];
    default:
        return ctx->pc + 4;
    }
}

static bool decode_data_access(const struct decode_ctx *ctx, unsigned instr,
                               unsigned *addr_out, bool *write_out)
{
    /* Load/store register offset: 0101 op Rm Rn Rt
     * (op: 0=STR, 1=STRH, 2=STRB, 3=LDRSB, 4=LDR, 5=LDRH, 6=LDRB,
     * 7=LDRSH). */
    if ((instr & 0xF000) == 0x5000)
    {
        const unsigned op = (instr >> 9) & 0x7;
        const unsigned rm = (instr >> 6) & 0x7;
        const unsigned rn = (instr >> 3) & 0x7;
        *write_out = op <= 2;
        *addr_out = decode_reg(ctx, rn) + decode_reg(ctx, rm);
        return true;
    }

    switch (instr >> 11)
    {
    case 0b01100: /* STR (immediate, word) */
    case 0b01101: /* LDR (immediate, word) */
    case 0b01110: /* STRB (immediate) */
    case 0b01111: /* LDRB (immediate) */
    case 0b10000: /* STRH (immediate) */
    case 0b10001: /* LDRH (immediate) */
    {
        static const unsigned char scales[6] = {2, 2, 0, 0, 1, 1};
        static const bool writes[6] = {true, false, true, false, true, false};
        const unsigned idx = (instr >> 11) - 0b01100;
        const unsigned imm = (instr >> 6) & 0x1F;
        const unsigned rn = (instr >> 3) & 0x7;
        *write_out = writes[idx];
        *addr_out = decode_reg(ctx, rn) + (imm << scales[idx]);
        return true;
    }
    case 0b10010: /* STR (SP-relative) */
    case 0b10011: /* LDR (SP-relative) */
    {
        const unsigned imm = instr & 0xFF;
        *write_out = (instr >> 11) == 0b10010;
        *addr_out = ctx->sp + (imm << 2);
        return true;
    }
    case 0b01001: /* LDR (literal) */
    {
        const unsigned imm = instr & 0xFF;
        *write_out = false;
        *addr_out = ((ctx->pc + 4) & ~3u) + (imm << 2);
        return true;
    }
    case 0b11000: /* STMIA */
    case 0b11001: /* LDMIA */
    {
        const unsigned reglist = instr & 0xFF;
        if (reglist == 0)
            return false;
        const unsigned rn = (instr >> 8) & 0x7;
        *write_out = (instr >> 11) == 0b11000;
        /* IA transfers map the lowest-numbered register to the lowest
         * address (Rn), so the first access -- the best single
         * approximation of the faulting sub-access -- is at Rn. */
        *addr_out = decode_reg(ctx, rn);
        return true;
    }
    default:
        break;
    }

    /* PUSH: 1011 010 M reglist (STMDB sp!, LR included when M=1). */
    if ((instr & 0xFE00) == 0xB400)
    {
        const unsigned reglist = instr & 0xFF;
        const unsigned count =
            (unsigned)__builtin_popcount(reglist) + ((instr >> 8) & 1u);
        *write_out = true;
        *addr_out = ctx->sp - 4u * count;
        return true;
    }
    /* POP: 1011 110 M reglist (LDMIA sp!). */
    if ((instr & 0xFE00) == 0xBC00)
    {
        *write_out = false;
        *addr_out = ctx->sp;
        return true;
    }
    return false;
}

bool fault_classify(struct tcb_t *tcb, const unsigned *frame,
                    const unsigned *saved_r4_r11, struct fault_info *out)
{
    const unsigned pc = frame[THREAD_CTX_STACK_PC] & ~1u;
    const struct as_mapping *const mapping = as_find_mapping(tcb->as, pc);
    if (mapping == NULL || (mapping->rights & L4_executable) == 0)
    {
        /* The instruction fetch itself faulted: PC is not executable
         * in this address space (unmapped or XN). The stacked PC is
         * the faulting address. */
        out->address = pc;
        out->ip = pc;
        out->rwx = L4_executable;
        return true;
    }

    /* The fetch was legal, so a data access of the instruction at PC
     * faulted. Decode it to recover the address and access type. */
    const struct decode_ctx ctx = {
        .frame = frame,
        .saved = saved_r4_r11,
        /* Exception entry decremented SP by 0x20 (plus 4 when the
         * pre-exception SP was not 8-byte aligned, recorded in the
         * stacked xPSR bit 9). */
        .sp = (unsigned)frame + 0x20 +
              (((frame[THREAD_CTX_STACK_PSR] >> 9) & 1u) ? 4u : 0u),
        .pc = pc,
    };
    const unsigned instr = *(volatile unsigned short *)pc;
    bool write;
    unsigned addr;
    if (!decode_data_access(&ctx, instr, &addr, &write))
        return false;
    out->address = addr;
    out->ip = pc;
    out->rwx = write ? L4_writable : L4_readable;
    return true;
}

/* --- HardFault handler ------------------------------------------------- */

static __attribute__((used)) void critical_fault(unsigned exc_return,
                                                 unsigned *faulted_sp,
                                                 bool uses_psp,
                                                 bool fault_in_thread_mode)
{
    dbg_printf(
        "Context stored to %s\n"
        "mode:\t%s\n"
        "SP:\t0x%08x\n"
        "PSR:\t0x%08x\n"
        "r0:\t0x%08x\n"
        "r1:\t0x%08x\n"
        "r2:\t0x%08x\n"
        "r3:\t0x%08x\n"
        "r12:\t0x%08x\n"
        "lr:\t0x%08x\n"
        "pc:\t0x%08x\n",
        uses_psp ? "PSP" : "MSP", fault_in_thread_mode ? "thread" : "handler",
        (unsigned)faulted_sp, faulted_sp[THREAD_CTX_STACK_PSR],
        faulted_sp[THREAD_CTX_STACK_R0], faulted_sp[THREAD_CTX_STACK_R1],
        faulted_sp[THREAD_CTX_STACK_R2], faulted_sp[THREAD_CTX_STACK_R3],
        faulted_sp[THREAD_CTX_STACK_R12], faulted_sp[THREAD_CTX_STACK_LR],
        faulted_sp[THREAD_CTX_STACK_PC]);
    (void)exc_return;
    panic("!!! PANIC: Hardfault triggered\n");
}

/* Called only from the isr_hardfault wrapper below (asm `bl`,
 * invisible to the compiler): static + used so LTO builds keep it
 * (see kern/include/kern/fault.h). */
static __attribute__((used)) void __isr_hardfault(unsigned exc_return,
                                                  const unsigned *saved_r4_r11)
{
    dbg_log(DBG_INTERRUPT, "Executing HardFault\n");

    const bool fault_in_thread_mode =
        (exc_return & (1 << EXC_RETURN_MODE_BIT)) != 0;
    const bool uses_psp = (exc_return & (1 << EXC_RETURN_SPSEL_BIT)) != 0;
    unsigned *const faulted_sp = uses_psp ? get_psp() : get_msp();

    if (fault_in_thread_mode)
    {
        struct tcb_t *const current_thread = get_current_thread();
        if (current_thread != NULL &&
            L4_thread_no(current_thread->global_id) >= L4_USER_THREAD_START)
        {
            if (L4_thread_no(current_thread->global_id) == L4_USER_THREAD_START)
            {
                panic("The root thread died!\n");
            }
            /* Threads of privileged address spaces (the root task's
             * AS) belong to the trusted computing base; a fault there
             * is a kernel bug, not a protectable user fault. Without an
             * MPU there are no protectable faults either: keep the
             * pre-MPU kill behavior. */
            if (mpu_present() && current_thread->as != NULL &&
                !current_thread->as->privileged)
            {
                struct tcb_t *const pager =
                    find_thread_by_global_id(current_thread->pager);
                struct fault_info info;
                if (pager != NULL && pager != current_thread &&
                    fault_classify(current_thread, faulted_sp, saved_r4_r11,
                                   &info))
                {
                    /* Generate the pagefault IPC to the pager
                     * (L4 X.2 §7.3): write the message into the
                     * thread's UTCB and park the thread as a blocked
                     * sender to its pager. The regular IPC machinery
                     * delivers the message when the pager next
                     * receives, and the pager's map/grant reply
                     * resolves the fault and resumes the thread. */
                    L4_utcb_t *const utcb = current_thread->utcb;
                    utcb->mr[0] = pagefault_tag(info.rwx);
                    utcb->mr[1] = info.address;
                    utcb->mr[2] = info.ip;
                    current_thread->fault_ipc = true;
                    current_thread->ipc_from = pager->global_id;
                    set_thread_state(current_thread, TS_SEND_BLOCKED);
                    dbg_log(DBG_INTERRUPT,
                            "Pagefault in thread %#08x at %#08x (addr "
                            "%#08x, rwx %u), notifying pager %#08x\n",
                            current_thread->global_id, info.ip, info.address,
                            info.rwx, pager->global_id);
                    /* If the pager is already blocked in receive,
                     * deliver the message from the kernel thread
                     * (softirq); otherwise the pager's next receive
                     * finds the parked sender through the regular
                     * partner walk. */
                    softirq_schedule(SIRQ_PAGEFAULT);
                    request_reschedule(NULL);
                    return;
                }
            }

            /* No pager, or the fault could not be classified: kill the
             * thread (pre-MPU behavior). */
            dbg_log(DBG_INTERRUPT,
                    "Hardfault in user thread %#08x, killing it\n",
                    current_thread->global_id);
            delete_thread(current_thread);
            request_reschedule(NULL);
            return;
        }
    }

    critical_fault(exc_return, faulted_sp, uses_psp, fault_in_thread_mode);
}

/* Naked wrapper: saves r4-r11 (not stacked by hardware, but needed by
 * the fault-address decoder) and the user's r9 (GOT base), switches to
 * the kernel GOT, and calls the C handler. The layout of the save block
 * passed to __isr_hardfault is {r8, r9, r10, r11, r4, r5, r6, r7}
 * followed by the user r9 and EXC_RETURN. Returns via the stacked
 * EXC_RETURN; when the handler parked or deleted the faulting thread, a
 * PendSV requested by the handler preempts the exception return before
 * any faulting instruction re-executes. */
__attribute__((naked)) void isr_hardfault()
{
    asm("movs r0, r9\n\t"
        "movs r1, lr\n\t"
        "push {r0, r1}\n\t"
        "push {r4-r7}\n\t"
        "movs r4, r8\n\t"
        "movs r5, r9\n\t"
        "movs r6, r10\n\t"
        "movs r7, r11\n\t"
        "push {r4-r7}\n\t"
        "ldr r0, =" KERN_STACK_REGION_BASE_STR "\n\t"
        "ldr r0, [r0]\n\t"
        "movs r9, r0\n\t"
        "movs r0, r1\n\t"
        "movs r1, sp\n\t"
        "bl __isr_hardfault\n\t"
        "pop {r4-r7}\n\t"
        "movs r8, r4\n\t"
        "movs r10, r6\n\t"
        "movs r11, r7\n\t"
        "pop {r4-r7}\n\t"
        "pop {r0}\n\t"
        "movs r9, r0\n\t"
        "pop {pc}\n\t"
        ".pool\n\t");
}

/*
 * Integration test suite "itest_mpu" -- MPU enforcement tests for the
 * kernel's PMSAv6 support (kern/mpu.c, kern/fault.c, kern/memory.c).
 *
 * The suite verifies the L4 X.2 pagefault protocol (section 7.3) and the
 * address-space protection the MPU provides, from userspace, through the
 * kernel's pager IPC:
 *
 * - owned_rw / owned_ro / owned_kip: a child thread accesses memory its
 *   address space owns (RW data, read-only flash, the read-only KIP) and
 *   must complete normally -- protection must not break legitimate
 *   accesses.
 * - write_ro / write_kip: a child writes to read-only memory (flash
 *   .rodata, the KIP). The MPU must fault the store; the kernel must
 *   generate a pagefault IPC to the child's pager (this suite's main
 *   thread) whose MR0 reason bits say "write", MR1 holds the exact
 *   faulting address and MR2 the exact faulting instruction address.
 * - unmapped_read / unmapped_write: a child accesses an address no
 *   mapping covers; the pagefault IPC must report the access type
 *   (read/write) and the exact address.
 * - exec_xn: a child calls a function pointer into its RW data (XN
 *   region); the instruction fetch must fault with reason "execute" and
 *   MR1 == MR2 == the target address.
 * - unmap_kip: the main thread revokes the KIP mapping from its own
 *   address space with L4_unmap; a subsequent child read of the KIP must
 *   fault as unmapped. Runs last-but-one because the KIP stays unmapped
 *   afterwards.
 * - survive_reuse: after all the faults and thread deletes above, a
 *   freshly spawned child still runs normally -- the kernel, the address
 *   space and the TCB slots survive repeated faults.
 *
 * Fault-IP verification is exact: the faulting load/store instructions
 * live in naked asm stubs at exported labels (mpu_probe_load_ip /
 * mpu_probe_store_ip), so the expected MR2 value is link-time known.
 *
 * Environment requirement: these cases need an MPU-enforcing target (real
 * RP2040 hardware, or rp2040js with the MPU patch in
 * tests/emulator/rp2040js-mpu.patch applied). On a target without MPU
 * enforcement the kernel degrades gracefully (everything runs
 * privileged), no fault ever occurs, and the fault cases FAIL with
 * "child completed without faulting" -- which is why this suite lives in
 * its own distribution spec (tests/dist/mpu.yaml) instead of the default
 * sequential image.
 *
 * Thread/timeout discipline (same conventions as itest_kthread): all
 * waits use a finite receive timeout (IPC_TIMEOUT, 200 systick ticks) so
 * a broken kernel fails a case instead of wedging the suite; children are
 * always deleted after each case; itest_thread_join() is never used
 * (a faulting child never sends its completion message).
 */

#include "itest.h"
#include <errno.h>
#include <l4/errors.h>
#include <l4/ipc.h>
#include <l4/kip.h>
#include <l4/schedule.h>
#include <l4/space.h>
#include <l4/thread.h>
#include <l4/time.h>
#include <stddef.h>
#include <string.h>

/* Must match ITEST_LABEL_THREAD_DONE in tests/framework/itest.c -- the
 * label children use for their completion message to the parent. */
#define LABEL_THREAD_DONE 0xD0Eu

/* Finite relative IPC timeout of 200 systick ticks (same encoding as
 * itest_kthread: (1000 << 1) / 10 = 200 ticks, see kern/syscall/ipc.c
 * set_thread_timeout). Long enough for a child to be scheduled, run to
 * its fault and park as a blocked sender, short enough that a missing
 * fault fails the case instead of hanging the suite. */
#define IPC_TIMEOUT ((L4_time_t){.m = 1000, .e = 1, .point = 0})

/* KIP magic, first word of the_kip (kern/kip.s). Note the GAS quirk:
 * kip.s writes `.ascii "L4\x230K"`, and GAS hex escapes consume all
 * following hex digits, so `\x230` assembles to the single byte 0x30
 * ('0') -- the magic in memory is "L40K", not "L4#0K". */
#define KIP_MAGIC 0x4B30344Cu

/* Probe address no mapping of this address space covers (DMA channel 0
 * register block; only driver ASes get MMIO windows, and those are at
 * 0x4000xxxx). Accesses here must fault as unmapped. */
#define UNMAPPED_ADDR 0x50000000u

/* ------------------------------------------------------------------------- */
/* Fault probes                                                              */
/* ------------------------------------------------------------------------- */

/* Naked probe stubs. The faulting instruction sits at an exported label
 * so the suite main can verify the pagefault IPC's MR2 (fault IP)
 * exactly. Arguments arrive in r0 (address) and r1 (value); the stubs
 * touch no other register, so the stacked frame the kernel decodes
 * contains exactly the probe arguments. If no fault occurs (no MPU
 * enforcement) the stub returns normally and the child completes, which
 * the parent detects as a failed fault expectation. */
asm(".global mpu_probe_store_ip\n\t"
    ".global mpu_probe_load_ip\n\t");

__attribute__((naked)) void mpu_probe_store(unsigned addr
                                            __attribute__((unused)),
                                            unsigned value
                                            __attribute__((unused)))
{
    asm volatile("mpu_probe_store_ip:\n\t"
                 "str r1, [r0]\n\t"
                 "bx lr\n\t");
}

__attribute__((naked)) unsigned mpu_probe_load(unsigned addr
                                               __attribute__((unused)))
{
    asm volatile("mpu_probe_load_ip:\n\t"
                 "ldr r0, [r0]\n\t"
                 "bx lr\n\t");
}

extern char mpu_probe_store_ip[];
extern char mpu_probe_load_ip[];

/* ------------------------------------------------------------------------- */
/* Probe targets                                                             */
/* ------------------------------------------------------------------------- */

/* RW data (.bss -> rw segment, XN): owned read/write must work. */
static volatile unsigned rw_scratch;

/* Read-only flash (.rodata -> rox segment): owned reads must work,
 * writes must fault. volatile so the reads really happen. */
static const volatile unsigned ro_target = 0x00C0FFEEu;

/* RW data (.data -> rw segment, XN) holding Thumb `b .` (0xE7FE): an
 * instruction fetch from here must fault (XN). The planted infinite loop
 * keeps a child alive-but-stuck on targets without MPU enforcement, so
 * the parent's finite receive timeout fails the case cleanly instead of
 * the child executing garbage. */
static unsigned char xn_target[4] = {0xFE, 0xE7, 0xFE, 0xE7};

/* KIP address, resolved once at suite start via SYS_KERNEL_INTERFACE. */
static unsigned kip_addr;

/* ------------------------------------------------------------------------- */
/* Child functions                                                           */
/* ------------------------------------------------------------------------- */

struct probe_args
{
    unsigned addr;
    unsigned value;
};

static void child_owned_rw(void *arg)
{
    (void)arg;
    rw_scratch = 0x1234u;
    if (rw_scratch != 0x1234u)
        itest_thread_exit(1);
    rw_scratch = 0;
}

static void child_owned_ro(void *arg)
{
    (void)arg;
    if (ro_target != 0x00C0FFEEu)
        itest_thread_exit(1);
}

static void child_owned_kip(void *arg)
{
    (void)arg;
    if (*(volatile unsigned *)kip_addr != KIP_MAGIC)
        itest_thread_exit(1);
}

/* Generic store/load probes: fault (with MPU) or return normally
 * (without). */
static void child_store(void *arg)
{
    const struct probe_args *const p = arg;
    mpu_probe_store(p->addr, p->value);
}

static void child_load(void *arg)
{
    const struct probe_args *const p = arg;
    (void)mpu_probe_load(p->addr);
}

static void child_exec_xn(void *arg)
{
    (void)arg;
    /* Thumb bit set: blx to an even address would fault for a different
     * reason (EPSR.T==0) and prove nothing about the MPU. */
    void (*const fp)(void) = (void (*)(void))((unsigned)xn_target | 1u);
    fp();
}

/* ------------------------------------------------------------------------- */
/* Parent-side helpers                                                       */
/* ------------------------------------------------------------------------- */

/* Receive one message from the child with a finite timeout. */
static L4_msg_tag_t recv_child(L4_thread_id child, L4_thread_id *from)
{
    return L4_ipc(L4_NILTHREAD, child, L4_timeouts(L4_zero_time, IPC_TIMEOUT),
                  from);
}

/* Owned-access case: the child must complete normally with exit code 0.
 * A pagefault message instead of the completion message means the kernel
 * faulted a legitimate access -- a protective kernel must not do that. */
static void run_owned_case(unsigned slot, itest_thread_fn fn, void *arg,
                           const char *what)
{
    const L4_thread_id child = itest_thread_spawn(slot, fn, arg);
    ITEST_CHECK_MSG(child != L4_NILTHREAD, what);
    if (child == L4_NILTHREAD)
        return;
    L4_thread_id from;
    const L4_msg_tag_t tag = recv_child(child, &from);
    if (L4_ipc_failed(tag))
    {
        ITEST_CHECK_MSG(false, "owned child did not report (timeout)");
    }
    else if (L4_is_pagefault_tag(tag))
    {
        ITEST_CHECK_MSG(false, "owned access faulted unexpectedly");
    }
    else if (tag.label != LABEL_THREAD_DONE || tag.u != 1)
    {
        ITEST_CHECK_MSG(false, "unexpected message from owned child");
    }
    else
    {
        unsigned code = 1;
        L4_store_mr(1, &code);
        ITEST_CHECK_MSG(code == 0, "owned child reported failure");
    }
    itest_thread_delete(slot);
}

/* Receive one message from `child` and verify it is the expected
 * pagefault IPC: tag u=2, the expected reason bits, MR1 = fault
 * address, MR2 = fault IP. Returns true when a pagefault IPC arrived
 * (the individual checks still record failures for mismatched fields).
 * On a target without MPU enforcement no fault ever occurs and the
 * receive times out, failing the case cleanly instead of hanging. */
static bool recv_expect_pagefault(L4_thread_id child, unsigned expect_addr,
                                  unsigned expect_ip, unsigned expect_reason)
{
    L4_thread_id from;
    const L4_msg_tag_t tag = recv_child(child, &from);
    if (L4_ipc_failed(tag))
    {
        ITEST_CHECK_MSG(false, "no pagefault IPC (timeout; MPU not enforced?)");
        return false;
    }
    if (!L4_is_pagefault_tag(tag))
    {
        ITEST_CHECK_MSG(false, "expected a pagefault IPC (child completed "
                               "without faulting? MPU not enforced?)");
        return false;
    }
    unsigned addr = 0;
    unsigned ip = 0;
    if (tag.u >= 1)
        L4_store_mr(1, &addr);
    if (tag.u >= 2)
        L4_store_mr(2, &ip);
    ITEST_CHECK_MSG(tag.u == 2, "pagefault tag must carry u=2 words");
    ITEST_CHECK_MSG(L4_PAGEFAULT_REASON(tag) == expect_reason,
                    "pagefault reason bits mismatch");
    ITEST_CHECK_MSG(addr == expect_addr, "pagefault address mismatch");
    ITEST_CHECK_MSG(ip == expect_ip, "pagefault IP mismatch");
    return true;
}

/* Fault case: the child must fault; the kernel must deliver a pagefault
 * IPC whose reason bits, fault address (MR1) and fault IP (MR2) match
 * the expectations exactly. The child is deleted afterwards (the pager
 * policy for these probes is "faults are fatal"; the resolve-and-resume
 * policy is exercised separately by the pager_resolve_* cases below). */
static void run_fault_case(unsigned slot, itest_thread_fn fn, void *arg,
                           unsigned expect_addr, unsigned expect_ip,
                           unsigned expect_reason)
{
    const L4_thread_id child = itest_thread_spawn(slot, fn, arg);
    ITEST_CHECK_MSG(child != L4_NILTHREAD, "fault case: spawn failed");
    if (child == L4_NILTHREAD)
        return;
    recv_expect_pagefault(child, expect_addr, expect_ip, expect_reason);
    itest_thread_delete(slot);
}

/* ------------------------------------------------------------------------- */
/* Pager resolve-and-resume (L4 X.2 §7.3): children in a fresh AS            */
/* ------------------------------------------------------------------------- */

/* The pager protocol's second half: the pager REPLIES to the pagefault
 * IPC with a map/grant item (tag u=0, t=2), the kernel applies the
 * mapping to the faulter's address space, and the faulter resumes at
 * its stacked PC, re-executing the faulting instruction. Resolving
 * requires the faulter to live in a DIFFERENT address space than the
 * pager (a same-AS map is a spec no-op, L4 X.2 §5.2), so these cases
 * build a child in a fresh AS the same way root builds programs
 * (usr/root/exec.c): thread_control create unassigned, space_control
 * to assign a first AS, map items through the pager-message path, then
 * the pager start protocol.
 *
 * Each page below is 512-byte aligned so it forms exactly one
 * naturally-aligned fpage/MPU region, and lies inside this binary's rw
 * segment block (root maps the segment as one power-of-two window), so
 * the suite holds R|W rights on it and can map it into the child's AS.
 * Region budget of the child AS: KIP + UTCB page + stack + code +
 * result + resolved target = 6 of 8. */
static unsigned char resolve_utcb_page[512] __attribute__((aligned(512)));
static unsigned char resolve_stack_page[512] __attribute__((aligned(512)));
static volatile unsigned resolve_result_page[128] __attribute__((aligned(512)));
static volatile unsigned resolve_target_page[128] __attribute__((aligned(512)));

/* Naked entry stub for resolve children, aligned so it sits at the
 * start of its own 512-byte code page. Pure asm: no globals, no calls,
 * no literal pool, so the whole stub stays inside that page.
 *
 * Stack layout prepared by the parent at mr[2] (SP after the exception
 * return, see pager_start_thread in kern/syscall/ipc.c):
 *   [SP+0]  value to store       -> r0
 *   [SP+4]  target address        -> r1
 *   [SP+8]  result page address   -> r2
 *   [SP+12] own UTCB address      -> r3 (root's pool page; the child
 *                                   nils its own acceptor)
 *
 * The store at mpu_resolve_store_ip is the faulting instruction: the
 * target page is unmapped in the child's AS until the pager's map-item
 * reply arrives. The value travels in r0 on purpose: a kernel that
 * clobbered the stacked r0 with the reply's message tag (the normal
 * L4_ipc return-value write) would store the wrong value after the
 * resolve, which the parent detects via the result page. */
asm(".global mpu_resolve_store_ip\n\t");

__attribute__((naked, aligned(512))) static void resolve_child_entry(void)
{
    asm volatile(
        "pop {r0, r1}\n\t" /* r0 = value, r1 = target address */
        "pop {r2, r3}\n\t" /* r2 = result page, r3 = own UTCB address */
        "movs r4, #0\n\t"
        "str r4, [r3, #108]\n\t" /* nil own acceptor (UTCB br[0]) */
        "mpu_resolve_store_ip:\n\t"
        "str r0, [r1]\n\t" /* faulting store; re-executed after resolve */
        "movs r3, #1\n\t"
        "str r3, [r2]\n\t"     /* result[0] = 1: reached past the store */
        "str r0, [r2, #4]\n\t" /* result[1] = fault-time r0 */
        "b .\n\t");            /* park; the parent deletes us */
}

extern char mpu_resolve_store_ip[];

/* Looping variant of the resolve child: stores `value` to `target`
 * forever, incrementing result[0] after each successful store. The
 * first store faults until the pager resolves it; after an unmap
 * revokes the derived mapping, the store faults again. Used by the
 * unmap provenance tests. Same stack layout as resolve_child_entry:
 * [SP]=value, [SP+4]=target, [SP+8]=result page, [SP+12]=own UTCB. */
asm(".global mpu_loop_store_ip\n\t");

__attribute__((naked, aligned(512))) static void resolve_loop_entry(void)
{
    asm volatile(
        "pop {r0, r1}\n\t" /* r0 = value, r1 = target address */
        "pop {r2, r3}\n\t" /* r2 = result page, r3 = own UTCB address */
        "movs r4, #0\n\t"
        "str r4, [r3, #108]\n\t" /* nil own acceptor (UTCB br[0]) */
        "mpu_loop_store_ip:\n"
        "1:\n\t"
        "str r0, [r1]\n\t" /* faulting store (at the exported label) */
        "ldr r3, [r2]\n\t"
        /* Divided syntax (cortex-m0plus default): no "adds"
         * mnemonic; "add rD, #imm" is the flag-setting
         * Thumb-16 add-immediate. */
        "add r3, #1\n\t"
        "str r3, [r2]\n\t" /* result[0]++ after each successful store */
        "b 1b\n\t");
}

extern char mpu_loop_store_ip[];

/* A page this AS holds (rw segment block) that is never mapped into
 * the resolve children — used by the unmap provenance tests as a
 * held-but-not-shared range. */
static unsigned char resolve_unrelated_page[512] __attribute__((aligned(512)));

/* Thread number for resolve children: own number + 3 framework strides,
 * outside the framework's slots (1..2) so it can never collide with a
 * framework child. */
#define RESOLVE_THREAD_SLOT 3u

struct resolve_child_params
{
    unsigned value;
    unsigned target;
};

/* Delete a resolve child, freeing its TCB slot and its address space
 * (the AS refcount drops to zero when its last thread dies).
 * Unprivileged callers may not invoke ThreadControl themselves; root
 * deletes threads it created for us. */
static void delete_resolve_child(L4_thread_id child)
{
    itest_root_thread_delete(child);
}

/* Create a child in a FRESH address space with this suite as pager and
 * scheduler, map its stack, code and result pages into that AS, and
 * start it at `entry` via the pager start protocol. The create + AS
 * configuration goes through root (unprivileged callers may
 * not invoke ThreadControl/SpaceControl themselves, L4 X.2 §2.4/§2.5);
 * root picks the UTCB area from its own pool, so the child nils its own
 * acceptor as its first action (the parent can no longer write the
 * child's UTCB directly under the MPU). On failure returns L4_NILTHREAD,
 * sets *stage to a static diagnostic string and *err to the L4 error
 * code (when a syscall failed). */
static L4_thread_id spawn_resolve_child(unsigned entry,
                                        const struct resolve_child_params *p,
                                        const char **stage, unsigned *err)
{
    const L4_thread_id my_id = L4_my_global_id();
    const L4_thread_id child_id = L4_global_id(
        L4_thread_no(my_id) + ITEST_THREAD_NO_STRIDE * RESOLVE_THREAD_SLOT, 1);
    unsigned child_utcb;
    L4_thread_id from;

    /* Root creates the thread in a fresh AS with us as pager and
     * scheduler; the kernel maps the pinned KIP fpage (ro) and the UTCB
     * area (fixed rw, root's pool page) into it and activates it. */
    if (!itest_root_thread_create_fresh(child_id, &child_utcb))
    {
        *stage = "resolve: root thread create failed";
        *err = L4_error_code();
        return L4_NILTHREAD;
    }

    /* Map the stack page (rw), the code page (r+x) and the result page
     * (rw) into the child's AS. The child is TS_ACTIVE with us as its
     * pager, so the kernel delivers this through the pager-message path
     * and applies the map items (usr/root/exec.c send_map_item does the
     * same). The kernel-initialized acceptor (complete address space)
     * still accepts them. */
    const unsigned code_base = entry & ~0x1FFu;
    const struct L4_map_item items[3] = {
        L4_map_item(
            L4_fpage_add_rights(L4_fpage_log2((unsigned)resolve_stack_page, 9),
                                L4_readable | L4_writable),
            (unsigned)resolve_stack_page),
        L4_map_item(L4_fpage_add_rights(L4_fpage_log2(code_base, 9),
                                        L4_readable | L4_executable),
                    code_base),
        L4_map_item(
            L4_fpage_add_rights(L4_fpage_log2((unsigned)resolve_result_page, 9),
                                L4_readable | L4_writable),
            (unsigned)resolve_result_page),
    };
    L4_set_msg_tag((L4_msg_tag_t){.u = 0, .t = 6, .flags = 0, .label = 1});
    L4_load_map_item(1, &items[0]);
    L4_load_map_item(3, &items[1]);
    L4_load_map_item(5, &items[2]);
    if (L4_ipc_failed(L4_ipc(child_id, L4_NILTHREAD,
                             L4_timeouts(L4_zero_time, L4_zero_time), &from)))
    {
        *stage = "resolve: map-item message failed";
        *err = L4_error_code();
        delete_resolve_child(child_id);
        return L4_NILTHREAD;
    }

    /* The child nils its own acceptor as its first action (passed as the
     * fourth stack word): the pager's LATER reply must still be
     * accepted -- per L4 X.2 §7.3 the kernel accepts a pager's reply
     * into the complete address space on behalf of the faulting thread,
     * so the faulter's own acceptor does not apply. (The initial
     * mappings above were sent while the kernel-initialized acceptor
     * was still in place.) The parent cannot nil it directly anymore:
     * the UTCB now lies in root's pool page, which this AS does not
     * map. */

    /* Pager start protocol: u=2, label=0, mr[1] = entry, mr[2] = SP.
     * The kernel places the exception frame below mr[2]; after the
     * exception return SP == mr[2], where the stub pops its arguments.
     * Leave headroom below mr[2] for the frame and above the arguments
     * so SP stays strictly inside the stack page. */
    unsigned *const top =
        (unsigned *)(resolve_stack_page + sizeof resolve_stack_page);
    unsigned *const sp = top - 5;
    sp[0] = p->value;
    sp[1] = p->target;
    sp[2] = (unsigned)resolve_result_page;
    sp[3] = child_utcb;
    L4_set_msg_tag((L4_msg_tag_t){.u = 2, .t = 0, .flags = 0, .label = 0});
    L4_load_mr(1, entry);
    L4_load_mr(2, (unsigned)sp);
    if (L4_ipc_failed(L4_ipc(child_id, L4_NILTHREAD,
                             L4_timeouts(L4_zero_time, L4_zero_time), &from)))
    {
        *stage = "resolve: start message failed";
        *err = L4_error_code();
        delete_resolve_child(child_id);
        return L4_NILTHREAD;
    }
    return child_id;
}

/* Send the pager's reply to a fault-parked child: tag u=0, t=2 with one
 * map item in MR1..2 mapping `map_base` (512-byte fpage) with `rights`
 * into the child's AS. Returns true when the send completed. */
static bool send_resolve_reply(L4_thread_id child, unsigned map_base,
                               unsigned rights)
{
    const struct L4_map_item item = L4_map_item(
        L4_fpage_add_rights(L4_fpage_log2(map_base, 9), rights), map_base);
    L4_set_msg_tag((L4_msg_tag_t){.u = 0, .t = 2, .flags = 0, .label = 0});
    L4_load_map_item(1, &item);
    L4_thread_id from;
    return !L4_ipc_failed(L4_ipc(
        child, L4_NILTHREAD, L4_timeouts(IPC_TIMEOUT, L4_zero_time), &from));
}

/* ------------------------------------------------------------------------- */
/* Cases: authorization boundaries                                           */
/* ------------------------------------------------------------------------- */

/* Root's well-known thread id (same constant the framework uses). */
#define MPU_ROOT_THREAD L4_global_id(L4_USER_THREAD_START, 1)

/* Attack: modify SELF into root's privileged address space. Before the
 * authorization guards this moved the caller into the privileged AS and
 * the next context switch ran it with nPRIV=0 -- full hardware access
 * via the PRIVDEFENA background region. Must be rejected. */
static void case_no_as_escalation(void)
{
    const L4_thread_id me = L4_my_global_id();
    const unsigned ret = L4_thread_control(me, MPU_ROOT_THREAD, L4_NILTHREAD,
                                           L4_NILTHREAD, (void *)-1);
    ITEST_CHECK_MSG(ret == 0, "as-escalation: modify into root's AS accepted");
    ITEST_CHECK_MSG(L4_error_code() == L4_error_no_privilege,
                    "as-escalation: wrong error code");
    /* And the caller must still be in its own (unprivileged) AS: an
     * owned access still works and -- checked by survive_reuse below --
     * the system keeps running. */
}

/* Attack: unprivileged space_control. L4 X.2 p.47 marks SpaceControl
 * [Privileged Systemcall], so every unprivileged call must be rejected
 * with L4_error_no_privilege -- on ourselves, on a thread with a
 * different pager, and with a UTCB area outside the caller's own R|W
 * memory (the privilege gate fires before any area validation; the
 * former self-service exception is removed -- unprivileged
 * pagers get fresh address spaces configured by root via
 * ROOT_THREAD_CREATE instead). The positive path is exercised by the
 * pager_resolve_* cases, where root configures the child's AS. */
static void case_space_control_denied(void)
{
    const L4_fpage_t kip_area =
        L4_fpage_add_rights(L4_fpage_log2(kip_addr, 10), L4_readable);
    const L4_fpage_t utcb_area = L4_fpage_add_rights(
        L4_fpage_log2((unsigned)L4_my_utcb(), 9), L4_readable | L4_writable);
    unsigned old_control = 0;
    const unsigned ret = L4_space_control(
        L4_my_global_id(), 0, kip_area, utcb_area, L4_NILTHREAD, &old_control);
    ITEST_CHECK_MSG(ret == 0, "space_control: unprivileged call accepted");
    ITEST_CHECK_MSG(L4_error_code() == L4_error_no_privilege,
                    "space_control: wrong error code");

    /* Boundary 1: a thread whose pager is NOT the caller must not be
     * initializable by the caller either. Create an unassigned thread
     * with root as its pager and try to assign it an AS -- the
     * privilege gate rejects the call before any pager check. */
    const L4_thread_id my_id = L4_my_global_id();
    const L4_thread_id foreign = L4_global_id(
        L4_thread_no(my_id) + ITEST_THREAD_NO_STRIDE * RESOLVE_THREAD_SLOT, 1);
    if (L4_thread_control(foreign, foreign, my_id, MPU_ROOT_THREAD,
                          (void *)resolve_utcb_page) == 1)
    {
        const unsigned ret2 = L4_space_control(foreign, 0, kip_area, utcb_area,
                                               L4_NILTHREAD, &old_control);
        ITEST_CHECK_MSG(ret2 == 0,
                        "space_control: foreign-pager thread accepted");
        ITEST_CHECK_MSG(L4_error_code() == L4_error_no_privilege,
                        "space_control: foreign-pager wrong error code");
        L4_thread_control(foreign, L4_NILTHREAD, L4_NILTHREAD, L4_NILTHREAD,
                          (void *)-1);
    }
    else
    {
        ITEST_CHECK_MSG(false, "space_control: foreign thread create failed");
    }

    /* Boundary 2: a UTCB area over a range the caller has no rights on
     * must not be mappable either -- the privilege gate rejects the
     * call before any area validation (the former self-service
     * rights-bound check is gone). */
    const L4_thread_id own = L4_global_id(
        L4_thread_no(my_id) + ITEST_THREAD_NO_STRIDE * RESOLVE_THREAD_SLOT, 1);
    if (L4_thread_control(own, own, my_id, my_id, (void *)resolve_utcb_page) ==
        1)
    {
        const L4_fpage_t bad_utcb = L4_fpage_add_rights(
            L4_fpage_log2(UNMAPPED_ADDR, 9), L4_readable | L4_writable);
        const unsigned ret3 = L4_space_control(own, 0, kip_area, bad_utcb,
                                               L4_NILTHREAD, &old_control);
        ITEST_CHECK_MSG(ret3 == 0,
                        "space_control: out-of-rights UTCB area accepted");
        ITEST_CHECK_MSG(L4_error_code() == L4_error_no_privilege,
                        "space_control: out-of-rights UTCB wrong error code");
        L4_thread_control(own, L4_NILTHREAD, L4_NILTHREAD, L4_NILTHREAD,
                          (void *)-1);
    }
    else
    {
        ITEST_CHECK_MSG(false, "space_control: own thread create failed");
    }
}

/* Attack: delete the root thread. Must be rejected (and root must stay
 * alive -- survive_reuse below keeps reporting through root-spawned
 * services afterwards). */
static void case_delete_root_denied(void)
{
    const unsigned ret = L4_thread_control(
        MPU_ROOT_THREAD, L4_NILTHREAD, L4_NILTHREAD, L4_NILTHREAD, (void *)-1);
    ITEST_CHECK_MSG(ret == 0, "delete-root: delete accepted");
    ITEST_CHECK_MSG(L4_error_code() == L4_error_no_privilege,
                    "delete-root: wrong error code");
}

/* Attack: unprivileged ROOT_PRIVLOAD. Root honors privileged spawn
 * requests only from requesters it started via a privload itself --
 * privilege delegations flow from the inittab's privload lines as a
 * capability -- so this suite's unprivileged main must be rejected with
 * EPERM. Otherwise any unprivileged program could elevate itself or
 * others by asking root for a privileged spawn. Labels must match
 * usr/root/include/root.h (ROOT_PRIVLOAD, ROOT_ERROR). */
#define MPU_ROOT_PRIVLOAD 0x43u
#define MPU_ROOT_ERROR 2u
static void case_privload_denied(void)
{
    static const char path[] = "libexec/tests/itest_mpu";
    enum
    {
        PATH_WORDS = (sizeof(path) + sizeof(unsigned) - 1) / sizeof(unsigned)
    };
    unsigned words[PATH_WORDS] = {0};
    memcpy(words, path, sizeof(path));
    L4_load_mr(0, (L4_msg_tag_t){.u = PATH_WORDS,
                                 .t = 0,
                                 .flags = 0,
                                 .label = MPU_ROOT_PRIVLOAD}
                      .raw);
    for (unsigned i = 0; i < PATH_WORDS; ++i)
        L4_load_mr(1 + i, words[i]);
    L4_thread_id from;
    const L4_msg_tag_t reply =
        L4_ipc(MPU_ROOT_THREAD, MPU_ROOT_THREAD,
               L4_timeouts(IPC_TIMEOUT, IPC_TIMEOUT), &from);
    ITEST_CHECK_MSG(!L4_ipc_failed(reply), "privload-denied: IPC failed");
    ITEST_CHECK_MSG(reply.label == MPU_ROOT_ERROR,
                    "privload-denied: request not rejected");
    unsigned err = 0;
    L4_store_mr(1, &err);
    ITEST_CHECK_MSG(err == EPERM, "privload-denied: wrong errno");
}

/* ------------------------------------------------------------------------- */
/* Cases                                                                     */
/* ------------------------------------------------------------------------- */

static void case_owned_rw(void)
{
    run_owned_case(1, child_owned_rw, NULL, "owned_rw: spawn failed");
}

static void case_owned_ro(void)
{
    run_owned_case(1, child_owned_ro, NULL, "owned_ro: spawn failed");
}

static void case_owned_kip(void)
{
    run_owned_case(1, child_owned_kip, NULL, "owned_kip: spawn failed");
}

static void case_write_ro(void)
{
    /* Write the value already stored at the target: on a target without
     * MPU enforcement the store succeeds and must not corrupt the probe
     * target for the later owned_ro / survive_reuse cases. */
    struct probe_args p = {.addr = (unsigned)&ro_target, .value = 0x00C0FFEEu};
    run_fault_case(1, child_store, &p, (unsigned)&ro_target,
                   (unsigned)mpu_probe_store_ip, L4_writable);
}

static void case_write_kip(void)
{
    /* Same non-destructive rationale: write the magic back. */
    struct probe_args p = {.addr = kip_addr, .value = KIP_MAGIC};
    run_fault_case(1, child_store, &p, kip_addr, (unsigned)mpu_probe_store_ip,
                   L4_writable);
}

static void case_unmapped_read(void)
{
    struct probe_args p = {.addr = UNMAPPED_ADDR, .value = 0};
    run_fault_case(1, child_load, &p, UNMAPPED_ADDR,
                   (unsigned)mpu_probe_load_ip, L4_readable);
}

static void case_unmapped_write(void)
{
    struct probe_args p = {.addr = UNMAPPED_ADDR, .value = 0};
    run_fault_case(1, child_store, &p, UNMAPPED_ADDR,
                   (unsigned)mpu_probe_store_ip, L4_writable);
}

static void case_exec_xn(void)
{
    /* Fetch fault: MR1 (address) and MR2 (IP) are both the fetch target
     * (kern/fault.c fault_classify reports pc for both). */
    run_fault_case(1, child_exec_xn, NULL, (unsigned)xn_target,
                   (unsigned)xn_target, L4_executable);
}

/* Pager resolve-and-resume (L4 X.2 §7.3): a child in a FRESH address
 * space faults on a store to an unmapped page; the suite (its pager)
 * verifies the pagefault IPC and replies with a map item; the kernel
 * must apply the mapping, wake the child, and the child re-executes
 * the store successfully. The child's acceptor was nilled before the
 * start, so this also verifies the §7.3 acceptor bypass (the kernel
 * accepts a pager's reply into the complete address space on behalf of
 * the faulter), and the stored value traveling in r0 verifies the
 * kernel preserved the fault-time stacked r0 (it must not write the
 * reply's message tag into it). */
static void case_pager_resolve_map(void)
{
    resolve_result_page[0] = 0;
    resolve_result_page[1] = 0;
    resolve_target_page[0] = 0;

    const struct resolve_child_params p = {
        .value = 0xC0DEF00Du,
        .target = (unsigned)resolve_target_page,
    };
    const char *stage = NULL;
    unsigned err = 0;
    const L4_thread_id child =
        spawn_resolve_child((unsigned)&resolve_child_entry, &p, &stage, &err);
    if (child == L4_NILTHREAD)
    {
        itest_print_line(stage);
        itest_print_hex_line("resolve: error ", err);
        ITEST_CHECK_MSG(false, "pager_resolve_map: child setup failed");
        return;
    }

    /* 1. The child faults on the store; verify the pagefault IPC. */
    if (!recv_expect_pagefault(child, p.target, (unsigned)mpu_resolve_store_ip,
                               L4_writable))
    {
        delete_resolve_child(child);
        return;
    }

    /* 2. Resolve: reply with a map item for the target page (rw). */
    ITEST_CHECK_MSG(
        send_resolve_reply(child, p.target, L4_readable | L4_writable),
        "pager_resolve_map: reply send failed");

    /* 3. The child never sends IPCs: any message now would be a
     * re-fault pagefault, meaning the resolve did not take. */
    L4_thread_id from;
    const L4_msg_tag_t tag = recv_child(child, &from);
    ITEST_CHECK_MSG(L4_ipc_failed(tag),
                    "pager_resolve_map: child re-faulted after the reply");

    /* 4. The store was re-executed successfully with the fault-time r0,
     * and the result marker was written. */
    ITEST_CHECK_MSG(resolve_result_page[0] == 1,
                    "pager_resolve_map: child did not resume");
    ITEST_CHECK_MSG(resolve_result_page[1] == p.value,
                    "pager_resolve_map: fault-time r0 was clobbered");
    ITEST_CHECK_MSG(resolve_target_page[0] == p.value,
                    "pager_resolve_map: target page holds wrong value");

    delete_resolve_child(child);
}

/* Rights bounding on the resolve path: the pager replies with a map
 * item for a range it holds NO rights on. Effective rights are
 * snd AND the mapper's own rights (L4 X.2 §4.1) -- zero here -- so no
 * mapping may be applied and the child must re-fault. A pager reply
 * must never be usable to escalate rights. */
static void case_pager_resolve_denied(void)
{
    resolve_result_page[0] = 0;
    resolve_target_page[0] = 0;

    const struct resolve_child_params p = {
        .value = 0x0BADF00Du,
        .target = (unsigned)resolve_target_page,
    };
    const char *stage = NULL;
    unsigned err = 0;
    const L4_thread_id child =
        spawn_resolve_child((unsigned)&resolve_child_entry, &p, &stage, &err);
    if (child == L4_NILTHREAD)
    {
        itest_print_line(stage);
        itest_print_hex_line("resolve: error ", err);
        ITEST_CHECK_MSG(false, "pager_resolve_denied: child setup failed");
        return;
    }

    if (!recv_expect_pagefault(child, p.target, (unsigned)mpu_resolve_store_ip,
                               L4_writable))
    {
        delete_resolve_child(child);
        return;
    }

    /* Reply mapping UNMAPPED_ADDR -- a range this AS holds no rights
     * on -- with rw rights. Effective rights are zero: nothing may be
     * mapped. */
    ITEST_CHECK_MSG(
        send_resolve_reply(child, UNMAPPED_ADDR, L4_readable | L4_writable),
        "pager_resolve_denied: reply send failed");

    /* The child must re-fault on the same store: the reply mapped
     * nothing. */
    ITEST_CHECK_MSG(recv_expect_pagefault(child, p.target,
                                          (unsigned)mpu_resolve_store_ip,
                                          L4_writable),
                    "pager_resolve_denied: child did not re-fault");

    delete_resolve_child(child);
}

/* Poll the looping child's result counter until it advances (the child
 * is looping successfully) or the bounded poll budget runs out.
 * `*last` carries the previously observed value. Returns true when the
 * counter advanced. */
static bool wait_child_looping(unsigned *last)
{
    for (unsigned i = 0; i < 20000; ++i)
    {
        const unsigned v = resolve_result_page[0];
        if (v != *last)
        {
            *last = v;
            return true;
        }
    }
    return false;
}

/* Spec-conformant recursive unmap (L4 X.2 §4.2) with mapping
 * provenance: revoking a range this AS holds with f=0 must revoke the
 * fresh-AS child's DERIVED mapping of that range (provenance cascade)
 * — the child faults on its next store — while revoking a held range
 * the child never received must leave the child running. */
static void case_unmap_provenance_cascade(void)
{
    resolve_result_page[0] = 0;
    resolve_target_page[0] = 0;

    const struct resolve_child_params p = {
        .value = 0x5EED1234u,
        .target = (unsigned)resolve_target_page,
    };
    const char *stage = NULL;
    unsigned err = 0;
    const L4_thread_id child =
        spawn_resolve_child((unsigned)&resolve_loop_entry, &p, &stage, &err);
    if (child == L4_NILTHREAD)
    {
        itest_print_line(stage);
        itest_print_hex_line("unmap_provenance: error ", err);
        ITEST_CHECK_MSG(false, "unmap_provenance: child setup failed");
        return;
    }

    /* 1. The child faults on its first store (target unmapped in its
     * AS); resolve it with a map item. The child's resulting mapping
     * records this AS as its mapper (provenance). */
    if (!recv_expect_pagefault(child, p.target, (unsigned)mpu_loop_store_ip,
                               L4_writable))
    {
        delete_resolve_child(child);
        return;
    }
    ITEST_CHECK_MSG(
        send_resolve_reply(child, p.target, L4_readable | L4_writable),
        "unmap_provenance: reply send failed");

    /* 2. The child now loops, incrementing result[0]. */
    unsigned last = 0;
    ITEST_CHECK_MSG(wait_child_looping(&last),
                    "unmap_provenance: child did not start looping");

    /* 3. Negative: unmap (f=0) a range this AS holds but the child
     * never received — the possession gate passes, but no derived
     * mapping overlaps it, so the child must keep looping and no
     * pagefault may arrive. */
    const L4_fpage_t unrelated =
        L4_fpage_add_rights(L4_fpage_log2((unsigned)resolve_unrelated_page, 9),
                            L4_readable | L4_writable);
    L4_load_mr(0, unrelated.raw);
    L4_unmap(0u /* k=0, f=0 */);
    ITEST_CHECK_MSG(wait_child_looping(&last),
                    "unmap_provenance: child stopped after unrelated unmap");
    L4_thread_id from;
    ITEST_CHECK_MSG(L4_ipc_failed(recv_child(child, &from)),
                    "unmap_provenance: unexpected fault after unrelated unmap");

    /* 4. Partial revocation: unmap (f=0) the target range revoking
     * only r. The child's derived entry keeps w, so its stores keep
     * succeeding — this exercises the partial-clear path (entry
     * survives with reduced rights) and proves the cascade fixpoint
     * terminates instead of re-revoking the same entry forever. */
    const L4_fpage_t target_r =
        L4_fpage_add_rights(L4_fpage_log2(p.target, 9), L4_readable);
    L4_load_mr(0, target_r.raw);
    L4_unmap(0u /* k=0, f=0 */);
    ITEST_CHECK_MSG(wait_child_looping(&last),
                    "unmap_provenance: child stopped after partial revoke");
    ITEST_CHECK_MSG(L4_ipc_failed(recv_child(child, &from)),
                    "unmap_provenance: unexpected fault after partial revoke");

    /* 5. Positive: unmap (f=0) the target range revoking rw. The
     * child's mapping was derived from this AS (mapper provenance),
     * so the cascade must revoke it and the child must fault on its
     * next store. */
    const L4_fpage_t target_fpage = L4_fpage_add_rights(
        L4_fpage_log2(p.target, 9), L4_readable | L4_writable);
    L4_load_mr(0, target_fpage.raw);
    L4_unmap(0u /* k=0, f=0 */);
    ITEST_CHECK_MSG(recv_expect_pagefault(child, p.target,
                                          (unsigned)mpu_loop_store_ip,
                                          L4_writable),
                    "unmap_provenance: cascade did not revoke the mappee");

    delete_resolve_child(child);
}

/* Regression for issue #60 (cross-AS denial of service via unmap): a
 * broad unmap fpage that no single mapping of the caller covers must
 * be a no-op (possession gate) — it must revoke nothing in this AS and
 * nothing in any other AS. Verified with a looping fresh-AS child
 * whose derived mappings must survive both an f=0 and an f=1 broad
 * nuke attempt, plus own-AS owned access and KIP readback. */
static void case_unmap_broad_noop(void)
{
    resolve_result_page[0] = 0;
    resolve_target_page[0] = 0;

    const struct resolve_child_params p = {
        .value = 0x0BADF00Du,
        .target = (unsigned)resolve_target_page,
    };
    const char *stage = NULL;
    unsigned err = 0;
    const L4_thread_id child =
        spawn_resolve_child((unsigned)&resolve_loop_entry, &p, &stage, &err);
    if (child == L4_NILTHREAD)
    {
        itest_print_line(stage);
        itest_print_hex_line("unmap_broad_noop: error ", err);
        ITEST_CHECK_MSG(false, "unmap_broad_noop: child setup failed");
        return;
    }

    if (!recv_expect_pagefault(child, p.target, (unsigned)mpu_loop_store_ip,
                               L4_writable))
    {
        delete_resolve_child(child);
        return;
    }
    ITEST_CHECK_MSG(
        send_resolve_reply(child, p.target, L4_readable | L4_writable),
        "unmap_broad_noop: reply send failed");
    unsigned last = 0;
    ITEST_CHECK_MSG(wait_child_looping(&last),
                    "unmap_broad_noop: child did not start looping");

    /* Broad nuke attempts: fpage(base=0, size_log2=31, rwx) covers
     * flash, SRAM and peripherals, but no single mapping of this AS
     * covers 2 GiB — the possession gate must make both f=0 and f=1
     * no-ops. */
    const L4_fpage_t nuke =
        L4_fpage_add_rights(L4_fpage_log2(0u, 31), L4_fully_accessible);
    L4_load_mr(0, nuke.raw);
    L4_unmap(0u /* k=0, f=0 */);
    L4_load_mr(0, nuke.raw);
    L4_unmap(1u << 6 /* f=1 */ | 0u /* k=0 */);

    /* The child's derived mappings must have survived: it keeps
     * looping and no pagefault arrives. */
    ITEST_CHECK_MSG(wait_child_looping(&last),
                    "unmap_broad_noop: child stopped (cross-AS revocation!)");
    L4_thread_id from;
    ITEST_CHECK_MSG(L4_ipc_failed(recv_child(child, &from)),
                    "unmap_broad_noop: unexpected fault after broad unmap");

    /* Own AS intact: owned access and KIP readback still work. */
    rw_scratch = 0x1234u;
    ITEST_CHECK_MSG(rw_scratch == 0x1234u,
                    "unmap_broad_noop: own rw mapping revoked");
    ITEST_CHECK_MSG(*(volatile unsigned *)kip_addr == KIP_MAGIC,
                    "unmap_broad_noop: KIP revoked by broad unmap");

    delete_resolve_child(child);
}

static void case_unmap_kip(void)
{
    /* Revoke the KIP mapping from our own address space, then verify a
     * child faults reading it.
     *
     * The control word needs f=1 (bit 6): per L4 X.2 §4.2 an unmap with
     * f=0 leaves the CURRENT address space unchanged (it only revokes
     * recursively in other address spaces), so the spec's own
     * Unmap(fpage) convenience function -- which passes control=0, like
     * L4_unmap_fpage -- would not revoke anything here.
     *
     * The possession gate passes: this AS holds the KIP fpage read-only
     * via a single covering mapping, and the revoke bits (rwx) overlap
     * the held rights (r). f=1 revokes the entry directly; the
     * provenance cascade does not touch other ASes' KIP mappings (their
     * mapper is root's AS, not this one).
     *
     * The KIP fpage is exactly one 1 KiB mapping (the_kip is 1024-byte
     * aligned, see kern/kip.s), so the revocation is exact and cannot
     * take unrelated mappings down with it (the MVP kernel revokes whole
     * entries on partial overlaps -- docs/mpu-design.md). Nothing below
     * may touch the KIP again.
     *
     * Spec deviation being exercised: L4 X.2 §2 says the kernel-interface
     * page "can not be unmapped", but BradypOS records the KIP as a
     * regular mapping (root maps it via space_control), so unmap revokes
     * it like any other fpage. This case pins the current behavior and
     * verifies the revocation -> MPU reprogramming -> fault path; if the
     * kernel ever special-cases the KIP, this case must be re-targeted at
     * another disposable mapping. Root only reads the KIP during boot
     * (usr/root/memory.c find_heap_start, usr/root/romfs_server.c
     * locate_romfs_start), so revoking it here is safe for the rest of
     * the run; suites spawned afterwards get a fresh KIP mapping from
     * root's space_control at load time. */
    const L4_fpage_t kip_fpage =
        L4_fpage_add_rights(L4_fpage_log2(kip_addr, 10), L4_fully_accessible);
    L4_load_mr(0, kip_fpage.raw);
    L4_unmap((1u << 6) /* f: also revoke in the current AS */ | 0u /* k */);

    struct probe_args p = {.addr = kip_addr, .value = 0};
    run_fault_case(1, child_load, &p, kip_addr, (unsigned)mpu_probe_load_ip,
                   L4_readable);
}

static void case_survive_reuse(void)
{
    /* After all the faults and deletes above, a freshly spawned child
     * must still run owned accesses normally: the kernel, this address
     * space and the TCB slots survived. */
    run_owned_case(1, child_owned_rw, NULL, "survive_reuse: spawn failed");
    run_owned_case(2, child_owned_ro, NULL, "survive_reuse: spawn failed");
}

/* ------------------------------------------------------------------------- */
/* Suite entry point                                                         */
/* ------------------------------------------------------------------------- */

void itest_suite_main(void)
{
    kip_addr = (unsigned)L4_kernel_interface(NULL, NULL, NULL);

    static const struct itest_case cases[] = {
        {"owned_rw", case_owned_rw},
        {"owned_ro", case_owned_ro},
        {"owned_kip", case_owned_kip},
        {"write_ro", case_write_ro},
        {"write_kip", case_write_kip},
        {"unmapped_read", case_unmapped_read},
        {"unmapped_write", case_unmapped_write},
        {"exec_xn", case_exec_xn},
        /* Pager resolve-and-resume: the pager replies to a pagefault
         * with a map item and the faulter resumes. Runs before
         * unmap_kip, which revokes this AS's KIP mapping. */
        {"pager_resolve_map", case_pager_resolve_map},
        {"pager_resolve_denied", case_pager_resolve_denied},
        /* Unmap provenance (L4 X.2 §4.2 recursive unmap) and the
         * issue-#60 broad-nuke regression. Run before unmap_kip. */
        {"unmap_provenance_cascade", case_unmap_provenance_cascade},
        {"unmap_broad_noop", case_unmap_broad_noop},
        /* unmap_kip revokes the KIP mapping for the whole address space;
         * keep it after every case that still needs the KIP. */
        {"unmap_kip", case_unmap_kip},
        /* Authorization boundaries: attack attempts must be rejected
         * without destabilizing the system. */
        {"no_as_escalation", case_no_as_escalation},
        {"space_control_denied", case_space_control_denied},
        {"delete_root_denied", case_delete_root_denied},
        {"privload_denied", case_privload_denied},
        {"survive_reuse", case_survive_reuse},
    };
    itest_run("itest_mpu", cases, sizeof(cases) / sizeof(cases[0]));
}

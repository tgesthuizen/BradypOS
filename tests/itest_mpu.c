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
#include <l4/errors.h>
#include <l4/ipc.h>
#include <l4/kip.h>
#include <l4/schedule.h>
#include <l4/space.h>
#include <l4/thread.h>
#include <l4/time.h>
#include <stddef.h>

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

/* Fault case: the child must fault; the kernel must deliver a pagefault
 * IPC whose reason bits, fault address (MR1) and fault IP (MR2) match
 * the expectations exactly. The child is deleted afterwards (the pager
 * policy for these probes is "faults are fatal"; resolving faults via
 * map-item replies is root's job, not this suite's). */
static void run_fault_case(unsigned slot, itest_thread_fn fn, void *arg,
                           unsigned expect_addr, unsigned expect_ip,
                           unsigned expect_reason)
{
    const L4_thread_id child = itest_thread_spawn(slot, fn, arg);
    ITEST_CHECK_MSG(child != L4_NILTHREAD, "fault case: spawn failed");
    if (child == L4_NILTHREAD)
        return;
    L4_thread_id from;
    const L4_msg_tag_t tag = recv_child(child, &from);
    if (L4_ipc_failed(tag))
    {
        ITEST_CHECK_MSG(false, "no pagefault IPC (timeout; MPU not enforced?)");
    }
    else if (!L4_is_pagefault_tag(tag))
    {
        ITEST_CHECK_MSG(false, "child completed without faulting (MPU not "
                               "enforced?)");
    }
    else
    {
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
    }
    itest_thread_delete(slot);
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

/* Attack: unprivileged space_control. The syscall maps the caller-chosen
 * KIP/UTCB areas into the target AS; before the privileged-caller guard
 * an unprivileged thread could map arbitrary rights over arbitrary
 * ranges (e.g. RWX over kernel memory) into a fresh AS. Must be
 * rejected. */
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
        /* unmap_kip revokes the KIP mapping for the whole address space;
         * keep it after every case that still needs the KIP. */
        {"unmap_kip", case_unmap_kip},
        /* Authorization boundaries: attack attempts must be rejected
         * without destabilizing the system. */
        {"no_as_escalation", case_no_as_escalation},
        {"space_control_denied", case_space_control_denied},
        {"delete_root_denied", case_delete_root_denied},
        {"survive_reuse", case_survive_reuse},
    };
    itest_run("itest_mpu", cases, sizeof(cases) / sizeof(cases[0]));
}

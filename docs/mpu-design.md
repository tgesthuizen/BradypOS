# MPU support design — BradypOS kernel

Status: design document for the MPU (memory protection) feature branch.
Author: Mistral Vibe (agent), for review by the project owner.

This document first lists the behaviors dictated by the L4 X.2
specification (`docs/l4-x2-r7.pdf`, "L4 Reference Manual X.2 rev 7") that
concern memory protection, then the hardware capabilities and limits of
the RP2040 (Cortex-M0+, ARMv6-M PMSAv6 MPU, per ARM DDI0419E), then the
implemented architecture and its deliberate MVP constraints.

---

## 1. Behaviors dictated by L4 X.2

Citations are to `l4-x2-r7.pdf` page/section numbers.

### 1.1 Fpages and access rights (§4.1, p. 40)

- Fpages are regions of the address space, size 2^s with s >= 10 (this
  implementation uses 512-byte pages, s >= 9), base address 2^s-aligned.
- Each fpage carries rwx access rights. "A bit set to one permits the
  corresponding access to the newly-mapped/granted page **provided that
  the mapper itself possesses that access right**." -> effective rights of
  a map/grant are `snd_rights AND mapper_rights`; a mapper can restrict
  but never widen rights.
- "Processor architectures may impose restrictions on the access-right
  combinations. However, read-only (including execute), rwx = 101, and
  read/write/execute, rwx = 111, should be valid for any processor
  architecture."

### 1.2 MapItem (§5.2, p. 55)

- Two-word descriptor: MR i = `snd base/1024 (22) | 0 (6) | 100C`,
  MR i+1 = `snd fpage (28) | 0rwx`.
- "A map operation is a **no-op within the same address space**."
- Effective rights = snd fpage rights AND the mapper's own rights on that
  fpage.
- "Pages already mapped in the mappee's address space that would conflict
  with new mappings are **implicitly unmapped** before new pages are
  mapped."
- "Access rights can not be revoked by mapping. The access rights of the
  resulting mapping are a bitwise OR of the existing and the new
  mapping's access rights" (extension only when the very same mapping
  already exists: same mapper AS, same source address, same destination,
  same object).
- Send-base semantics define which sub-region is transferred when snd
  fpage and receive window sizes differ.

### 1.3 GrantItem (§5.3, p. 57)

- Same descriptor shape with type `101C`.
- Like a map, but the fpage is **handed over**: conflicting pages in the
  grantee are implicitly unmapped and **the granter loses access** to the
  fpage (until it is mapped back).

### 1.4 Unmap (§4.2, p. 42)

- Syscall with control word `f (1) | k (6)`: MR 0..k hold the fpages.
- `f = 0`: the fpages are unmapped **recursively in all address spaces in
  which threads of the current address space have mapped them before, but
  remain unchanged in the current address space**.
- `f = 1`: additionally unmapped in the current address space.
- Per fpage, the rwx bits select which rights are revoked: "Any access
  bit set to 1 revokes the corresponding access right. A 0-bit specifies
  that the corresponding access right should not be affected." Examples:
  `=0111` complete unmap, `=0010` revoke writability only (page becomes
  read-only), `=0000` no unmap (status read only).
- Output: the R/W/X **status bits** (Referenced/Written/eXecuted) of all
  processed pages are OR-ed and delivered in MR 0..k, and reset.
- "No pagefaults will happen."

### 1.5 Acceptor / receive window (§5.7, p. 66)

- BR0 holds the acceptor: an RcvWindow fpage (without rights) that
  specifies the address-space window in which mappings and grants are
  accepted. "Nilpage denies any mapping or granting;
  CompleteAddressSpace accepts any mapping or granting."

### 1.6 Pagefault protocol (§7.3, p. 82)

- "A thread generating a pagefault will cause the kernel to
  **transparently generate a pagefault IPC to the faulting thread's
  pager**."
- To pager: MR0 = message tag with `u = 2`, `t = 0`, label `-2` in the
  top 12 bits (bits 20..31 = 0xFFE) and the **fault reason rwx in bits
  16..19** (bit 18 = r read fault, bit 17 = w write fault, bit 16 = x
  execute fault; same bit order as fpage rights). MR1 = **fault
  address**, MR2 = **faulting user-level IP**.
- "On processors that do not differentiate between read and execute
  accesses, x is never set. Read and execute accesses will both be
  reported by the r bit." (ARMv6-M *does* differentiate via the MPU XN
  bit, so execute faults are reported with x.)
- The pager replies with `u = 0`, `t = 2`, label 0 and a MapItem or
  GrantItem in MR 1..2; "the kernel accepts mappings or grants into
  [the complete address space] on behalf of the faulting thread"; the
  faulting thread then resumes.
- "The behavior of the faulting thread is undefined if the pager does not
  exactly follow this protocol."

### 1.7 Space Control (§4.3, p. 44)

- Creates address spaces and associates KIP/UTCB areas with them. The
  KIP and the UTCB area are kernel-mapped objects present in every
  address space.

---

## 2. Hardware: RP2040 / Cortex-M0+ / ARMv6-M PMSAv6

Verified against ARM DDI0419E (ARMv6-M Architecture Reference Manual),
sections B3.5 (PMSAv6), B2.3.3 (CheckPermission), B1.5 (exception model).

- **MPU with 8 regions** (MPU_TYPE.DREGION = 8), unified instruction/data
  regions. Registers at 0xE000ED90 (TYPE), 0xE000ED94 (CTRL), 0xE000ED98
  (RNR), 0xE000ED9C (RBAR), 0xE000EDA0 (RASR). Privileged access only.
- **Region model**: base address (RBAR) + size 2^(SIZE+1) with
  SIZE >= 7 (minimum 256 bytes), base naturally aligned to size; per-region
  ENABLE; 8 subregions disable-able via SRD; **highest matching region
  number wins** on overlap.
- **Access permissions**: AP[2:0] (RASR bits 26:24) with the classic
  encoding (000 none, 001 priv-RW, 010 priv-RW/user-RO, 011 full,
  101 priv-RO, 110/111 RO); **XN bit (RASR bit 28)** — execute-never is
  supported on ARMv6-M, so read/write/execute rights can be enforced
  independently (fetch requires read permission AND XN=0).
- **MPU_CTRL**: ENABLE (0), HFNMIENA (1), PRIVDEFENA (2). With
  PRIVDEFENA=1 the default memory map acts as a **background region for
  privileged accesses** (regions still take precedence when they match).
  With HFNMIENA=0, HardFault/NMI handlers execute with the default map
  (full privileged access) — important for the kernel's fault handler.
- **PPB accesses (0xE000E000-0xE000EFFF) and exception vector fetches
  always use the default memory map**; system space (>= 0xE0000000) is
  always XN and privileged-only.
- **Faults**: ARMv6-M has no MemManage exception; every MPU violation
  raises a **HardFault**. There is **no MMFAR/fault-status register**:
  the faulting data address is not available from hardware; only the
  stacked exception frame (r0-r3, r12, lr, pc, xPSR) and EXC_RETURN.
  - Instruction-fetch fault: stacked PC = the faulting fetch address.
  - Data-access fault: stacked PC = the faulting load/store instruction;
    the data address must be recovered by decoding the instruction.
- **Privilege model**: CONTROL.nPRIV selects Thread-mode privilege;
  Handler mode is always privileged. Exception entry leaves nPRIV
  unchanged (handler mode ignores it); exception return to Thread mode
  drops to unprivileged if nPRIV=1, and the hardware **unstacking is then
  performed as unprivileged accesses** (the incoming thread's stack must
  be readable through its own MPU regions). Exception-entry stacking is
  performed with the interrupted context's privilege (user stacks must be
  writable). MSR to CONTROL requires an ISB afterwards.

### Consequences for the port

1. User programs must run **unprivileged** (nPRIV=1) for the MPU to
   restrict them; the kernel and the trusted root task run privileged
   (nPRIV=0) and keep full access via PRIVDEFENA.
2. The kernel programs the MPU regions on every context switch to an
   unprivileged thread, before the exception return, and sets
   CONTROL.nPRIV accordingly.
3. Since there is no fault-address register, the kernel recovers data
   fault addresses by decoding the faulting Thumb instruction
   (r4-r11 are not stacked, so the HardFault entry saves them).
4. Execute protection is enforceable (XN), so L4's rwx rights map onto
   hardware almost directly; the only inexpressible combinations are
   write-only and execute-only (fetch requires read), which are widened
   to include read — a documented platform restriction explicitly
   permitted by L4 X.2 §4.1.

---

## 3. Implemented architecture

### 3.1 Address spaces and mappings

BradypOS has a single physical address space (no MMU); L4 "address
spaces" are logical protection domains. Each `struct as_t` now carries a
**mapping list**: up to `AS_MAX_MAPPINGS = 8` entries
`{ base, size_log2, rights, mapper_as, snd_base }` — one entry per MPU
region, since L4 fpages are power-of-two sized and (when constructed
correctly) size-aligned, i.e. **one fpage mapping = one MPU region**.
`mapper_as`/`snd_base` record **mapping provenance** (which AS mapped
this entry in, and from which source address) for spec-conformant
recursive unmap (see 3.5).

- Mapping lists are maintained **only for unprivileged address spaces**.
  Privileged ASes (the root task's AS; kernel threads have no AS) have
  full hardware access via PRIVDEFENA and need no regions.
- Invariant: a thread's AS mapping list changes only while that thread
  is not running (all changes happen on the kernel thread during
  syscall/IPC processing), so regions programmed at context switch are
  always consistent.

**Memory budget (static pools only — the kernel has no dynamic
allocator):** `struct as_mapping` grew from 12 to 20 bytes with
provenance, `sizeof(as_t)` from 116 to 180 bytes, and the static
`as_pool[16]` from 1856 to 2880 bytes (+1024 B). The kernel's release
bss grew from 5144 to 6168 bytes (+20%; 2.3% of the RP2040's 264 KiB
SRAM). Kernel bss shrinks root's program heap 1:1 (root's heap starts
at the highest loaded bss), so the provenance investment costs programs
~1 KiB of heap — the price of spec-conformant recursive unmap without
a global scan (issue #60).

### 3.2 Privilege separation

- Kernel threads (kern, idle; `as == NULL` with a low thread number)
  and all threads in the root task's AS run **privileged**
  (CONTROL.nPRIV=0). The root thread also runs privileged during the
  boot window before its first space_control call (it starts without
  an AS and assigns itself one immediately). Privilege follows the
  L4 X.2 p.7 definition — threads belonging to the initial boot-time
  address space are privileged; BradypOS records the root task's AS as
  that initial AS (`as_is_privileged()` in kern/memory.c, replacing
  the former per-AS `privileged` flag).
- All other address spaces run **unprivileged** (nPRIV=1).
- The root task is the trusted init (sigma0 role): it must write freshly
  allocated heap pages before mapping them into children, which cannot
  be expressed with a static region set — hence privileged root.
  Documented trust decision.
- **Becoming privileged** (who may run inside the root task's AS): root
  starts a program in its own AS only when the boot configuration says
  so — the inittab action `privload` (vs `spawn`) marks privileged
  programs, and mkdist emits it for components whose CMake target sets
  PRIVILEGED_MAIN. At runtime root honors ROOT_PRIVLOAD spawn requests
  only from requesters it itself started via a privload (the sequential
  test driver), so privilege delegations flow from the inittab as a
  capability and no unprivileged requester can elevate itself or
  others. A privileged main takes its UTCB from root's UTCB area
  (usr/root/data.s, 2048 bytes: root +0, romfs server +192, two
  privileged-spawn blocks at +384/+960, each reserving the main slot
  plus the test framework's +192/+384 child slots); the pool is bounded
  and further privileged spawns are refused cleanly.
- **Authorization (partially implemented; full strict-spec enforcement
  is planned)**: L4 X.2 marks ThreadControl, SpaceControl,
  ProcessorControl and MemoryControl **[Privileged Systemcall]**
  (§2.4 p.23, §2.5, §6.3, §6.4) and defines privileged threads as
  those belonging to the initial boot-time address space (p.7).
  BradypOS currently enforces this only partially — unprivileged
  callers must not be able to join or
  leave privileged address spaces or reconfigure them:
  - `space_control` requires a privileged caller (kernel threads and
    root; root is the only legitimate caller -- it configures every AS
    it creates), **with one self-service exception**: an unprivileged
    pager may initialize the address space of a thread it created
    (pager == caller, user-numbered, not root) when that thread is
    still unassigned (`as == NULL`, the thread_control
    dest==space_specifier path) or its AS exists but has no UTCB area
    yet (a retried, previously failed initialization). The fresh AS is
    unprivileged, the KIP area is pinned to the kernel's own KIP
    fpage, and the UTCB area must be well-formed and fully covered by
    a single mapping of the caller's own AS carrying at least R|W --
    so the fixed-R|W UTCB mapping cannot become a backdoor for mapping
    peripherals or flash into a fresh AS, and the caller gains no
    access it did not already have. This exception is what makes the
    L4 pager model usable from unprivileged tasks: resolving a
    pagefault with a map-item reply requires the faulter to live in a
    different AS than the pager (a same-AS map is a spec no-op), and
    creating that AS needs space_control. Reconfiguring a live AS
    stays privileged-only. `alloc_as` exhaustion returns an error
    instead of panicking, since unprivileged callers can now create
    address spaces.
  - `thread_control` create/modify/delete reject unprivileged callers
    targeting privileged threads or using a privileged AS as space
    specifier (joining root's AS would otherwise be a trivial
    privilege escalation via the PRIVDEFENA background region).
  - `switch_context` computes privilege from the AS *and* the thread
    number (kernel threads are `as == NULL` with low thread numbers)
    and panics if a user-numbered thread without an AS ever becomes
    runnable -- fail-closed instead of silently granting full hardware
    access.

### 3.3 Region programming

- MPU detection (`mpu_init`): MPU_TYPE.DREGION != 0 **plus** an
  MPU_CTRL write/readback check. The readback matters because some
  emulators return 0xffffffff for unimplemented peripheral reads, which
  fakes a nonzero DREGION; without the check the kernel would program
  region registers that are silently dropped and drop user threads to
  nPRIV=1 on a target that cannot enforce anything. With no MPU
  detected, everything stays privileged (pre-MPU behavior).
- MPU enabled once at kernel init with `PRIVDEFENA=1`, `HFNMIENA=0`.
- On every context switch to an unprivileged thread, the PendSV path
  programs regions 0..n-1 from the thread's AS mapping list and sets
  CONTROL.nPRIV=1 (+ISB) before the exception return; switches to
  privileged threads set nPRIV=0 and leave the (harmless) regions in
  place — all user regions are programmed with privileged RW (AP 010/011),
  so privileged execution is never hindered by leftover regions.
- L4 rights -> region attributes (after the mapper-rights AND):
  - any of rwx set implies read on this hardware (fetch needs read);
  - `w` set -> AP=011 (full access), else AP=010 (priv RW, user RO);
  - `x` clear -> XN=1, else XN=0;
  - no rights -> no region (unmapped: faults for unprivileged, passes
    for privileged via the background region).
- All regions use Normal memory attributes (TEX=0, C=1, B=1).
- **Flash regions are always executable** (XN forced off for bases in
  the XIP flash window 0x10000000..0x11000000, kern/mpu.c
  mpu_program_regions). Reason: regions left programmed from a previous
  AS stay live while privileged code runs (switch_context only
  reprograms for unprivileged incoming threads), and XN blocks fetches
  at every privilege level, taking precedence over the PRIVDEFENA
  background region -- a user flash window mapped without x (windows
  outward-round and can over-cover neighboring romfs content) could
  otherwise fault privileged fetches from kernel flash and panic the
  kernel. Flash holds the trusted romfs image, so execute permission
  there is not a boundary this port enforces; XN stays enforced on SRAM
  and MMIO, where execute-protection matters (itest_mpu.exec_xn).

### 3.4 Mapping side effects (IPC map/grant items)

`copy_payload()` (kern/syscall/ipc.c) now applies the address-space side
effects dictated by L4 X.2 §5.2/§5.3 when delivering map/grant items:

- Same-AS map/grant: no-op (spec §5.2), words still delivered.
- Receiver acceptor (BR0 RcvWindow) must cover the snd fpage, else the
  mapping is not applied.
- Effective rights = snd rights AND sender's rights on the fpage
  (privileged senders have full rights).
- Conflicting receiver mappings are implicitly unmapped; identical
  existing mappings get rights OR-ed (extension), never revoked.
- Grant items additionally remove the fpage from the (unprivileged)
  sender's AS.
- Region budget exceeded or malformed (non-size-aligned) fpage: the IPC
  fails with E=1 / `L4_ipc_error_message_overflow` (clean failure; e.g.
  program loading fails instead of silently running unprotected).
- Fresh threads get BR0 = "accept complete address space" from
  `write_utcb()` so that root can push a new program's segment mappings
  before the pager start protocol (BradypOS convention; threads may
  install their own acceptor afterwards).

### 3.5 Unmap syscall

`syscall_unmap()` implements L4 X.2 §4.2 for the mapping lists:
per-fpage right revocation (rwx bits), `f=1` also revokes in the
caller's AS, `f=0` leaves the caller's AS unchanged and revokes
**recursively in the address spaces holding mappings derived from the
caller's** — follows the `mapper_as` provenance chain transitively
(`as_unmap_recursive` in `kern/memory.c`, a fixpoint over a bitmask of
AS pool indices, bounded by the total entry count) instead of scanning
all address spaces blindly. Entries whose rights drop to zero are
removed. Two gates keep the operation bounded and safe:

- **Possession gate**: an fpage no single mapping of the caller's AS
  covers (with at least one of the revoked rights) is a no-op.
  Privileged callers hold everything. This closes the cross-AS denial
  of service of issue #60 (a broad fpage like base=0/size_log2=31
  cannot revoke anything anywhere) and matches the spec's "no
  pagefaults will happen" (unmap never affects what the caller does
  not possess).
- **Provenance gate**: only entries whose `mapper_as` chain reaches the
  caller (directly or transitively) are cascade-revoked; unrelated
  address spaces are never touched.

Status bits R/W/X are returned as 0 (ARMv6-M has no accessed/dirty
bits) — documented deviation. Entries partially overlapping an unmap
fpage have the revoked bits cleared on the whole entry (documented
approximation; exact-fpage unmaps — the case root uses — are exact).

### 3.6 Fault handling (pagefault protocol, L4 X.2 §7.3)

On a HardFault from an unprivileged user thread:

1. The HardFault entry (naked wrapper) saves r4-r11 (not stacked by
   hardware) and calls the C handler with the exception frame.
2. Fault classification:
   - If the stacked PC lies inside an executable mapping of the
     faulting thread's AS, the fetch was legal -> **data fault**: decode
     the Thumb instruction at PC (all Thumb-1 load/store forms:
     register/immediate/SP-relative/literal offsets, LDM/STM, push/pop)
     using the stacked registers + saved r4-r11 + recomputed SP to
     recover the data address and access type (read/write).
   - Otherwise -> **instruction-fetch fault**: fault address = stacked
     PC, reason x (execute).
   - Undecodable instruction -> thread is killed (documented).
3. If the thread's pager is nil/invalid, or the thread is root or a
   kernel thread -> existing behavior (kill / panic).
4. Otherwise the kernel writes the pagefault message into the faulting
   thread's UTCB (MR0 tag: u=2, t=0, label field = 0xFFE0 | rwx with
   r=bit2/w=bit1/x=bit0 of the low nibble, i.e. bits 20..31 = 0xFFE and
   bits 18/17/16 = r/w/x; MR1 = fault address; MR2 = faulting IP) and
   marks the thread **TS_SEND_BLOCKED with ipc_from = pager** — the
   thread now looks exactly like a thread that sent a message to its
   pager and awaits the reply. No kernel-thread involvement is needed:
   when the pager next blocks in receive, the existing IPC machinery
   finds the blocked sender and delivers the message
   (`copy_payload` reads the pre-written MRs; the pager sees the
   faulting thread's id as sender).
5. When the pager's recv completes the faulting thread's "send", the
   kernel marks it **TS_RECV_BLOCKED from the pager** (instead of the
   normal receive-phase drain, which would read garbage IPC arguments
   from the fault context).
6. The pager replies with a map/grant item (u=0, t=2): delivered through
   the normal IPC path; the map side effect (3.4) applies the mapping to
   the faulting thread's AS and the thread is made runnable — it resumes
   at the stacked PC and re-executes the faulting instruction. A pager
   that instead deletes the thread (or never replies) leaves it
   blocked/dead — per spec, behavior is undefined if the pager does not
   follow the protocol.

Root's IPC loop gains a pagefault handler (label 0xFFE0 mask): it
records the fault (address, IP, reason) in a small table and deletes
the faulting thread (default policy: faults are fatal; resolving faults
by mapping is possible via the same reply path but not used by root
yet).

**Verification gap**: step 6 (pager replies with a map item and the
faulting thread resumes at the stacked PC) is implemented but not
exercised by any test: the itest framework's children share the
parent's AS, so a same-AS map reply is a no-op and a fault at a
specific address cannot be resolved with the pages ROOT_ALLOC_MEM
hands out (root chooses the address). Both root and itest_mpu use the
delete policy. The resume path should get a dedicated test once a
pager can supply a page at a chosen address.

### 3.7 Userspace adaptations

- **root ELF loader** (usr/root/exec.c):
  - rw PT_LOAD: allocated as a **power-of-two sized, power-of-two
    aligned** block (new `alloc_pages_aligned()` in root, backed by a new
    `linked_list_alloc_pages_aligned()` in lib/buddy), size rounded up to
    a power of two; the whole block is mapped RW (XN) — data/stack become
    non-executable.
  - rox PT_LOAD (flash): mapped as a single **outward-rounded
    power-of-two window** (base aligned down, size rounded up until the
    segment fits) with R+X rights — one region per program.
  - Known drivers get extra MMIO mappings (`driver_mmios` in
    usr/root/exec.c): pl011 receives four 16 KiB windows -- UART0
    (0x40034000), RESETS (0x4000c000), IO_BANK0 (0x40014000) and
    PADS_BANK0 (0x4001c000), each RW+XN. 16 KiB (not 4 KiB) because the
    rp2040_utils mmio helpers (mmio_set32/clear32/xor32/
    write_masked32) access the RP2040 atomic register aliases at
    peripheral_base + 0x1000 (XOR) / +0x2000 (SET) / +0x3000 (CLR),
    which lie in the three pages after the peripheral's own page. Each
    window covers exactly one peripheral plus its aliases; all bases
    are naturally 16 KiB aligned. pl011 therefore uses 7 of the 8
    regions (KIP + flash + rw block + 4 MMIO).
- **root memory server** (usr/root/memory.c): ROOT_ALLOC_MEM allocations
  are power-of-two aligned (the requested fpage size is already a power
  of two), so granted fpages are valid MPU regions. Grant-item delivery
  now works (3.4), which also fixes the documented malloc/mmap kernel
  gap.
- **KIP** (kern/kip.s): `the_kip` alignment raised to 1024 bytes so the
  1 KiB KIP fpage is a valid, exactly-sized MPU region containing only
  KIP objects (the .kipbss reservation already pads to the_kip+1024).
- **Address-space cleanup**: deleting the last thread of an AS frees the
  AS slot (refcounting added; previously ASes leaked).

---

## 4. MVP constraints and known deviations (deliberate)

1. **At most 8 mappings per unprivileged address space** (MPU region
   count). Baseline demand per program: rox flash window (1) + rw block
   (1) + KIP (1) = 3, leaving 5 for ROOT_ALLOC_MEM/mmap grants. Excess
   mappings fail the IPC cleanly.
2. **rox flash windows over-cover**: the outward-rounded power-of-two
   window can include neighboring romfs content (read-only exposure
   within flash; flash is immutable and part of the trusted image).
3. **rw blocks are rounded up to power-of-two sizes** (internal
   fragmentation in the root heap, e.g. 9 KiB -> 16 KiB).
4. **Root and kernel threads are privileged** (trusted computing base);
   protection applies between unprivileged programs and against them
   (kernel memory, other programs' pages, RO pages, XN pages).
5. **Unmap status bits R/W/X always read 0** (no accessed/dirty bits in
   ARMv6-M); partial-overlap unmaps revoke on the whole entry.
6. **Data-fault addresses are recovered by instruction decode**; an
   undecodable faulting instruction kills the thread instead of
   notifying the pager.
7. **Send-base subtleties** of map/grant items (snd fpage larger/smaller
   than the receive window) are not implemented; the snd fpage must fit
   the receive window.
8. **Grant from a privileged sender does not revoke the sender's
   access** (privileged hardware access cannot be revoked by region
   programming; root remains the memory owner).
9. **Emulator**: rp2040js 1.4.4 does not model the MPU; a patch
   (tests/emulator/rp2040js-mpu.patch) adds PMSAv6 emulation per ARM
   DDI0419E for testing. Simplifications there: no memory-attribute
   modeling, no MPU checks on exception stacking/unstacking/vector
   fetches.
10. **Unmap provenance approximations** (all safe-direction —
    under-revocation or range-limited, never a blind global scan):
    orphaned entries (NULL mapper, e.g. after their mapper AS was
    freed) are never cascade-revoked; the provenance of a mapping
    covered by an existing superset entry is not recorded (covered
    no-op in `as_map`); the cascade is range-limited to the unmap
    fpage (plus whole-entry spillover from the partial-overlap
    approximation); and the possession gate requires a SINGLE mapping
    covering the whole fpage, so an fpage covered only by the union of
    several adjacent mappings counts as not possessed (no-op).
11. Pages of exited programs are not reclaimed by root yet (pre-existing
    limitation, amplified by power-of-two rounding; the test
    distributions fit the heap with margin).
12. **The KIP can be unmapped** (L4 X.2 §2 says the kernel-interface
    page "can not be unmapped"): BradypOS records the KIP as a regular
    AS mapping (root maps it via space_control), so `L4_unmap` revokes
    it like any other fpage. `itest_mpu.unmap_kip` pins this current
    behavior; a future kernel should special-case the KIP, and the test
    must then be re-targeted.
13. **Unmap with f=0 does not revoke in the caller's own AS** -- this is
    spec-correct (L4 X.2 §4.2: f=0 leaves the current address space
    unchanged), but it means the spec's own `Unmap(fpage)` convenience
    function (control=0) never revokes anything in the caller's AS.
    Callers that want self-revocation must pass f=1 (control bit 6).

---

## 5. Test strategy and verification status

- Suite `tests/itest_mpu.c` (17 cases, image spec `tests/dist/mpu.yaml`,
  runner mode `tests/run-integration-tests.sh --mpu`). Framework child
  threads share the binary's AS and the parent is the children's pager,
  so pagefault IPCs are received directly by the test; all waits use a
  finite receive timeout (200 systick ticks) so a broken kernel fails a
  case instead of hanging the suite. Fault-IP checks are exact: the
  faulting load/store instructions live in naked asm stubs at exported
  labels (`mpu_probe_load_ip`/`mpu_probe_store_ip`).
  - `owned_rw`, `owned_ro`, `owned_kip`: legitimate accesses to owned
    memory (RW data, RO flash, KIP) complete normally.
  - `write_ro`, `write_kip`: stores to RO memory fault; pagefault IPC
    reason=w, MR1 = exact address, MR2 = exact faulting IP.
  - `unmapped_read`, `unmapped_write`: unmapped accesses fault with the
    right reason bits and address.
  - `exec_xn`: fetch from an XN region faults, reason=x, MR1 == MR2 ==
    the fetch target.
  - `unmap_kip`: `L4_unmap` with f=1 revokes the (exactly one region)
    KIP mapping; a later child read faults as unmapped. Runs late
    because the KIP stays revoked; write probes use non-destructive
    values so no-MPU targets stay uncorrupted.
  - `unmap_provenance_cascade`: spec-conformant recursive unmap
    (L4 X.2 §4.2). A child in a fresh AS faults on its first store;
    the suite resolves it with a map item, so the child's mapping
    records the suite's AS as its mapper (provenance). The child loops
    incrementing a result page; the suite then (1) unmaps (f=0) an
    unrelated range it holds but the child never received -- negative
    test, the child must keep looping and no fault may arrive,
    (2) partially revokes the target range (r only) -- the child's
    derived entry keeps w, stores keep succeeding (exercises the
    partial-clear path and proves the cascade fixpoint terminates),
    (3) fully revokes (rw) -- the cascade must revoke the child's
    derived mapping and the child faults on its next store.
  - `unmap_broad_noop`: regression for issue #60 (cross-AS DoS). Broad
    nuke fpages (base=0, size_log2=31, rwx; f=0 and f=1) that no
    single mapping of the caller covers must be no-ops: a looping
    child in another AS keeps looping, and the caller's own AS and
    KIP stay intact. Fail-before verified: with the possession gate
    removed, the case FAILs with "child stopped (cross-AS
    revocation!)".
  - `pager_resolve_map`, `pager_resolve_denied`: the pager protocol's
    second half (added after review found the resolve path untested
    and unreachable from unprivileged tasks). A child in a FRESH
    address space (built like root builds programs: thread_control
    create unassigned, space_control self-service, map items through
    the pager-message path, pager start protocol) faults on a store;
    the suite -- its pager -- verifies the pagefault IPC and replies
    with a map item (u=0, t=2). `pager_resolve_map` checks the child
    resumes, re-executes the store successfully, preserved its
    fault-time stacked r0 (the value travels in r0 on purpose), and
    that the reply was accepted despite the child's nilled acceptor
    (§7.3 bypass). `pager_resolve_denied` replies with a map item for
    a range the pager holds no rights on: effective rights are zero,
    nothing may be mapped, and the child must re-fault -- a pager
    reply must never escalate rights. `space_control_denied` also
    covers the self-service boundaries (foreign pager, UTCB area
    outside the caller's R|W memory).
  - `no_as_escalation`, `space_control_denied`, `delete_root_denied`:
    attack attempts against the authorization boundaries (joining
    root's privileged AS via thread_control modify, unprivileged
    space_control, deleting root) must be rejected with
    L4_error_no_privilege.
  - `survive_reuse`: after all faults/deletes/attack attempts, fresh
    children still run (kernel, AS and TCB slots survive).
- **Verified**: all 17 cases PASS on rp2040js 1.4.4 +
  tests/emulator/rp2040js-mpu.patch (13 suites / 85 cases for the whole
  mpu image; the patch's own 9 MPU unit tests and the stock 333 vitest
  tests also pass), on a MinSizeRel+LTO release build in the emulator,
  and **on real RP2040 hardware** (see below; the hardware run predates
  the provenance change — re-verification on silicon is pending,
  hardware currently detached). On the unpatched emulator (pre-MPU
  baseline kernel + current mpu image) the owned-access cases PASS and
  the enforcement-dependent cases FAIL cleanly with "MPU not
  enforced?" messages — the graceful no-MPU path works and the suite
  has teeth. Fail-before verified for the new cases: with the
  possession gate removed, `unmap_broad_noop` FAILs with "child stopped
  (cross-AS revocation!)".
- **Regression**: the default sequential image stays green (12 suites /
  67 cases) on both the patched and the unpatched emulator; `--standard`
  (6/6) and `--libc` (26/26, grant items now delivered) also pass, as
  does a MinSizeRel+LTO release build run in the emulator (17/17
  itest_mpu cases, 85 cases total).
- **Independent review fixes** (fresh-eyes review of the full diff):
  - copy_payload MR-file bound (u+t must fit MR1..MR15; odd t rejected)
    -- fixes an out-of-bounds write into the receiver's BR0 that
    itest_payctl.mr_file_boundary_16 demonstrated (that case and odd_t
    now PASS; removed from expected-failures.txt).
  - Authorization guards (see 3.2) against privilege escalation via
    thread_control/space_control.
  - fpage_contains_object rewritten with 64-bit arithmetic (32-bit wraps
    made the containment check pass for almost any fpage).
  - LDMIA/STMIA fault address reports Rn (first access), not
    Rn + 4*ctz(reglist).
  - copy_payload no longer clobbers the fault-time r0 of a
    pagefault-parked receiver; pager replies bypass the faulter's
    acceptor (complete address space, per X.2 §7.3).
  - Flash regions are always executable (see 3.3) so stale user regions
    cannot block privileged fetches.
  - romfs VFS_MAP replies now send naturally aligned power-of-two
    fpages (previously misaligned/under-sized via floorlog2).
- **Pre-existing issues found during review, NOT fixed here** (out of
  scope; filed as Gitea issues #48-#59 for follow-up): no authorization
  on thread_control beyond the privileged-AS guards (L4-style
  cooperative model -- e.g. cross-AS pager_start messages, #52); AS
  sibling-list maintenance on delete/AS-move (stale first_thread,
  missing relink, #48); handle_ipc_free frees client-supplied ranges
  without validation (#50); multi-item IPC is not atomic on failure
  (#51); space_control on kernel-thread targets (#53, fixed in PR #61);
  unmap status bits always 0 (#56, hardware limit); partial-overlap
  revocation whole-entry (#57); 8-mappings-per-AS cap (#58); no
  kernel-stack high-water monitoring (#59, fixed in PR #62). The
  unmap global revocation scan (#49) and the cross-AS unmap DoS (#60)
  are fixed by the provenance change described in 3.5.
- **Found during real-hardware verification, NOT fixed here**
  (pre-existing, reproduced on the unmodified baseline): the
  term-service output path loses UART bytes when lines are emitted
  faster than 115200 baud drains. pl011's TERM_WRITE handler fills the
  HW TX FIFO once, non-blocking, and replies with the count written;
  the client (tests/framework/itest.c term_write) retries short writes
  but gives up when an attempt writes 0 bytes (FIFO still full)
  instead of yielding and retrying, and itest_print_line ignores the
  return value. Invisible in the emulator (its UART drains
  instantly); on hardware at release-build speed, back-to-back protocol
  lines lose content. Observed on both the MPU branch and the
  pre-MPU baseline release image.
- **Real-hardware verification: DONE** (for the pre-provenance state,
  15 cases; the provenance change adding cases 16-17 is emulator-
  verified only so far — hardware detached, re-run pending).
  RP2040 Pico + Raspberry Pi
  Debugprobe (CMSIS-DAP), OpenOCD 0.12 (`rp2040.core0/1`), GDB
  `monitor program <image> 0x10000000 verify` + `monitor reset run`;
  UART0 TX (GP0, 115200 8N1) captured through the probe's CDC-ACM
  (/dev/ttyACM0). Both the Debug and the MinSizeRel+LTO release mpu
  images boot and run the full distribution: **all 15 itest_mpu cases
  PASS on silicon** (Debug build captured completely; release build
  driver-confirmed 0 suite failures, with 3 protocol lines lost to the
  UART issue above). The exact fault-IP checks (MR2 == the faulting
  instruction) pass on hardware, confirming the synchronous-fault
  ThisInstrAddr() assumption the emulator simplifies; the only
  failures in the run are the 3 known expected failures (pshint,
  presvd, pctrl).

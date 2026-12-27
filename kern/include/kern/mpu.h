#ifndef BRADYPOS_KERN_MPU_H
#define BRADYPOS_KERN_MPU_H

/* ARMv6-M PMSAv6 MPU driver (ARM DDI0419E, section B3.5).
 *
 * The RP2040's Cortex-M0+ implements an MPU with 8 unified regions.
 * Regions are power-of-two sized (minimum 256 bytes), naturally aligned,
 * and carry AP[2:0] access permissions plus an XN (execute-never) bit.
 * Every MPU violation raises a HardFault (ARMv6-M has no MemManage
 * exception) and there is no fault-address register.
 *
 * BradypOS uses the MPU with PRIVDEFENA=1 (the default memory map acts
 * as a background region for privileged accesses) and HFNMIENA=0
 * (HardFault/NMI handlers execute with the default map, i.e. full
 * privileged access). User programs run unprivileged (CONTROL.nPRIV=1)
 * and are restricted to the regions programmed for their address space;
 * the kernel and the trusted root task run privileged.
 */

#include <kern/hardware.h>
#include <stdbool.h>

/* Offsets are relative to PPB_BASE (0xE0000000), matching the
 * convention of the other offsets in kern/hardware.h (e.g.
 * ICSR_OFFSET 0xed04): the MPU registers live at 0xE000ED90-0xE000EDA0.
 * (The emulator's PPB peripheral sees them as address & 0xfff, i.e.
 * 0xd90-0xda0.) */
#define MPU_TYPE_OFFSET 0xed90
#define MPU_CTRL_OFFSET 0xed94
#define MPU_RNR_OFFSET 0xed98
#define MPU_RBAR_OFFSET 0xed9c
#define MPU_RASR_OFFSET 0xeda0

#define MPU_REG(off) (*(volatile unsigned *)(PPB_BASE + (off)))
#define MPU_TYPE MPU_REG(MPU_TYPE_OFFSET)
#define MPU_CTRL MPU_REG(MPU_CTRL_OFFSET)
#define MPU_RNR MPU_REG(MPU_RNR_OFFSET)
#define MPU_RBAR MPU_REG(MPU_RBAR_OFFSET)
#define MPU_RASR MPU_REG(MPU_RASR_OFFSET)

/* MPU_CTRL bits */
#define MPU_CTRL_ENABLE (1u << 0)
#define MPU_CTRL_HFNMIENA (1u << 1)
#define MPU_CTRL_PRIVDEFENA (1u << 2)

/* MPU_RBAR bits */
#define MPU_RBAR_VALID (1u << 4)

/* MPU_RASR bits */
#define MPU_RASR_ENABLE (1u << 0)
#define MPU_RASR_XN (1u << 28)
#define MPU_RASR_AP_SHIFT 24
/* Normal memory, non-shareable: TEX=000, C=1, B=1 (ARM DDI0419E
 * table B3-30). The M0+ has no cache; the attributes only need to
 * select "Normal" so that instruction fetches are permitted. */
#define MPU_RASR_ATTR_NORMAL ((1u << 17) | (1u << 16))

/* AP[2:0] encodings (ARM DDI0419E table B3-31). All regions used by
 * BradypOS grant privileged read/write so that leftover regions never
 * hinder privileged (kernel/root) execution. */
#define MPU_AP_FULL_ACCESS 0b011  /* priv RW, user RW */
#define MPU_AP_USER_RO 0b010      /* priv RW, user RO */

/* Number of MPU regions on the RP2040 (MPU_TYPE.DREGION). */
#define MPU_REGION_COUNT 8

struct as_mapping;

/* True when the target implements an MPU (MPU_TYPE.DREGION != 0).
 * False on targets/emulators without MPU support: the kernel then
 * runs everything privileged, exactly like a pre-MPU kernel. */
bool mpu_present(void);

/* Enable the MPU with PRIVDEFENA=1, HFNMIENA=0 and all regions
 * disabled. Called once at kernel init. No-op when no MPU is present. */
void mpu_init(void);

/* Program regions 0..count-1 from the given mapping list and disable
 * the remaining regions. `count` must be <= MPU_REGION_COUNT. Each
 * mapping must be power-of-two sized and naturally aligned (validated
 * when the mapping is added to the address space). */
void mpu_program_regions(const struct as_mapping *mappings,
                         unsigned count);

/* Set CONTROL.nPRIV for the thread that is about to be resumed.
 * Must be called in handler mode before the exception return; the
 * hardware performs the return-path unstacking with the new privilege
 * (unprivileged when nPRIV=1), so the incoming thread's regions must
 * have been programmed already. Executes the required ISB. */
void mpu_set_thread_privilege(bool privileged);

#endif

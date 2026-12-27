#include <kern/memory.h>
#include <kern/mpu.h>
#include <kern/platform.h>
#include <l4/fpage.h>

static bool present;

bool mpu_present(void) { return present; }

/* Translate L4 fpage rights (rwx bits) into MPU region attributes.
 *
 * ARMv6-M cannot express write-only or execute-only regions (an
 * instruction fetch requires read permission, and the AP field has no
 * write-only encoding), so any granted access implies read -- a
 * platform restriction explicitly permitted by L4 X.2 §4.1. All
 * regions keep privileged read/write so that regions left programmed
 * from a previous address space never hinder privileged execution.
 *
 * Returns the RASR attribute bits (AP, XN, memory type); the caller
 * adds SIZE and ENABLE. */
static unsigned rights_to_rasr_attrs(unsigned rights)
{
    const bool writable = (rights & L4_writable) != 0;
    const bool executable = (rights & L4_executable) != 0;
    const unsigned ap = writable ? MPU_AP_FULL_ACCESS : MPU_AP_USER_RO;
    const unsigned xn = executable ? 0u : MPU_RASR_XN;
    return (ap << MPU_RASR_AP_SHIFT) | xn | MPU_RASR_ATTR_NORMAL;
}

void mpu_init(void)
{
    /* DREGION (bits 15:8) reads as zero when no MPU is implemented. */
    present = ((MPU_TYPE >> 8) & 0xff) != 0;
    if (!present)
        return;

    /* Verify the MPU really exists with a write/readback of MPU_CTRL.
     * Some emulators return 0xffffffff for unimplemented peripheral
     * reads, which fakes a nonzero DREGION; without this check the
     * kernel would program region registers that are silently dropped
     * and drop user threads to nPRIV=1 on a target that cannot enforce
     * anything. On real hardware (and on emulators that model the MPU)
     * the readback matches. */
    MPU_CTRL = MPU_CTRL_ENABLE | MPU_CTRL_PRIVDEFENA;
    if (MPU_CTRL != (MPU_CTRL_ENABLE | MPU_CTRL_PRIVDEFENA))
    {
        present = false;
        MPU_CTRL = 0;
        return;
    }

    for (unsigned i = 0; i < MPU_REGION_COUNT; ++i)
    {
        MPU_RNR = i;
        MPU_RBAR = 0;
        MPU_RASR = 0;
    }
    /* PRIVDEFENA: privileged accesses to addresses not covered by any
     * region use the default memory map (full access). HFNMIENA=0:
     * HardFault/NMI handlers run with the default map, so the kernel's
     * fault handler can inspect any memory. The enable write above
     * already set these bits; rewrite them after clearing the regions
     * so the final state does not depend on write ordering. */
    MPU_CTRL = MPU_CTRL_ENABLE | MPU_CTRL_PRIVDEFENA;
    dsb();
    isb();
}

void mpu_program_regions(const struct as_mapping *mappings, unsigned count)
{
    if (!present)
        return;
    for (unsigned i = 0; i < MPU_REGION_COUNT; ++i)
    {
        if (i < count)
        {
            const struct as_mapping *const m = &mappings[i];
            unsigned attrs = rights_to_rasr_attrs(m->rights);
            /* Flash regions are always executable, even when the
             * mapping's rights lack the x bit. Reason: regions left
             * programmed from a previous address space stay live while
             * privileged code (kernel/root handlers and threads) runs
             * -- switch_context only reprograms them for unprivileged
             * incoming threads -- and XN blocks instruction fetches at
             * EVERY privilege level, taking precedence over the
             * PRIVDEFENA background region. A user flash window (which
             * outward-rounds and can over-cover neighboring romfs
             * content, docs/mpu-design.md §4) mapped without x could
             * therefore fault privileged fetches from kernel flash and
             * panic the kernel. Flash holds the trusted romfs image,
             * so execute permission there is not a boundary this port
             * can enforce anyway; XN stays enforced on SRAM and MMIO,
             * where execute-protection actually matters. */
            if (m->base >= 0x10000000u && m->base < 0x11000000u)
                attrs &= ~MPU_RASR_XN;
            /* RBAR.VALID=1 updates RNR.REGION from the RBAR write, so
             * the following RASR write targets region i without a
             * separate RNR write. */
            MPU_RBAR = m->base | MPU_RBAR_VALID | i;
            MPU_RASR = attrs | ((m->size_log2 - 1) << 1) | MPU_RASR_ENABLE;
        }
        else
        {
            MPU_RNR = i;
            MPU_RASR = 0; /* region disabled */
        }
    }
    dsb();
    isb();
}

void mpu_set_thread_privilege(bool privileged)
{
    unsigned control;
    asm volatile("mrs %0, control" : "=r"(control));
    /* Handler mode ignores writes to CONTROL.SPSEL, so only nPRIV
     * (bit 0) is modified here. */
    control = (control & ~1u) | (privileged ? 0u : 1u);
    asm volatile("msr control, %0\n\tisb" ::"r"(control) : "memory");
}

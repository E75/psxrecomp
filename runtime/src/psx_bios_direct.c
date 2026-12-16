/* psx_bios_direct.c — the backend of a build without a BIOS (PSXRECOMP_DIRECT_BOOT).
 *
 * The runtime copies the boot EXE into RAM and enters it. Kernel calls (the
 * A0/B0/C0 vectors) go to the game's own kernel (psx_set_host_kernel); without
 * one they are a fatal unknown dispatch.
 *
 * The trampoline keeps the call contract of the generated BIOS dispatchers
 * (full_function_emitter.cpp): tail calls loop here, and a callee that did not
 * return to its caller unwinds through g_psx_call_bail.
 */

#include <stdint.h>

#include "cpu_state.h"
#include "mod_plugins.h"
#include "psx_bios_backend.h"

extern void psx_unknown_dispatch(CPUState *cpu, uint32_t addr, uint32_t phys);
extern void psx_check_interrupts(CPUState *cpu);
extern void psx_check_interrupts_at(CPUState *cpu, uint32_t resume_pc);
extern int  psx_mod_dispatch_guest_function(CPUState *cpu, uint32_t addr);
extern int  dirty_ram_dispatch(CPUState *cpu, uint32_t addr, uint32_t stop_addr);
extern void fntrace_record(CPUState *cpu, uint32_t target);

static PsxHostKernel s_host_kernel;

void psx_set_host_kernel(PsxHostKernel kernel)
{
    s_host_kernel = kernel;
}

static int is_kernel_vector(uint32_t addr)
{
    const uint32_t phys = addr & 0x1FFFFFFFu;
    return phys == 0xA0u || phys == 0xB0u || phys == 0xC0u;
}

static void run_target(CPUState *cpu, uint32_t addr, uint32_t stop_addr)
{
    fntrace_record(cpu, addr);
    cpu->pc = 0;
    if (s_host_kernel && is_kernel_vector(addr)) {
        s_host_kernel(cpu, addr & 0xFFu);
        cpu->pc = cpu->gpr[31];
        return;
    }
    if (g_psx_mod_guest_functions && psx_mod_dispatch_guest_function(cpu, addr))
        return;
    if (!dirty_ram_dispatch(cpu, addr, stop_addr))
        psx_unknown_dispatch(cpu, addr, addr & 0x1FFFFFFFu);
}

static int on_exception_stack(uint32_t sp)
{
    return sp - 0x1F800000u < 0x400u;
}

/* After run_target: 1 = the call is finished, 0 = cpu->pc is the next target. */
static int call_finished(CPUState *cpu, uint32_t stop_addr, uint32_t sp_at_call,
                         int outermost)
{
    const uint32_t sp = cpu->gpr[29];
    const uint32_t ra = cpu->gpr[31];

    if (g_psx_call_bail) {
        if (stop_addr != 0u && cpu->pc == stop_addr && sp == sp_at_call) {
            g_psx_call_bail = 0;
            g_psx_bail_resolved++;
            cpu->pc = 0;
            return 1;
        }
        if (!outermost) return 1;
        g_psx_call_bail = 0;
        g_psx_bail_flattened++;
        return 0;
    }
    if (cpu->pc == 0u) {
        if (stop_addr == 0u || (sp == sp_at_call && ra == stop_addr)) return 1;
        /* The callee returned in C, but the guest did not return here. */
        g_psx_bail_first++;
        cpu->pc = ra;
        if (outermost) {
            g_psx_bail_flattened++;
            return 0;
        }
        g_psx_call_bail = 1;
        return 1;
    }
    if (stop_addr == 0u || cpu->pc != stop_addr) return 0;   /* tail call */
    /* An interrupt at the return boundary may swap to or from its own stack. */
    if (sp != sp_at_call &&
        (ra != stop_addr || on_exception_stack(sp) == on_exception_stack(sp_at_call)))
        return 0;
    cpu->pc = 0;
    return 1;
}

static void direct_dispatch_call(CPUState *cpu, uint32_t addr, uint32_t stop_addr)
{
    const int      outermost  = (g_psx_dispatch_depth++ == 0);
    const uint32_t sp_at_call = cpu->gpr[29];

    for (;;) {
        run_target(cpu, addr, stop_addr);
        psx_rfe_escape_check(cpu);
        if (call_finished(cpu, stop_addr, sp_at_call, outermost)) break;
        addr = cpu->pc;
    }
    --g_psx_dispatch_depth;
    if (!outermost) return;
    if (stop_addr == 0u) {
        psx_check_interrupts(cpu);
        return;
    }
    psx_check_interrupts_at(cpu, stop_addr);
    if (cpu->pc == stop_addr) cpu->pc = 0;
}

static void direct_dispatch(CPUState *cpu, uint32_t addr)
{
    direct_dispatch_call(cpu, addr, 0u);
}

/* image_size 0 = no ROM: psx_bios_is_direct(). */
static const PsxBiosImageInfo direct_image = {
    .image_sha256  = "",
    .image_id      = "DIRECT",
    .image_bundled = 1,
};

const PsxBiosBackend psx_bios_direct_backend = {
    .image         = &direct_image,
    .dispatch      = direct_dispatch,
    .dispatch_call = direct_dispatch_call,
};

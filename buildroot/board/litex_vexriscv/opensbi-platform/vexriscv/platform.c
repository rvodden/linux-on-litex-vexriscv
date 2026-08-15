/*
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2020 Dolu1990 <charles.papon.90@gmail.com>
 *
 */

#include <sbi/riscv_asm.h>
#include <sbi/riscv_encoding.h>
#include <sbi/riscv_io.h>
#include <sbi/sbi_const.h>
#include <sbi/sbi_hart.h>
#include <sbi/sbi_platform.h>
#include <sbi_utils/fdt/fdt_helper.h>
#include <sbi_utils/fdt/fdt_fixup.h>
#include <sbi_utils/ipi/aclint_mswi.h>
#include <sbi_utils/irqchip/plic.h>
#include <sbi_utils/serial/litex-uart.h>
#include <sbi_utils/timer/aclint_mtimer.h>

#define VEX_DEFAULT_HART_COUNT	8
#define VEX_DEFAULT_PLATFORM_FEATURES	SBI_PLATFORM_HAS_MFAULTS_DELEGATION
/*
 * LiteX allocates CSR bases ALPHABETICALLY, so this address moves whenever the
 * peripheral set changes. Adding the QSPI flash (csr "spiflash") inserted a
 * block between "sdram" and "timer0", shifting uart 0xf0005000 -> 0xf0005800.
 * Left stale, OpenSBI writes console characters into whatever now occupies the
 * old address (timer0 here) and hangs silently before printing anything.
 *
 * Cross-check against build/<board>/csr.csv after ANY change to the SoC's
 * peripherals. The durable fix is to read this from the FDT - see TODO.md.
 */
#define VEX_DEFAULT_UART_ADDR	0xf0005800
#define VEX_DEFAULT_PLIC_ADDR	0xf0c00000
#define VEX_DEFAULT_PLIC_SIZE	0x400000
#define VEX_DEFAULT_PLIC_NUM_SOURCES	4
#define VEX_DEFAULT_CLINT_ADDR	0xF0010000
#define VEX_DEFAULT_ACLINT_MTIMER_FREQ	50000000
#define VEX_DEFAULT_ACLINT_MSWI_ADDR	\
		(VEX_DEFAULT_CLINT_ADDR + CLINT_MSWI_OFFSET)
#define VEX_DEFAULT_ACLINT_MTIMER_ADDR	\
		(VEX_DEFAULT_CLINT_ADDR + CLINT_MTIMER_OFFSET)
#define VEX_DEFAULT_HART_STACK_SIZE	8192

/* clang-format on */

/*
 * OpenSBI 1.6 moved the hart -> PLIC context mapping out of the platform's
 * warm-init hook and into plic_data, so it must be declared statically here.
 * This reproduces exactly what the old
 *	plic_warm_irqchip_init(&plic, hartid * 2, hartid * 2 + 1)
 * call computed: M context = 2 * hart, S context = 2 * hart + 1.
 *
 * .size had been left unset (0) ever since the fork; plic_cold_irqchip_init()
 * passes it to sbi_domain_root_add_memrange(), so the PLIC was never actually
 * registered as an MMIO region of the root domain. 0x400000 is what the SoC
 * really maps - both the DTB (reg = <0xf0c00000 0x400000>) and csr.csv
 * (memory_region,plic,0xf0c00000,4194304,io) agree.
 */
static struct plic_data plic = {
	.unique_id = 0,			/* 1.9 added this; we have one PLIC */
	.addr = VEX_DEFAULT_PLIC_ADDR,
	.size = VEX_DEFAULT_PLIC_SIZE,
	.num_src = VEX_DEFAULT_PLIC_NUM_SOURCES,
	.context_map = {
		[0] = { 0,  1  },
		[1] = { 2,  3  },
		[2] = { 4,  5  },
		[3] = { 6,  7  },
		[4] = { 8,  9  },
		[5] = { 10, 11 },
		[6] = { 12, 13 },
		[7] = { 14, 15 },
	},
};

static struct aclint_mswi_data mswi = {
	.addr = VEX_DEFAULT_ACLINT_MSWI_ADDR,
	.size = ACLINT_MSWI_SIZE,
	.first_hartid = 0,
	.hart_count = VEX_DEFAULT_HART_COUNT,
};

static struct aclint_mtimer_data mtimer = {
	.mtime_freq = VEX_DEFAULT_ACLINT_MTIMER_FREQ,
	.mtime_addr = VEX_DEFAULT_ACLINT_MTIMER_ADDR +
			  ACLINT_DEFAULT_MTIME_OFFSET,
	.mtime_size = ACLINT_DEFAULT_MTIME_SIZE,
	.mtimecmp_addr = VEX_DEFAULT_ACLINT_MTIMER_ADDR +
			  ACLINT_DEFAULT_MTIMECMP_OFFSET,
	.mtimecmp_size = ACLINT_DEFAULT_MTIMECMP_SIZE,
	.first_hartid = 0,
	.hart_count = VEX_DEFAULT_HART_COUNT,
	.has_64bit_mmio = true,
};

/*
 * VexRiscv platform early initialization.
 */
static int vex_early_init(bool cold_boot)
{
	const void *fdt;
	unsigned long uart_addr = VEX_DEFAULT_UART_ADDR;
	uint64_t addr;
	int rc;

	if (!cold_boot)
		return 0;

	/*
	 * Take the UART address and the timer frequency from the device tree
	 * rather than the compile-time defaults above.
	 *
	 * This matters because LiteX allocates CSR bases ALPHABETICALLY, so
	 * adding or removing any peripheral shifts every later one. A stale
	 * VEX_DEFAULT_UART_ADDR means OpenSBI writes console characters into
	 * whatever now sits at the old address and hangs with no output at all
	 * - the hardest possible failure to diagnose, since it happens before
	 * anything can be printed. The defaults are kept only as a fallback for
	 * the case where we are handed no usable FDT.
	 *
	 * fdt_get_address() is safe here: sbi_domain_init() populates
	 * root.next_arg1 before sbi_platform_early_init() is called.
	 */
	fdt = fdt_get_address();
	if (fdt) {
		/* The helper validates the FDT and returns < 0 on error. */
		if (!fdt_parse_compat_addr(fdt, &addr, "litex,liteuart"))
			uart_addr = (unsigned long)addr;
	}

	/*
	 * OpenSBI 1.6 removed the .console_init platform hook; platforms now
	 * bring the console up from early_init, as platform/template does.
	 */
	rc = litex_uart_init(uart_addr);
	if (rc)
		return rc;

	/*
	 * OpenSBI 1.9 removed the .ipi_init hook as well, so the ACLINT MSWI
	 * cold init moves here too - again following platform/template.
	 */
	return aclint_mswi_cold_init(&mswi);
}

/*
 * VexRiscv platform final initialization.
 */
static int vex_final_init(bool cold_boot)
{
	void *fdt;

	if (!cold_boot)
		return 0;

	/* 1.6 made fdt_get_address() return const; fdt_fixups() writes. */
	fdt = fdt_get_address_rw();
	fdt_fixups(fdt);

	return 0;
}

/*
 * Initialize the vexRiscv interrupt controller during cold boot.
 *
 * As of OpenSBI 1.6 the per-hart (warm) init is driven by the irqchip device
 * framework, which plic_cold_irqchip_init() registers on our behalf.
 */
static int vex_irqchip_init(void)
{
	return plic_cold_irqchip_init(&plic);
}

/*
 * Initialize vexRiscv timer during cold boot.
 */
static int vex_timer_init(void)
{
	const void *fdt;
	unsigned long freq;

	/*
	 * The frequency must be taken from the FDT *here*, not in early_init:
	 * sbi_init() calls sbi_timer_init() (and therefore this hook) BEFORE
	 * sbi_platform_early_init(), so anything early_init writes to
	 * mtimer.mtime_freq is too late - aclint_mtimer_cold_init() has already
	 * consumed it. fdt_get_address() is valid by now because
	 * sbi_domain_init() populates root.next_arg1 earlier still.
	 */
	fdt = fdt_get_address();
	if (fdt && !fdt_parse_timebase_frequency(fdt, &freq) && freq)
		mtimer.mtime_freq = freq;

	/* Timer has no reference */
	return aclint_mtimer_cold_init(&mtimer, NULL);
}

/*
 * Platform descriptor.
 */
const struct sbi_platform_operations platform_ops = {
	.early_init = vex_early_init,
	.final_init = vex_final_init,
	.irqchip_init = vex_irqchip_init,
	.timer_init = vex_timer_init
};

const struct sbi_platform platform = {
	.opensbi_version = OPENSBI_VERSION,
	.platform_version = SBI_PLATFORM_VERSION(0x0, 0x01),
	.name = "LiteX / VexRiscv-SMP",
	.features = VEX_DEFAULT_PLATFORM_FEATURES,
	.hart_count = VEX_DEFAULT_HART_COUNT,
	.hart_stack_size = VEX_DEFAULT_HART_STACK_SIZE,
	.heap_size =
		SBI_PLATFORM_DEFAULT_HEAP_SIZE(VEX_DEFAULT_HART_COUNT),
	.platform_ops_addr = (unsigned long)&platform_ops
};

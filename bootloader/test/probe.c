/*
 * Read-only probe of the test payload: the state in which the firmware leaves
 * the blocks the first drivers will program. The stub calls it after its own
 * checks when it is built with -DPROBE (scripts/mktestpayload.sh, argument
 * `probe`).
 *
 * It reads, and writes nothing: the three read accessors below are the only
 * places that touch a register, and none of them stores. Every register is
 * read through a volatile pointer as wide as the register, with the width its
 * source uses, and printed on a line of its own: the label first, then the
 * register is read and its value printed. The blocks come least risky first,
 * each behind a line that names it, so that a hang can be given to a block,
 * and to the register whose line has no value.
 *
 * No address here is of this file's own making. The base of each block is in
 * docs/hardware/pi5.md ("Address map") for the Pi 5 and in tools/adt/adt.py
 * (QEMU_VIRT) for the QEMU virt machine. Every register offset and access
 * width cites the source the repository already quotes: ARM IHI 0048B.b for
 * the GIC, as patches/0021 does, and for the Pi 5 the Linux sources at
 * c9052a63 that docs/research/2026-12-06-pi5-storage-pcie-rp1.md quotes.
 *
 * A register is read only if its source shows no side effect of the read.
 * Where that source reads the register itself, it is the evidence. The few
 * registers it only writes say so where they are read, and come last in
 * their block.
 */

#include "probe.h"
#include "board.h"
#include "pl011.h"

#include <stdint.h>

/*
 * The two blocks of the interrupt controller. board.h takes the Pi 5 as its
 * default board; the build names it BOARD_RASPBERRY_PI_5, as
 * bootloader/Makefile does (scripts/mktestpayload.sh). Under QEMU only the
 * GIC and the processor state are read: the other blocks are the Pi 5's, and
 * the raspi4b machine is not in adt.py.
 */
#if defined(BOARD_QEMU_VIRT) || defined(BOARD_QEMU_VIRT_DTB)
#define PROBE_GICD_BASE 0x08000000UL /* tools/adt/adt.py: QEMU_VIRT.gic_reg */
#define PROBE_GICC_BASE 0x08010000UL
#elif defined(BOARD_RASPBERRY_PI_5)
#define PROBE_GICD_BASE 0x107fff9000UL /* docs/hardware/pi5.md: GIC-400 GICD */
#define PROBE_GICC_BASE 0x107fffa000UL /* docs/hardware/pi5.md: GIC-400 GICC */
#else
#error "probe.c: the board is neither the QEMU virt machine nor BOARD_RASPBERRY_PI_5"
#endif

/*
 * ARM IHI 0048B.b, the GICv2 architecture specification, which patches/0021
 * quotes for the same registers: Table 4-1 for the Distributor and Table 4-2
 * for the CPU interface, and section 4.1.4, "All registers support 32-bit
 * word accesses". The names are those of patches/0021.
 *
 * GICC_IAR (0x00C) is never read: "This read acts as an acknowledge for the
 * interrupt" (section 4.4.4). GICC_AIAR is its Non-secure alias, and GICC_EOIR
 * and GICC_AEOIR are write-only (Table 4-2): none of the four is here.
 */
enum {
	GICD_CTLR = 0x000,	 /* Distributor Control Register, Tables 4-4 and 4-5 */
	GICD_TYPER = 0x004,	 /* Interrupt Controller Type Register, Table 4-6 */
	GICD_IIDR = 0x008,	 /* Implementer Identification Register, Table 4-7 */
	GICD_ISENABLER = 0x100,	 /* Interrupt Set-Enable Registers, Table 4-9 */
	GICD_IPRIORITYR = 0x400, /* Interrupt Priority Registers, Table 4-15 */
	GICD_ICFGR = 0xC00,	 /* Interrupt Configuration Registers, Table 4-18 */
	GICD_PIDR2 = 0xFE8,	 /* Peripheral ID2 Register, ICPIDR2, Tables 4-25, 4-26 */

	GICC_CTLR = 0x000, /* CPU Interface Control Register, Tables 4-29 to 4-31 */
	GICC_PMR = 0x004,  /* Interrupt Priority Mask Register, Table 4-32 */
	GICC_BPR = 0x008,  /* Binary Point Register, Table 4-33 */
	GICC_IIDR = 0x0FC, /* CPU Interface Identification Register, Table 4-48 */
};

/* GICD_TYPER, Table 4-6: the names of patches/0021. */
#define GICD_TYPER_ITLINES_MASK 0x1FU	   /* [4:0]: 32 x (value + 1) interrupts */
#define GICD_TYPER_CPUNUMBER_SHIFT 5	   /* [7:5]: value + 1 CPU interfaces */
#define GICD_TYPER_SECURITYEXTN (1U << 10) /* [10]: the Security Extensions */

/*
 * Section 2.2.1: "Interrupt numbers ID32-ID1019 are used for SPIs". The first
 * register that holds one: its number is m DIV 4 for the priority (Table 4-15)
 * and m DIV 16 for the configuration (Table 4-18), with m the interrupt ID.
 */
#define GICD_IPRIORITYR_SPI_FIRST (32U / 4U)
#define GICD_ICFGR_SPI_FIRST (32U / 16U)

#if defined(BOARD_RASPBERRY_PI_5)
/*
 * docs/hardware/pi5.md, "Address map": the blocks of the Pi 5 alone. Each
 * address is the SoC base, 0x10_00000000, plus the offset the device tree
 * gives the node (its `reg` under `soc@107c000000`, whose `ranges` maps an
 * offset X to that base plus X; `/axi` maps its children one to one), here in
 * full: the node's offset is quoted on each line.
 */
#define PROBE_AON_GPIO_BASE 0x107D517C00UL   /* gpio@7d517c00: 0x40 bytes */
#define PROBE_SDHCI_HOST_BASE 0x1000FFF000UL /* mmc@fff000, host: 0x260 bytes */
#define PROBE_SDHCI_CFG_BASE 0x1000FFF400UL  /* mmc@fff000, cfg: 0x200 bytes */
#define PROBE_PCIE2_BASE 0x1000120000UL	     /* pcie@1000120000: 0x9310 bytes */
#define PROBE_RESCAL_BASE 0x1000119500UL     /* reset-controller@119500: 0x10 */
#define PROBE_SW_INIT_BASE 0x1001504318UL    /* reset-controller@1504318: 0x30 */

/*
 * Linux drivers/gpio/gpio-brcmstb.c:16-37 at c9052a63, quoted by the research
 * note (section 3.5): a bank is eight registers "4 bytes wide" (:672) and the
 * driver reads them 32 bits at a time (gpio-mmio.c, bgpio_read32), all eight
 * of them (brcmstb_gpio_bank_save, :495-503; the status register also in
 * __brcmstb_gpio_get_active_irqs, :77-78). The tree gives the block 0x40
 * bytes and two banks, of 17 and 6 lines (brcm,gpio-bank-widths = <17 6>).
 */
enum {
	GIO_REG_ODEN = 0,
	GIO_REG_DATA,
	GIO_REG_IODIR,
	GIO_REG_EC,
	GIO_REG_EI,
	GIO_REG_MASK,
	GIO_REG_LEVEL,
	GIO_REG_STAT,
	GIO_NR_REGS
};

#define GIO_BANK_SIZE (GIO_NR_REGS * 4U)
#define GIO_BANK_OFF(bank, reg) ((bank) * GIO_BANK_SIZE + (reg) * 4U)
#define AON_GPIO_BANKS (0x40U / GIO_BANK_SIZE)

static const char *const gio_names[GIO_NR_REGS] = {
    "GIO_ODEN", "GIO_DATA", "GIO_IODIR", "GIO_EC", "GIO_EI", "GIO_MASK", "GIO_LEVEL", "GIO_STAT",
};

/*
 * Linux drivers/mmc/host/sdhci.h:80-331 at c9052a63 for the offsets, and
 * drivers/mmc/host/sdhci.c for the width of each read: the register is read
 * by sdhci_readl(), sdhci_readw() or sdhci_readb(). Linux
 * drivers/mmc/host/sdhci-brcmstb.c:37-51, the driver of `brcm,bcm2712-sdhci`,
 * for the second block, `cfg`, whose registers it accesses 32 bits wide.
 */
enum {
	SDHCI_PRESENT_STATE = 0x24,   /* 32 bits */
	SDHCI_HOST_CONTROL = 0x28,    /* 8 bits */
	SDHCI_POWER_CONTROL = 0x29,   /* 8 bits */
	SDHCI_CLOCK_CONTROL = 0x2C,   /* 16 bits */
	SDHCI_TIMEOUT_CONTROL = 0x2E, /* 8 bits */
	SDHCI_SOFTWARE_RESET = 0x2F,  /* 8 bits */
	SDHCI_INT_STATUS = 0x30,      /* 32 bits */
	SDHCI_INT_ENABLE = 0x34,      /* 32 bits */
	SDHCI_SIGNAL_ENABLE = 0x38,   /* 32 bits */
	SDHCI_HOST_CONTROL2 = 0x3E,   /* 16 bits */
	SDHCI_CAPABILITIES = 0x40,    /* 32 bits */
	SDHCI_CAPABILITIES_1 = 0x44,  /* 32 bits */
	SDHCI_HOST_VERSION = 0xFE,    /* 16 bits */

	SDIO_CFG_CTRL = 0x00,		 /* sdhci-brcmstb.c:40; read at :287 */
	SDIO_CFG_SD_PIN_SEL = 0x44,	 /* :44; read at :177 */
	SDIO_CFG_MAX_50MHZ_MODE = 0x1AC, /* :49; read at :276 */
	SDIO_CFG_CQ_CAPABILITY = 0x4C,	 /* :37; written at :296, never read */
};

/*
 * Linux drivers/pci/controller/pcie-brcmstb.c at c9052a63, the driver of
 * `brcm,bcm2712-pcie` (bcm2712_cfg, :2255-2263): the offsets of the BCM7712
 * family (pcie_offsets_bcm7712, :2231-2237) and the fixed ones. Every one is
 * a 32-bit register, which the driver accesses with readl() and writel().
 * Offsets are from the base of the root complex.
 */
enum {
	PCIE_MISC_MISC_CTRL = 0x4008,			   /* :95; read at :1427 */
	PCIE_MISC_CPU_2_PCIE_MEM_WIN0_BASE_LIMIT = 0x4070, /* :150, + 4 x win; read at :637 */
	PCIE_MISC_CPU_2_PCIE_MEM_WIN0_BASE_HI = 0x4080,	   /* :156, + 8 x win; read at :652 */
	PCIE_MISC_CPU_2_PCIE_MEM_WIN0_LIMIT_HI = 0x4084,   /* :161, + 8 x win; read at :658 */
	PCIE_MISC_RC_BAR1_CONFIG_LO = 0x402C,		   /* :123; brcm_bar_reg_offset(), :1312 */
	PCIE_MISC_UBUS_BAR1_CONFIG_REMAP = 0x40AC,	   /* :179; brcm_ubus_reg_offset(), :1320 */
	PCIE_MISC_PCIE_CTRL = 0x4064,			   /* :136; read at :1011 */
	PCIE_MISC_PCIE_STATUS = 0x4068,			   /* :140; read at :901 */
	PCIE_MISC_REVISION = 0x406C,			   /* :146; read at :2546 */
	PCIE_HARD_DEBUG = 0x4304,			   /* :2235; read at :1400 */
	RGR1_SW_INIT_1 = 0x9210,			   /* :2232; read at :969 */

	/* Written at :630-:631, never read by the driver. */
	PCIE_MISC_CPU_2_PCIE_MEM_WIN0_LO = 0x400C, /* :107, + 8 x win */
	PCIE_MISC_CPU_2_PCIE_MEM_WIN0_HI = 0x4010, /* :111, + 8 x win */
};

/*
 * The windows of pcie2: one outbound window per `ranges` entry and one inbound
 * window per `dma-ranges` entry, two and three on this board (docs/hardware/
 * pi5.md, "PCIe 2 address windows"; the research note, section 4.3).
 */
#define PCIE_OUT_WINS 2U
#define PCIE_IN_WINS 3U

/*
 * The two reset controllers of pcie2 (docs/hardware/pi5.md, "PCIe reset
 * controllers"), each a 32-bit register the driver reads with readl().
 */
#define BRCM_RESCAL_START 0x00	/* reset-brcmstb-rescal.c:11; read at :33 */
#define BRCM_RESCAL_STATUS 0x08 /* :14; read at :41 */

#define SW_INIT_BANK_SIZE 0x18 /* reset-brcmstb.c:32 */
#define SW_INIT_STATUS 0x08    /* :24; read at :73, the third word of a bank */
/* The tree gives the controller 0x30 bytes: as many banks as fit, which is
 * also the count the driver takes from that size (reset-brcmstb.c:100-101). */
#define SW_INIT_BANKS (0x30U / SW_INIT_BANK_SIZE)
#endif /* BOARD_RASPBERRY_PI_5 */

/* The only accessor of the probe under QEMU. There is no write. */
static inline uint32_t read32(uintptr_t addr)
{
	return *(volatile uint32_t *)addr;
}

/*
 * The start of a register line: `name`, then `tail`, a colon. The register is
 * read only after this has printed, so that a read which never comes back
 * leaves a label without a value, and that label names it.
 */
static void put_start(const char *name, const char *tail)
{
	pl011_puts(PL011_BASE, name);
	pl011_puts(PL011_BASE, tail);
	pl011_puts(PL011_BASE, ": ");
}

/* The end of a register line: the value in hexadecimal, a new line. */
static void put_hex(uint64_t value)
{
	pl011_put_hex(PL011_BASE, (uintptr_t)value);
	pl011_puts(PL011_BASE, "\n");
}

/* One 32-bit register: its label, then the read. */
static void put_word(const char *label, uintptr_t addr)
{
	put_start(label, "");
	put_hex(read32(addr));
}

/* An unsigned decimal: the index of a word or of a bank. */
static void put_decimal(uint32_t n)
{
	char digits[10];
	uint32_t count = 0;

	do {
		digits[count++] = (char)('0' + n % 10U);
		n /= 10U;
	} while (n != 0U);

	while (count > 0U) {
		count--;
		pl011_putc(PL011_BASE, digits[count]);
	}
}

/*
 * The start of the line of one of a series of registers: the name, the index
 * of the word in decimal, then `tail`, which names a word the source reaches
 * from the first.
 */
static void put_indexed_start(const char *name, uint32_t index, const char *tail)
{
	pl011_puts(PL011_BASE, name);
	pl011_putc(PL011_BASE, '[');
	put_decimal(index);
	pl011_putc(PL011_BASE, ']');
	put_start("", tail);
}

/*
 * The same, for a word that is printed only when it is not zero. It has to be
 * read before its line, once: in such a sweep a hang can be given to the
 * sweep, whose line put_sweep printed, and not to one word.
 */
static void put_indexed_nonzero(const char *name, uint32_t index, uintptr_t addr)
{
	uint32_t value = read32(addr);

	if (value != 0U) {
		put_indexed_start(name, index, "");
		put_hex(value);
	}
}

/*
 * The line that names a sweep of words of the Distributor, with the first and
 * the last it reads: the words it does not print read as zero.
 */
static void put_sweep(const char *name, uint32_t first, uint32_t last)
{
	pl011_puts(PL011_BASE, "probe: gic distributor ");
	pl011_puts(PL011_BASE, name);
	pl011_puts(PL011_BASE, ", words ");
	put_decimal(first);
	pl011_puts(PL011_BASE, " to ");
	put_decimal(last);
	pl011_puts(PL011_BASE, ", those that are not zero\n");
}

/* The line that names a block, with the base address it reads from. */
static void put_block(const char *block, uintptr_t base)
{
	pl011_puts(PL011_BASE, block);
	pl011_put_hex(PL011_BASE, base);
	pl011_puts(PL011_BASE, "\n");
}

static void probe_gic_distributor(void)
{
	uint32_t typer;
	uint32_t registers;
	uint32_t n;

	put_block("probe: gic distributor ", PROBE_GICD_BASE);

	put_word("GICD_CTLR", PROBE_GICD_BASE + GICD_CTLR);
	put_start("GICD_TYPER", "");
	typer = read32(PROBE_GICD_BASE + GICD_TYPER);
	put_hex(typer);
	put_word("GICD_IIDR", PROBE_GICD_BASE + GICD_IIDR);
	put_word("GICD_PIDR2", PROBE_GICD_BASE + GICD_PIDR2);

	/*
	 * The number of interrupt registers of each kind follows GICD_TYPER:
	 * "The number of implemented GICD_ISENABLERs is (GICD_TYPER.ITLinesNumber
	 * + 1)" (Table 4-9), 8 and 2 times as many priority and configuration
	 * registers (Tables 4-15 and 4-18). Nothing beyond them is read. A bit or
	 * field of an interrupt the GIC does not implement reads as zero.
	 */
	registers = (typer & GICD_TYPER_ITLINES_MASK) + 1U;

	put_sweep("GICD_ISENABLER", 0, registers - 1U);
	for (n = 0; n < registers; n++) {
		put_indexed_nonzero("GICD_ISENABLER", n, PROBE_GICD_BASE + GICD_ISENABLER + 4U * n);
	}

	put_sweep("GICD_ICFGR", GICD_ICFGR_SPI_FIRST, 2U * registers - 1U);
	for (n = GICD_ICFGR_SPI_FIRST; n < 2U * registers; n++) {
		put_indexed_nonzero("GICD_ICFGR", n, PROBE_GICD_BASE + GICD_ICFGR + 4U * n);
	}

	put_sweep("GICD_IPRIORITYR", GICD_IPRIORITYR_SPI_FIRST, 8U * registers - 1U);
	for (n = GICD_IPRIORITYR_SPI_FIRST; n < 8U * registers; n++) {
		put_indexed_nonzero("GICD_IPRIORITYR", n,
				    PROBE_GICD_BASE + GICD_IPRIORITYR + 4U * n);
	}
}

static void probe_gic_cpu_interface(void)
{
	put_block("probe: gic cpu interface ", PROBE_GICC_BASE);

	put_word("GICC_CTLR", PROBE_GICC_BASE + GICC_CTLR);
	put_word("GICC_PMR", PROBE_GICC_BASE + GICC_PMR);
	put_word("GICC_BPR", PROBE_GICC_BASE + GICC_BPR);
	put_word("GICC_IIDR", PROBE_GICC_BASE + GICC_IIDR);
}

static uint64_t read_currentel(void)
{
	uint64_t value;

	__asm__ volatile("mrs %0, CurrentEL" : "=r"(value));
	return value;
}

static uint64_t read_mpidr_el1(void)
{
	uint64_t value;

	__asm__ volatile("mrs %0, mpidr_el1" : "=r"(value));
	return value;
}

static uint64_t read_sctlr_el1(void)
{
	uint64_t value;

	__asm__ volatile("mrs %0, sctlr_el1" : "=r"(value));
	return value;
}

static uint64_t read_cntfrq_el0(void)
{
	uint64_t value;

	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(value));
	return value;
}

static uint64_t read_cntvct_el0(void)
{
	uint64_t value;

	__asm__ volatile("mrs %0, cntvct_el0" : "=r"(value));
	return value;
}

static uint64_t read_cntkctl_el1(void)
{
	uint64_t value;

	__asm__ volatile("mrs %0, cntkctl_el1" : "=r"(value));
	return value;
}

static uint64_t read_cntv_ctl_el0(void)
{
	uint64_t value;

	__asm__ volatile("mrs %0, cntv_ctl_el0" : "=r"(value));
	return value;
}

/*
 * The system registers of the core at the handoff. The stub has already
 * printed CurrentEL, SCTLR_EL1 and CNTFRQ_EL0 among its own lines; they come
 * again, so that the block is whole. The loader sets HCR_EL2 to RW alone
 * (src/start.S), so none of these reads traps to EL2.
 */
static void probe_processor(void)
{
	pl011_puts(PL011_BASE, "probe: processor\n");

	put_start("CurrentEL", "");
	put_hex(read_currentel());
	put_start("MPIDR_EL1", "");
	put_hex(read_mpidr_el1());
	put_start("SCTLR_EL1", "");
	put_hex(read_sctlr_el1());
	put_start("CNTFRQ_EL0", "");
	put_hex(read_cntfrq_el0());
	put_start("CNTVCT_EL0", "");
	put_hex(read_cntvct_el0());
	put_start("CNTKCTL_EL1", "");
	put_hex(read_cntkctl_el1());
	put_start("CNTV_CTL_EL0", "");
	put_hex(read_cntv_ctl_el0());
}

#if defined(BOARD_RASPBERRY_PI_5)
/*
 * The two narrower accessors, for the SDHCI registers that are not 32 bits
 * wide. Like read32, they only read.
 */
static inline uint16_t read16(uintptr_t addr)
{
	return *(volatile uint16_t *)addr;
}

static inline uint8_t read8(uintptr_t addr)
{
	return *(volatile uint8_t *)addr;
}

/* One 16-bit and one 8-bit register: its label, then the read. */
static void put_half(const char *label, uintptr_t addr)
{
	put_start(label, "");
	put_hex(read16(addr));
}

static void put_byte(const char *label, uintptr_t addr)
{
	put_start(label, "");
	put_hex(read8(addr));
}

/* One of a series of 32-bit registers, from its address: its line, then the read. */
static void put_indexed(const char *name, uint32_t index, const char *tail, uintptr_t addr)
{
	put_indexed_start(name, index, tail);
	put_hex(read32(addr));
}

/* The 0x40 bytes of the always-on GPIO block, as 16 words: two banks of eight. */
static void probe_aon_gpio(void)
{
	uint32_t bank;
	uint32_t reg;

	put_block("probe: aon gpio ", PROBE_AON_GPIO_BASE);

	for (bank = 0; bank < AON_GPIO_BANKS; bank++) {
		for (reg = 0; reg < GIO_NR_REGS; reg++) {
			put_indexed(gio_names[reg], bank, "",
				    PROBE_AON_GPIO_BASE + GIO_BANK_OFF(bank, reg));
		}
	}
}

static void probe_sdhci_host(void)
{
	uintptr_t base = PROBE_SDHCI_HOST_BASE;

	put_block("probe: sdhci host ", base);

	put_word("SDHCI_CAPABILITIES", base + SDHCI_CAPABILITIES);
	put_word("SDHCI_CAPABILITIES_1", base + SDHCI_CAPABILITIES_1);
	put_word("SDHCI_PRESENT_STATE", base + SDHCI_PRESENT_STATE);
	put_byte("SDHCI_HOST_CONTROL", base + SDHCI_HOST_CONTROL);
	put_byte("SDHCI_POWER_CONTROL", base + SDHCI_POWER_CONTROL);
	put_half("SDHCI_CLOCK_CONTROL", base + SDHCI_CLOCK_CONTROL);
	put_byte("SDHCI_TIMEOUT_CONTROL", base + SDHCI_TIMEOUT_CONTROL);
	put_byte("SDHCI_SOFTWARE_RESET", base + SDHCI_SOFTWARE_RESET);
	put_word("SDHCI_INT_STATUS", base + SDHCI_INT_STATUS);
	put_word("SDHCI_INT_ENABLE", base + SDHCI_INT_ENABLE);
	put_word("SDHCI_SIGNAL_ENABLE", base + SDHCI_SIGNAL_ENABLE);
	put_half("SDHCI_HOST_CONTROL2", base + SDHCI_HOST_CONTROL2);
	put_half("SDHCI_HOST_VERSION", base + SDHCI_HOST_VERSION);
}

static void probe_sdhci_cfg(void)
{
	uintptr_t base = PROBE_SDHCI_CFG_BASE;

	put_block("probe: sdhci cfg ", base);

	put_word("SDIO_CFG_CTRL", base + SDIO_CFG_CTRL);
	put_word("SDIO_CFG_SD_PIN_SEL", base + SDIO_CFG_SD_PIN_SEL);
	put_word("SDIO_CFG_MAX_50MHZ_MODE", base + SDIO_CFG_MAX_50MHZ_MODE);
	/* The driver writes it and never reads it: the source says nothing of a read. */
	put_word("SDIO_CFG_CQ_CAPABILITY", base + SDIO_CFG_CQ_CAPABILITY);
}

static void probe_pcie(void)
{
	uintptr_t base = PROBE_PCIE2_BASE;
	uintptr_t lo;
	uintptr_t remap;
	uint32_t bank;
	uint32_t win;
	uint32_t bar;

	put_block("pcie: root complex ", base);
	/*
	 * The link first: brcm_pcie_link_up() reads this register to decide
	 * whether an access beyond the root complex is safe (:899-906, :919-921).
	 * Nothing here goes beyond it.
	 */
	put_word("PCIE_MISC_PCIE_STATUS", base + PCIE_MISC_PCIE_STATUS);
	put_word("PCIE_MISC_REVISION", base + PCIE_MISC_REVISION);
	put_word("PCIE_MISC_MISC_CTRL", base + PCIE_MISC_MISC_CTRL);
	put_word("PCIE_MISC_PCIE_CTRL", base + PCIE_MISC_PCIE_CTRL);
	put_word("PCIE_HARD_DEBUG", base + PCIE_HARD_DEBUG);
	put_word("RGR1_SW_INIT_1", base + RGR1_SW_INIT_1);

	put_block("pcie: rescal ", PROBE_RESCAL_BASE);
	put_word("BRCM_RESCAL_START", PROBE_RESCAL_BASE + BRCM_RESCAL_START);
	put_word("BRCM_RESCAL_STATUS", PROBE_RESCAL_BASE + BRCM_RESCAL_STATUS);

	put_block("pcie: sw init ", PROBE_SW_INIT_BASE);
	for (bank = 0; bank < SW_INIT_BANKS; bank++) {
		put_indexed("SW_INIT_STATUS", bank, "",
			    PROBE_SW_INIT_BASE + bank * SW_INIT_BANK_SIZE + SW_INIT_STATUS);
	}

	/*
	 * The windows last. brcm_pcie_set_outbound_win() reads the three
	 * CPU-address registers of each window before it writes them (:637,
	 * :652, :658). It only writes the PCIe address of a window (:630-631),
	 * and set_inbound_win_registers() only writes the inbound windows
	 * (:1346-1348, :1361-1363): no read of those is in the source.
	 */
	put_block("pcie: root complex windows ", base);
	for (win = 0; win < PCIE_OUT_WINS; win++) {
		put_indexed("PCIE_MISC_CPU_2_PCIE_MEM_WIN0_BASE_LIMIT", win, "",
			    base + PCIE_MISC_CPU_2_PCIE_MEM_WIN0_BASE_LIMIT + 4U * win);
		put_indexed("PCIE_MISC_CPU_2_PCIE_MEM_WIN0_BASE_HI", win, "",
			    base + PCIE_MISC_CPU_2_PCIE_MEM_WIN0_BASE_HI + 8U * win);
		put_indexed("PCIE_MISC_CPU_2_PCIE_MEM_WIN0_LIMIT_HI", win, "",
			    base + PCIE_MISC_CPU_2_PCIE_MEM_WIN0_LIMIT_HI + 8U * win);
	}
	for (bar = 1; bar <= PCIE_IN_WINS; bar++) {
		/* Window n's register, and the next word (brcm_bar_reg_offset(),
		 * brcm_ubus_reg_offset(), and :1346-1348). */
		lo = base + PCIE_MISC_RC_BAR1_CONFIG_LO + 8U * (bar - 1U);
		remap = base + PCIE_MISC_UBUS_BAR1_CONFIG_REMAP + 8U * (bar - 1U);
		put_indexed("PCIE_MISC_RC_BAR1_CONFIG_LO", bar, "", lo);
		put_indexed("PCIE_MISC_RC_BAR1_CONFIG_LO", bar, " +4", lo + 4U);
		put_indexed("PCIE_MISC_UBUS_BAR1_CONFIG_REMAP", bar, "", remap);
		put_indexed("PCIE_MISC_UBUS_BAR1_CONFIG_REMAP", bar, " +4", remap + 4U);
	}
	for (win = 0; win < PCIE_OUT_WINS; win++) {
		put_indexed("PCIE_MISC_CPU_2_PCIE_MEM_WIN0_LO", win, "",
			    base + PCIE_MISC_CPU_2_PCIE_MEM_WIN0_LO + 8U * win);
		put_indexed("PCIE_MISC_CPU_2_PCIE_MEM_WIN0_HI", win, "",
			    base + PCIE_MISC_CPU_2_PCIE_MEM_WIN0_HI + 8U * win);
	}
}
#endif /* BOARD_RASPBERRY_PI_5 */

void probe_run(void)
{
	probe_gic_distributor();
	probe_gic_cpu_interface();
	probe_processor();
#if defined(BOARD_RASPBERRY_PI_5)
	probe_aon_gpio();
	probe_sdhci_host();
	probe_sdhci_cfg();
	probe_pcie();
#endif
}

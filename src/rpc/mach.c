/* Risc PC machine layer, for RISC OS 3.70 and 3.71: an ARM710 with its MMU,
 * and native drivers behind the IOMD, VIDC20 and combo chip registers.
 *
 * The Archimedes layer is ../mach.c. They share the clock chip, the IDE
 * drives, the interpreter and everything above the machine. What differs is
 * the processor (32-bit modes, CP15, page tables the guest owns) and every
 * chip on the board. */
#ifdef __sh__
#include <malloc.h>
#endif
#include <setjmp.h>
#ifndef __sh__
#include <stdio.h>
#endif
#include <stdlib.h>
#include <string.h>
#include "../cpu.h"
#include "../net.h"

#ifndef RAM_SIZE
#define RAM_SIZE (8u * 1024 * 1024)
#endif
typedef uint16_t u16;
#define ROM_SIZE (4u * 1024 * 1024)
#define ROM_BASE 0x3800000u
#define PAGE_BYTES (1u << PAGE_SHIFT)

#define IRQA_FLYBACK 0x08
#define IRQA_POR 0x10
#define IRQA_T0 0x20
#define IRQA_T1 0x40
#define IRQB_IDE 0x02
#define IRQB_KTX 0x40
#define IRQB_KRX 0x80
#define DMA_SOUND 0x10

#define CTL_M 0x001u /* MMU on */
#define CTL_P 0x010u /* exceptions enter 32-bit modes */
#define CTL_S 0x100u
#define CTL_R 0x200u

cpu_t cpu_state;

static u8 *ram, *rom;
static int hd_units;
/* Bundled app files follow the ROM in rom.bin. The kernel maps a second image
 * of the ROM at 0x3C00000, which nothing uses, so the pack is shown there. */
#define PACK_BASE 0x03C00000u
static u32 pack_bytes;
static jmp_buf run_env;

/* --- processor ---
 * RISC OS 3.7 runs in the 26-bit modes, as on an Archimedes, so r15 still
 * carries the flags and the recompiler's model holds. The difference is that
 * exceptions enter the 32-bit modes, where r15 is the bare PC and the old
 * status is kept in an SPSR. The kernel drops back to 26-bit within a few
 * instructions of each vector. */
enum { BANK_USR, BANK_FIQ, BANK_IRQ, BANK_SVC, BANK_ABT, BANK_UND, BANKS };
static u32 bank_sp[BANKS], bank_lr[BANKS], spsr[BANKS];
static u32 mode5 = 3; /* M4-M0 */
static int priv = 1;
static tlb_t tlb[2][2][TLB_SLOTS]; /* user or privileged; read or write */

static struct {
	u32 control, ttb, dacr, fsr, far;
} cp15;

static int bank_of(u32 mode)
{
	switch (mode & 15) {
	case 1: return BANK_FIQ;
	case 2: return BANK_IRQ;
	case 3: return BANK_SVC;
	case 7: return BANK_ABT;
	case 11: return BANK_UND;
	}
	return BANK_USR;
}

static void update_tables(void)
{
	C->rt = tlb[priv][0];
	C->wt = tlb[priv][1];
}

static void set_mode(u32 mode)
{
	int from = bank_of(mode5), to = bank_of(mode), i;
	if (from != to) {
		bank_sp[from] = R(13);
		bank_lr[from] = R(14);
		if (from == BANK_FIQ) {
			for (i = 8; i < 13; i++) {
				cpu_state.fiq[i - 8] = R(i);
				R(i) = cpu_state.usr[i - 8];
			}
		} else if (to == BANK_FIQ) {
			for (i = 8; i < 13; i++) {
				cpu_state.usr[i - 8] = R(i);
				R(i) = cpu_state.fiq[i - 8];
			}
		}
		R(13) = bank_sp[to];
		R(14) = bank_lr[to];
	}
#ifdef MODE_TRACE
	{
		extern u32 arm_last_pc;
		if (from != to)
			plat_log("mode %02X -> %02X at pc=%08X\n", mode5, mode & 0x1F, arm_last_pc);
	}
#endif
	mode5 = mode & 0x1F;
	C->m32 = mode5 >> 4;
	/* Abort and undefined count as SVC for the two bits kept in r15's place */
	C->psr = (C->psr & (PSR_I | PSR_F)) | (to == BANK_USR ? 0 : to == BANK_FIQ ? 1 : to == BANK_IRQ ? 2 : 3);
	priv = to != BANK_USR;
	update_tables();
}

int mach_privileged(void)
{
	return priv;
}

static u32 flags_word(void)
{
	return (C->fn & 0x80000000u) | (C->fz ? 0 : 0x40000000u) | (C->fc << 29) | (C->fv << 28);
}

u32 R15_FULL(u32 pc)
{
	return C->m32 ? pc : pc | flags_word() | C->psr;
}

static void set_flags(u32 v)
{
	C->fn = v;
	C->fz = v & 0x40000000u ? 0 : 1;
	C->fc = (v >> 29) & 1;
	C->fv = (v >> 28) & 1;
}

static u32 cpsr_get(void)
{
	return flags_word() | (C->psr & PSR_I ? 0x80 : 0) | (C->psr & PSR_F ? 0x40 : 0) | mode5;
}

/* Poll at once if an interrupt was just let in. Every 26-bit function return
 * rewrites these bits, nearly always to what they were, so only a change counts. */
static void masks_changed(u32 old)
{
	if (old & ~C->psr & (PSR_I | PSR_F))
		C->budget = 0;
}

static void cpsr_set(u32 v)
{
	u32 old = C->psr;
	set_flags(v);
	C->psr = (C->psr & 3) | (v & 0x80 ? PSR_I : 0) | (v & 0x40 ? PSR_F : 0);
	set_mode(cp15.control & CTL_P ? v & 0x1F : v & 3);
	masks_changed(old);
}

/* The S forms that write r15: the PSR bits of the value in a 26-bit mode, the
 * saved status in a 32-bit one */
void psr_write(u32 v)
{
	if (C->m32) {
		int bank = bank_of(mode5);
		if (bank != BANK_USR)
			cpsr_set(spsr[bank]);
		return;
	}
	set_flags(v);
	if (priv) {
		u32 old = C->psr;
		C->psr = (C->psr & 3) | (v & (PSR_I | PSR_F));
		set_mode(v & 3);
		masks_changed(old);
	}
}

u32 arm_mrs(int saved)
{
	return saved ? spsr[bank_of(mode5)] : cpsr_get();
}

void arm_msr(int saved, u32 v, int control)
{
	if (saved) {
		u32 *s = &spsr[bank_of(mode5)];
		*s = control ? v : (*s & 0x0FFFFFFFu) | (v & 0xF0000000u);
	} else if (control && priv) {
		cpsr_set(v);
	} else {
		set_flags(v);
	}
}

u32 usr_get(int reg)
{
	int bank = bank_of(mode5);
	if (bank == BANK_USR || (reg < 13 && bank != BANK_FIQ))
		return R(reg);
	return reg < 13 ? cpu_state.usr[reg - 8] : reg == 13 ? bank_sp[BANK_USR] : bank_lr[BANK_USR];
}

void usr_set(int reg, u32 value)
{
	int bank = bank_of(mode5);
	if (bank == BANK_USR || (reg < 13 && bank != BANK_FIQ))
		R(reg) = value;
	else if (reg < 13)
		cpu_state.usr[reg - 8] = value;
	else if (reg == 13)
		bank_sp[BANK_USR] = value;
	else
		bank_lr[BANK_USR] = value;
}

/* link is the bare address the handler returns through */
static void take_exception(u32 mode, u32 link, u32 mask)
{
	if (cp15.control & CTL_P) {
		u32 old = cpsr_get();
		set_mode(0x10 | mode);
		spsr[bank_of(mode5)] = old;
		R(14) = link;
	} else {
		u32 saved = R15_FULL(link & PC_MASK);
		set_mode(mode == 7 || mode == 11 ? 3 : mode);
		R(14) = saved;
	}
	C->psr |= PSR_I | mask;
}

static struct { u32 pc, num, r0, r1, r2, mode; } swi_ring[64];
static u32 swi_pos;
u32 mach_peek(u32 addr);

void swi_insn(u32 pc)
{
	u32 num = mach_peek(pc) & 0xFFFFFF;
	swi_ring[swi_pos & 63].pc = pc;
	swi_ring[swi_pos & 63].num = num;
	swi_ring[swi_pos & 63].r0 = R(0);
	swi_ring[swi_pos & 63].r1 = R(1);
	swi_ring[swi_pos & 63].r2 = R(2);
	swi_ring[swi_pos & 63].mode = mode5;
	swi_pos++;
#ifndef __sh__
	{
		/* DREAM_SWI_USER=1 logs every SWI made from user mode, which is what an
		 * application does, without the kernel's own in between */
		static int user_log = -1;
		if (user_log < 0)
			user_log = getenv("DREAM_SWI_USER") != 0;
		if (user_log && mode5 == 0x10 - 0x10)
			plat_log("uswi %07X %06X r0=%08X r1=%08X r2=%08X\n", pc, num, R(0), R(1), R(2));
	}
#endif
#ifdef SWI_TRACE
	if ((num & 0xFDFFFF) == SWI_TRACE)
		plat_log("swi %06X at pc=%07X r0=%08X r1=%08X r14=%08X\n", num, pc, R(0), R(1), R(14));
#endif
	if (((num & 0xFDFFFFu) & ~NET_SWI_MASK) == NET_SWI_BASE) {
		C->cur = pc;
		net_swi(num & NET_SWI_MASK);
		C->fv = 0;
		TAIL(dispatch(pc + 4));
	}
	take_exception(3, pc + 4, 0);
	TAIL(dispatch(8));
}

void undef_insn(u32 pc)
{
	static u32 count;
	if (count++ < 8)
		plat_log("undefined instruction %08X at pc=%07X mode=%02X\n", mach_peek(pc), pc, mode5);
	take_exception(11, pc + 4, 0);
	TAIL(dispatch(4));
}

u32 mach_miss_pc;
static u32 abort_addr, abort_pc, abort_count;

static void data_abort(u32 addr, u32 status)
{
	abort_addr = addr;
	abort_pc = C->cur;
	abort_count++;
	if (abort_count <= 8)
		plat_log("data abort at pc=%07X addr=%08X fsr=%02X mode=%02X\n", C->cur, addr, status, mode5);
#ifndef __sh__
	if (getenv("DREAM_ABORT_STOP")) {
		mach_miss_pc = C->cur;
		plat_fatal("stopping at the first data abort\n");
	}
#endif
	cp15.far = addr;
	cp15.fsr = status;
	take_exception(7, C->cur + 8, 0);
	longjmp(run_env, 0x10 + 1);
}

static void update_irq(void)
{
	C->budget = 0;
}

/* --- memory ---
 * Physical: ROM from 0, mirrored to 16MB. I/O at 0x03000000. One bank of DRAM
 * at 0x10000000, mirrored through its 64MB as an undersized SIMM is, which is
 * how the kernel sizes it. There is no VRAM, so the screen lives in DRAM and
 * IOMD's video DMA registers say where. */
static u32 tlb_flushes;

static void tlb_flush(void)
{
	int p, w, i;
	for (p = 0; p < 2; p++)
		for (w = 0; w < 2; w++)
			for (i = 0; i < TLB_SLOTS; i++)
				tlb[p][w][i].tag = TLB_NONE;
	tlb_flushes++;
}

/* Host memory behind a physical page, or null for I/O and empty space */
static u8 *phys_page(u32 phys, int write)
{
	if (phys < 0x01000000u)
		return write ? 0 : rom + (phys & (ROM_SIZE - 1) & ~PAGE_OFFSET);
	if (phys - 0x10000000u < 0x04000000u)
		return ram + (phys & (RAM_SIZE - 1) & ~PAGE_OFFSET);
	return 0;
}

static u32 phys_ld32(u32 phys)
{
	u8 *page = phys_page(phys, 0);
	return page ? *(u32 *)(page + (phys & 0xFFCu)) : 0;
}

/* Walk the guest's page tables. Returns the physical address, or raises a data
 * abort; with probe set a fault returns 0 and sets *fault instead. */
static u32 translate(u32 addr, int write, int user, int probe, int *fault)
{
	u32 l1, l2, ap, domain, phys, status;
	if (!(cp15.control & CTL_M))
		return addr;
	l1 = phys_ld32((cp15.ttb & 0xFFFFC000u) + ((addr >> 20) << 2));
	domain = (l1 >> 5) & 15;
	switch (l1 & 3) {
	case 2:
		ap = (l1 >> 10) & 3;
		phys = (l1 & 0xFFF00000u) | (addr & 0xFFFFFu);
		status = 0x0D;
		break;
	case 1:
		l2 = phys_ld32((l1 & 0xFFFFFC00u) + (((addr >> 12) & 0xFF) << 2));
		if ((l2 & 3) == 2) {
			ap = (l2 >> (4 + ((addr >> 10) & 3) * 2)) & 3;
			phys = (l2 & 0xFFFFF000u) | (addr & 0xFFFu);
		} else if ((l2 & 3) == 1) {
			ap = (l2 >> (4 + ((addr >> 14) & 3) * 2)) & 3;
			phys = (l2 & 0xFFFF0000u) | (addr & 0xFFFFu);
		} else {
			status = 0x07 | (domain << 4);
			goto failed;
		}
		status = 0x0F;
		break;
	default:
		status = 0x05;
		goto failed;
	}
	switch ((cp15.dacr >> (domain * 2)) & 3) {
	case 1: {
		int ok;
		switch (ap) {
		case 0: ok = !write && ((cp15.control & CTL_R) || ((cp15.control & CTL_S) && !user)); break;
		case 1: ok = !user; break;
		case 2: ok = !user || !write; break;
		default: ok = 1; break;
		}
		if (!ok) {
			status |= domain << 4;
			goto failed;
		}
		break;
	}
	case 3:
		break;
	default:
		status = (status == 0x0D ? 0x09 : 0x0B) | (domain << 4);
		goto failed;
	}
	return phys;
failed:
	if (probe) {
		*fault = 1;
		return 0;
	}
	data_abort(addr, status);
	return 0;
}

/* The pack, where the address is in its window and maps to ROM */
static u8 *mapped_page(u32 addr, u32 phys, int write)
{
	if (addr - PACK_BASE < pack_bytes && phys < 0x01000000u && (cp15.control & CTL_M))
		return write ? 0 : rom + ROM_SIZE + ((addr - PACK_BASE) & ~PAGE_OFFSET);
	return phys_page(phys, write);
}

/* Dirty screen pages. The screen's pages stay out of the write TLB until their
 * first store after each present, which marks them here and puts them in, so
 * the platform only looks at lines on pages something wrote. Every store goes
 * through the TLB, recompiled, interpreted or in an app unit, so none is missed. */
static u8 screen_dirty[RAM_SIZE >> PAGE_SHIFT];
static u32 watch_lo, watch_hi; /* the screen, as page aligned RAM offsets */

static void unwatch_tlb(void)
{
	int p, i;
	for (p = 0; p < 2; p++)
		for (i = 0; i < TLB_SLOTS; i++) {
			tlb_t *e = &tlb[p][1][i];
			if (e->tag != TLB_NONE && (u32)(e->page - ram) - watch_lo < watch_hi - watch_lo)
				e->tag = TLB_NONE;
		}
}

void mach_screen_clean(void)
{
	memset(screen_dirty + (watch_lo >> PAGE_SHIFT), 0, (watch_hi - watch_lo) >> PAGE_SHIFT);
	unwatch_tlb();
}

static void watch_screen(u32 base, u32 end)
{
	u32 lo = base & ~PAGE_OFFSET, hi = (end + PAGE_OFFSET) & ~PAGE_OFFSET;
	if (hi > RAM_SIZE || lo >= hi)
		lo = hi = 0;
	if (lo == watch_lo && hi == watch_hi)
		return;
	watch_lo = lo;
	watch_hi = hi;
	memset(screen_dirty, 1, sizeof(screen_dirty));
	unwatch_tlb();
}

/* Find the page for an access and remember it. Null means I/O, at *phys. */
static u8 *page_in(u32 addr, int write, int user, u32 *phys)
{
	u8 *page;
	*phys = translate(addr, write, user, 0, 0);
	page = mapped_page(addr, *phys, write);
	if (page && write && (u32)(page - ram) - watch_lo < watch_hi - watch_lo)
		screen_dirty[(u32)(page - ram) >> PAGE_SHIFT] = 1;
	if (page) {
		tlb_t *e = TLB_SLOT(tlb[!user][write], addr);
		e->tag = addr >> PAGE_SHIFT;
		e->page = page;
	}
	return page;
}

static u32 io_read(u32 a, int word);
static void io_write(u32 a, u32 v, int word);

static u32 ld32_slow(u32 addr)
{
	u32 phys, v, s = (addr & 3) * 8;
	u8 *page = page_in(addr, 0, !priv, &phys);
	v = page ? *(u32 *)(page + (addr & 0xFFCu)) : io_read(phys & ~3u, 1);
	return s ? (v >> s) | (v << (32 - s)) : v;
}

static u32 ld8_slow(u32 addr)
{
	u32 phys;
	u8 *page = page_in(addr, 0, !priv, &phys);
	return page ? page[addr & PAGE_OFFSET] : io_read(phys, 0) & 0xFF;
}

static void vidc1_write(u32 v);

/* Whether a store is to the Archimedes video chip, where nothing is mapped */
static int is_vidc1(u32 addr)
{
	int fault = 0;
	if (addr - 0x03400000u >= 0x00200000u)
		return 0;
	translate(addr, 1, !priv, 1, &fault);
	return fault;
}

static void st32_slow(u32 addr, u32 v)
{
	u32 phys;
	u8 *page;
	if (is_vidc1(addr)) {
		vidc1_write(v);
		return;
	}
	page = page_in(addr, 1, !priv, &phys);
	if (page)
		*(u32 *)(page + (addr & 0xFFCu)) = v;
	else
		io_write(phys & ~3u, v, 1);
}

static void st8_slow(u32 addr, u32 v)
{
	u32 phys;
	u8 *page = page_in(addr, 1, !priv, &phys);
	if (page)
		page[addr & PAGE_OFFSET] = (u8)v;
	else
		io_write(phys, v & 0xFF, 0);
}

u32 ld32(u32 a)
{
	const tlb_t *e = TLB_SLOT(C->rt, a);
	if (LIKELY(e->tag == a >> PAGE_SHIFT && !(a & 3)))
		return *(u32 *)(e->page + (a & PAGE_OFFSET));
	return ld32_slow(a);
}

u32 ld8(u32 a)
{
	const tlb_t *e = TLB_SLOT(C->rt, a);
	if (LIKELY(e->tag == a >> PAGE_SHIFT))
		return e->page[a & PAGE_OFFSET];
	return ld8_slow(a);
}

void st32(u32 a, u32 v)
{
	const tlb_t *e = TLB_SLOT(C->wt, a);
	if (LIKELY(e->tag == a >> PAGE_SHIFT))
		*(u32 *)(e->page + (a & 0xFFCu)) = v;
	else
		st32_slow(a, v);
}

void st8(u32 a, u32 v)
{
	const tlb_t *e = TLB_SLOT(C->wt, a);
	if (LIKELY(e->tag == a >> PAGE_SHIFT))
		e->page[a & PAGE_OFFSET] = (u8)v;
	else
		st8_slow(a, v);
}

static const u8 slot_of[15] = {
	SLOT(0), SLOT(1), SLOT(2), SLOT(3), SLOT(4), SLOT(5), SLOT(6), SLOT(7),
	SLOT(8), SLOT(9), SLOT(10), SLOT(11), SLOT(12), SLOT(13), SLOT(14),
};

u32 ldm_regs(u32 a, u32 mask)
{
	int r;
	for (r = 0; mask; r++, mask >>= 1)
		if (mask & 1) {
			C->s[slot_of[r]] = ld32(a);
			a += 4;
		}
	return a;
}

void stm_regs(u32 a, u32 mask)
{
	int r;
	for (r = 0; mask; r++, mask >>= 1)
		if (mask & 1) {
			st32(a, C->s[slot_of[r]]);
			a += 4;
		}
}

/* LDRT and friends: the access is checked as user mode would be */
static int enter_user(u32 pc)
{
	int saved = priv;
	C->cur = pc;
	priv = 0;
	update_tables();
	return saved;
}

static void leave_user(int saved)
{
	priv = saved;
	update_tables();
}

u32 ld32T(u32 a, u32 pc) { int s = enter_user(pc); u32 v = ld32(a); leave_user(s); return v; }
u32 ld8T(u32 a, u32 pc) { int s = enter_user(pc); u32 v = ld8(a); leave_user(s); return v; }
void st32T(u32 a, u32 v, u32 pc) { int s = enter_user(pc); st32(a, v); leave_user(s); }
void st8T(u32 a, u32 v, u32 pc) { int s = enter_user(pc); st8(a, v); leave_user(s); }

/* A data abort inside a T access longjmps past leave_user, so the tables are
 * put right from the mode whenever an exception is taken: see set_mode. */

/* Where the interpreter fetches from: the 4KB page holding pc, or null */
const u8 *mach_code_page(u32 pc)
{
	const tlb_t *e = TLB_SLOT(tlb[1][0], pc);
	int fault = 0;
	u32 phys;
	u8 *page;
	if (e->tag == pc >> PAGE_SHIFT)
		return e->page;
	phys = translate(pc, 0, 0, 1, &fault);
	if (fault)
		return 0;
	page = mapped_page(pc, phys, 0);
	if (page) {
		tlb_t *w = TLB_SLOT(tlb[1][0], pc);
		w->tag = pc >> PAGE_SHIFT;
		w->page = page;
	}
	return page;
}

u32 mach_peek(u32 addr)
{
	const u8 *page = mach_code_page(addr);
	return page ? *(const u32 *)(page + (addr & 0xFFCu)) : 0;
}

/* --- CP15 --- */

u32 cp15_read(u32 insn)
{
	switch ((insn >> 16) & 15) {
	case 0: return 0x41007100u; /* ARM710 */
	case 1: return cp15.control;
	case 2: return cp15.ttb;
	case 3: return cp15.dacr;
	case 5: return cp15.fsr;
	case 6: return cp15.far;
	}
	return 0;
}

void cp15_write(u32 insn, u32 v)
{
	switch ((insn >> 16) & 15) {
	case 1:
		if ((cp15.control ^ v) & (CTL_M | CTL_S | CTL_R))
			tlb_flush();
		cp15.control = v;
		/* Without the 32-bit program space the 32-bit modes do not exist. The self
		 * test relies on dropping back when it clears the bit. */
		if (!(v & CTL_P) && C->m32)
			set_mode(mode5 & 3);
		break;
	case 2:
		cp15.ttb = v;
		tlb_flush();
		break;
	case 3:
		cp15.dacr = v;
		tlb_flush();
		break;
	case 5: case 6: case 8: /* flush or purge the TLB */
		tlb_flush();
		break;
	}
}

/* --- IOMD --- */

static struct {
	u8 ctrl, irqa, irqb, irqc, irqd, fiq, mska, mskb, mskc, mskd, mskf;
	u8 romcr[2], refcr, susmode, clkctl, vidmux, dmamsk, dmarq;
	u32 dramcr;
	u32 latch[2], count[2], read[2];
	u32 vidcur, vidend, vidstart, vidinit, vidcr, curscur, cursinit;
	u16 mousex, mousey;
	u8 iotcr, ectcr, dmaext, dmatcr;
} iomd;

static uint64_t last_us, next_frame_us, flyback_end_us;
static int flyback;
static uint64_t next_input_us;

#define POLL_BUDGET 256

static int irq_pending(void)
{
	return ((iomd.irqa | 0x80) & iomd.mska) || (iomd.irqb & iomd.mskb) ||
	       (iomd.irqc & iomd.mskc) || (iomd.irqd & iomd.mskd) || (iomd.dmarq & iomd.dmamsk);
}

static int fiq_pending(void)
{
	return ((iomd.fiq | 0x80) & iomd.mskf) != 0;
}

/* The shared IDE driver names the Archimedes interrupt bit */
void mach_irqb(u32 bits)
{
	if (bits & 0x08)
		iomd.irqb |= IRQB_IDE;
	update_irq();
}

void mach_irqb_clear(u32 bits)
{
	if (bits & 0x08)
		iomd.irqb &= (u8)~IRQB_IDE;
}

void mach_fiq(u32 bits) { (void)bits; }
void mach_fiq_clear(u32 bits) { (void)bits; }

/* --- PS/2 keyboard ---
 * The platform still reports keys by their Archimedes matrix position, so one
 * table turns those into AT scan code set 2. 0xE0xx codes take the prefix. */
static const u16 scancode[0x68] = {
	0x76, 0x05, 0x06, 0x04, 0x0C, 0x03, 0x0B, 0x83, 0x0A, 0x01, 0x09, 0x78, 0x07, 0xE07C, 0x7E, 0xE17E,
	0x0E, 0x16, 0x1E, 0x26, 0x25, 0x2E, 0x36, 0x3D, 0x3E, 0x46, 0x45, 0x4E, 0x55, 0x5D, 0x66, 0xE070,
	0xE06C, 0xE07D, 0x77, 0xE04A, 0x7C, 0x5D, 0x0D, 0x15, 0x1D, 0x24, 0x2D, 0x2C, 0x35, 0x3C, 0x43, 0x44,
	0x4D, 0x54, 0x5B, 0x5D, 0xE071, 0xE069, 0xE07A, 0x6C, 0x75, 0x7D, 0x7B, 0x14, 0x1C, 0x1B, 0x23, 0x2B,
	0x34, 0x33, 0x3B, 0x42, 0x4B, 0x4C, 0x52, 0x5A, 0x6B, 0x73, 0x74, 0x79, 0x12, 0, 0x1A, 0x22,
	0x21, 0x2A, 0x32, 0x31, 0x3A, 0x41, 0x49, 0x4A, 0x59, 0xE075, 0x69, 0x72, 0x7A, 0x58, 0x11, 0x29,
	0xE011, 0xE014, 0xE06B, 0xE072, 0xE074, 0x70, 0x71, 0xE05A,
};

static struct {
	u8 queue[64];
	int head, tail;
	u8 data, cr, command;
	int rx_full, enabled, scanning;
	uint64_t rx_at, tx_at;
	int buttons;
} kb;

static void kb_send(u8 v)
{
	int next = (kb.tail + 1) % 64;
	if (next == kb.head)
		return;
	kb.queue[kb.tail] = v;
	kb.tail = next;
}

static void kb_write(u8 v)
{
#ifdef KB_TRACE
	plat_log("kb %.3f host sends %02X\n", last_us / 1e6, v);
#endif
	kb.tx_at = last_us + 500;
	iomd.irqb &= (u8)~IRQB_KTX;
	if (kb.command) { /* the argument of the last command */
		kb.command = 0;
		kb_send(0xFA);
		return;
	}
	switch (v) {
	case 0xFF:
		kb.head = kb.tail = 0;
		kb.scanning = 1;
		kb_send(0xFA);
		kb_send(0xAA);
		break;
	case 0xF2:
		kb_send(0xFA);
		kb_send(0xAB);
		kb_send(0x83);
		break;
	case 0xED: case 0xF0: case 0xF3:
		kb.command = v;
		kb_send(0xFA);
		break;
	case 0xF4:
		kb.scanning = 1;
		kb_send(0xFA);
		break;
	case 0xF5:
		kb.scanning = 0;
		kb_send(0xFA);
		break;
	case 0xEE:
		kb_send(0xEE);
		break;
	default:
		kb_send(0xFA);
		break;
	}
}

static void kb_tick(uint64_t now)
{
	if (kb.tx_at && now >= kb.tx_at) {
		kb.tx_at = 0;
		iomd.irqb |= IRQB_KTX;
	}
	if (!kb.rx_full && kb.head != kb.tail && kb.enabled && now >= kb.rx_at) {
		kb.data = kb.queue[kb.head];
		kb.head = (kb.head + 1) % 64;
		kb.rx_full = 1;
#ifdef KB_TRACE
		plat_log("kb %.3f keyboard sends %02X\n", now / 1e6, kb.data);
#endif
		iomd.irqb |= IRQB_KRX;
	}
}

void mach_key(int row, int col, int down)
{
	int code = row << 4 | col;
	u16 scan;
	if (row == 7) { /* mouse buttons have their own port here */
		if (down)
			kb.buttons |= 1 << col;
		else
			kb.buttons &= ~(1 << col);
		return;
	}
	if (code >= 0x68 || !(scan = scancode[code]) || !kb.scanning)
		return;
	if (scan >> 8)
		kb_send((u8)(scan >> 8));
	if (!down)
		kb_send(0xF0);
	kb_send((u8)scan);
}

/* Key codes for the controller while an app that wants them runs, or null */
static const u8 *app_pad, *pad_map;

const u8 *mach_pad_map(void)
{
	return pad_map;
}

void mach_mouse(int dx, int dy, int buttons)
{
	iomd.mousex = (u16)(iomd.mousex + dx);
	iomd.mousey = (u16)(iomd.mousey - dy);
	kb.buttons = buttons;
}

/* --- VIDC20 --- */

static struct {
	u32 palette[256], border, cursor[3];
	u32 pal_index;
	u32 hdsr, hder, hcsr, vdsr, vder, vcsr, vcer, hcr, vcr;
	u32 control, sound_freq, sound_ctrl, fsyn, ereg, dctl;
	u8 stereo[8];
} vidc;

static void vidc_write(u32 v)
{
	u32 data = v & 0xFFFFFF;
	switch (v >> 28) {
	case 0:
		vidc.palette[vidc.pal_index] = v & 0x0FFFFFFFu;
		vidc.pal_index = (vidc.pal_index + 1) & 255;
		return;
	case 1:
		vidc.pal_index = v & 255;
		return;
	case 4:
		vidc.border = data;
		return;
	case 5: case 6: case 7:
		vidc.cursor[(v >> 28) - 5] = data;
		return;
	}
	switch (v >> 24) {
	case 0x80: vidc.hcr = data & 0x3FFF; break;
	case 0x83: vidc.hdsr = data & 0x3FFF; break;
	case 0x84: vidc.hder = data & 0x3FFF; break;
	case 0x86: vidc.hcsr = data & 0x3FFF; break;
	case 0x90: vidc.vcr = data & 0x1FFF; break;
	case 0x93: vidc.vdsr = data & 0x1FFF; break;
	case 0x94: vidc.vder = data & 0x1FFF; break;
	case 0x96: vidc.vcsr = data & 0x1FFF; break;
	case 0x97: vidc.vcer = data & 0x1FFF; break;
	case 0xA0: case 0xA1: case 0xA2: case 0xA3: case 0xA4: case 0xA5: case 0xA6: case 0xA7:
		vidc.stereo[(v >> 24) & 7] = data & 7;
		break;
	case 0xB0: vidc.sound_freq = data & 0xFF; break;
	case 0xB1: vidc.sound_ctrl = data & 0xFF; break;
	case 0xC0: vidc.ereg = data; break;
	case 0xD0: vidc.fsyn = data; break;
	case 0xE0: vidc.control = data; break;
	case 0xF0: vidc.dctl = data; break;
	}
}

/* --- VIDC1, for Archimedes software ---
 * Games that set their own colours write the old video chip at 0x3400000, which
 * 3.71 leaves unmapped, so it aborts. The palette, border and pointer colours
 * are taken across to VIDC20; timings, sound and control are left as the OS set
 * them. Like ../mach.c, a palette change part way down the frame is a split:
 * the presenter gets the palette from above it, on the line a 50Hz 312 line
 * Archimedes would have been showing, as these games time it for that. */
static u32 pal_top[256];
static int split_line = -1;
static uint64_t frame_start_us;

static u32 vidc1_colour(u32 e)
{
	return (e & 15) * 0x11 | ((e >> 4) & 15) * 0x1100 | ((e >> 8) & 15) * 0x110000;
}

static void vidc1_palette(u32 n, u32 e)
{
	static const u8 depth[8] = {1, 2, 4, 8, 16, 16, 32, 32};
	u32 i;
	if (depth[(vidc.control >> 5) & 7] != 8) {
		vidc.palette[n] = vidc1_colour(e);
		return;
	}
	/* 256 colours: the register gives the low bits, the pixel the high ones */
	for (i = n; i < 256; i += 16)
		vidc.palette[i] = vidc1_colour((e & 0x737) | ((i & 0x10) >> 1) | ((i & 0x60) << 1) | ((i & 0x80) << 4));
}

static void vidc1_write(u32 v)
{
	u32 reg = v >> 26, data = v & 0x1FFF;
	/* VIDC20 is at 0x3400000 physically on a Risc PC, so software written for
	 * one may store to it there. VIDC1 leaves bits 13 to 25 clear, so a write
	 * with any of them set is VIDC20's, and its palette writes go as such. */
	if (v & 0x03FFE000u) {
		if (v >> 28 <= 1 || (v >> 28 >= 4 && v >> 28 <= 7))
			vidc_write(v);
		return;
	}
	if (reg < 16) {
		int height = (int)vidc.vder - (int)vidc.vdsr;
		int line = (int)((last_us - frame_start_us) / 64) - (312 - height);
		if (split_line < 0 && line > 0 && line < height) {
			u32 before[256];
			memcpy(before, vidc.palette, sizeof(before));
			vidc1_palette(reg, data);
			if (memcmp(before, vidc.palette, sizeof(before))) {
				memcpy(pal_top, before, sizeof(pal_top));
				split_line = line;
			}
			return;
		}
		vidc1_palette(reg, data);
	} else if (reg == 16) {
		vidc.border = vidc1_colour(data);
	} else if (reg >= 17 && reg <= 19) {
		vidc.cursor[reg - 17] = vidc1_colour(data);
	}
}

/* --- sound DMA ---
 * IOMD plays two buffers in turn and interrupts for the next when it swaps. */
static struct {
	u32 cur[2], end[2];
	u8 valid[2], enabled, playing, overrun, irq;
	uint64_t next_us;
} snd;
static s16 sound_linear[256];

static void sound_init(void)
{
	int v;
	for (v = 0; v < 256; v++) {
		int chord = v >> 5, point = (v >> 1) & 15;
		int level = (1 << (chord + 4)) - (1 << 4) + (point << chord);
		sound_linear[v] = (s16)(v & 1 ? -level : level);
	}
}

static void sound_update_irq(void)
{
	if (snd.irq)
		iomd.dmarq |= DMA_SOUND;
	else
		iomd.dmarq &= (u8)~DMA_SOUND;
	update_irq();
}

static u32 sound_status(void)
{
	return (snd.overrun ? 4u : 0) | (snd.irq ? 2u : 0) | (snd.overrun ? !snd.playing : snd.playing);
}

#define SOUND_CHUNK 128

/* Eight bit log samples through eight stereo positions in turn, as on VIDC1 */
static void sound_output(const u8 *src, u32 bytes, u32 period)
{
	static const u8 left[8] = {0, 6, 5, 4, 3, 2, 1, 0};
	static const u8 right[8] = {0, 0, 1, 2, 3, 4, 5, 6};
	s16 out[SOUND_CHUNK * 2];
	u32 group = 1, shift = 0, frames, f, i, n = 0, pos = 0;
	while (1000000 / (period * group) > 30000 && group < 8) {
		group *= 2;
		shift++;
	}
	frames = bytes / group;
	for (f = 0; f < frames; f++) {
		s32 l = 0, r = 0;
		for (i = 0; i < group; i++, pos++) {
			s32 v = sound_linear[src[pos]];
			u32 im = vidc.stereo[(pos + 1) & 7];
			l += v * left[im];
			r += v * right[im];
		}
		out[n * 2] = (s16)(l >> shift);
		out[n * 2 + 1] = (s16)(r >> shift);
		if (++n == SOUND_CHUNK) {
			plat_sound(out, (int)n, (int)(1000000 / (period * group)));
			n = 0;
		}
	}
	if (n)
		plat_sound(out, (int)n, (int)(1000000 / (period * group)));
}

/* Sixteen bit linear stereo for SoundDMA configured 16bit: a word a sample,
 * with the right channel in the low half (*Stereo 1 -127 is the high half).
 * The VIDC20 sends it to an external DAC at a quarter of the rate it takes bytes. */
static void sound_output16(const u8 *src, u32 bytes, u32 rate)
{
	u32 frames = bytes / 4, f, n = 0, step = 1;
	s16 out[SOUND_CHUNK * 2];
	if (rate > 48000) { /* 50kHz, past what the AICA's stream takes */
		rate /= 2;
		step = 2;
	}
	for (f = 0; f < frames; f += step) {
		out[n * 2] = (s16)(src[f * 4 + 2] | src[f * 4 + 3] << 8);
		out[n * 2 + 1] = (s16)(src[f * 4] | src[f * 4 + 1] << 8);
		if (++n == SOUND_CHUNK) {
			plat_sound(out, (int)n, (int)rate);
			n = 0;
		}
	}
	if (n)
		plat_sound(out, (int)n, (int)rate);
}

/* Sound control bit 0 picks VIDC20's 24MHz clock, as the OS always does for 8
 * bit sound, or the 16.9344MHz one for the 44.1kHz family of 16 bit rates. A
 * byte takes (SFR+2)*24 clocks, which on the 24MHz one is (SFR+2) us. */
static u32 sound_clock(void)
{
	return vidc.sound_ctrl & 1 ? 24000000u : 16934400u;
}

static uint64_t sound_us(u32 bytes)
{
	return (uint64_t)bytes * (vidc.sound_freq + 2) * 24 * 1000000u / sound_clock();
}

/* Start the buffer the OS last described: its samples go out whole, and it is
 * done after as long as they take to play */
static void sound_start(int n, uint64_t from)
{
	u32 period = vidc.sound_freq + 2;
	u32 start = snd.cur[n] & (RAM_SIZE - 1) & ~15u, bytes = (snd.end[n] & 0xFF0u) - (snd.cur[n] & 0xFF0u) + 16;
	if (bytes > 4096)
		bytes = 16;
	snd.playing = (u8)n;
	snd.valid[n] = 0;
	snd.overrun = 0;
	snd.irq = 1; /* the other buffer is wanted */
	snd.next_us = from + sound_us(bytes);
	/* Sound control bit 1 picks the serial output, which is 16 bit */
	if (start + bytes > RAM_SIZE)
		return;
	if (vidc.sound_ctrl & 2)
		sound_output16(ram + start, bytes, sound_clock() / (period * 96));
	else
		sound_output(ram + start, bytes, period);
}

static void sound_tick(uint64_t now)
{
	if (!snd.enabled || snd.overrun || now < snd.next_us)
		return;
	if (snd.valid[!snd.playing]) {
		/* From the old deadline, or poll jitter would slow the sample rate down */
		sound_start(!snd.playing, now - snd.next_us > 20000 ? now : snd.next_us);
	} else {
		snd.overrun = 1;
		snd.irq = 1;
	}
	sound_update_irq();
}

static void sound_write(u32 reg, u32 v)
{
	switch (reg) {
	case 0x180: snd.cur[0] = v; break;
	case 0x188: snd.cur[1] = v; break;
	case 0x184: case 0x18C: {
		int n = reg == 0x18C;
		snd.end[n] = v;
		if (snd.overrun && snd.enabled) {
			/* Nothing was playing, so this one does at once. IOMD fetches 16 bytes
			 * ahead of the DAC, and its status is about the fetching: the self test
			 * times two 512 byte buffers at 10us a byte and wants to see them both
			 * gone in 10.03 to 10.29ms, where the playing takes 10.24. */
			sound_start(n, last_us - sound_us(16));
			C->budget = 0;
		} else {
			snd.valid[n] = 1;
			snd.irq = 0;
		}
		sound_update_irq();
		break;
	}
	case 0x190:
		if (v & 0x80) {
			snd.valid[0] = snd.valid[1] = 0;
			snd.playing = 0;
			snd.overrun = 1;
			snd.irq = 1;
		}
		snd.enabled = !!(v & 0x20);
		sound_update_irq();
		break;
	}
}

/* --- IOMD registers --- */

static u32 ticks_ahead;
static u32 t0_owed, stood_ticks; /* see step_timer and machine_tick */
static uint64_t t0_owed_us;      /* when machine_tick may hand over the next owed tick */
static void step_timer(int n, u32 ticks);
static void io_sync(void);

static void timer_load(int n)
{
	iomd.count[n] = iomd.latch[n] ? iomd.latch[n] : 0x10000;
}

#ifdef IO_TRACE
#define IOLOG(...) plat_log(__VA_ARGS__)
#else
#define IOLOG(...) ((void)0)
#endif

static void iomd_write(u32 a, u32 v)
{
	u32 reg = a & 0x1FC;
	v &= reg >= 0x80 ? 0xFFFFFFFFu : 0xFF;
	switch (reg) {
	case 0x00:
		cmos_i2c((int)(v & 2), (int)(v & 1), last_us);
		iomd.ctrl = (u8)(v & 0x7C);
		break;
	case 0x04: kb_write((u8)v); break;
	case 0x08:
		kb.enabled = !!(v & 8);
		kb.cr = (u8)v;
		break;
	case 0x14: iomd.irqa &= (u8)~v; break;
	case 0x18: iomd.mska = (u8)v; break;
	case 0x1C: iomd.susmode = (u8)v; break;
	case 0x28: iomd.mskb = (u8)v; break;
	case 0x38: iomd.mskf = (u8)v; break;
	case 0x3C: iomd.clkctl = (u8)v; break;
	case 0x40: case 0x50:
		iomd.latch[(a >> 4) & 1] = (iomd.latch[(a >> 4) & 1] & 0xFF00) | v;
		break;
	case 0x44: case 0x54:
		iomd.latch[(a >> 4) & 1] = (iomd.latch[(a >> 4) & 1] & 0xFF) | (v << 8);
		break;
	case 0x48: case 0x58:
		/* The count starts now, not at the last poll, and owes nothing for ticks
		 * that delay loops ran the timers ahead by: on a console those add up
		 * faster than time passes, and a timer in debt stands still. */
		ticks_ahead = 0;
		io_sync();
		timer_load((a >> 4) & 1);
		if (reg == 0x48)
			t0_owed = stood_ticks = 0;
		break;
	case 0x4C: case 0x5C:
		/* The kernel's delay loop latches timer 0 over and over and counts the
		 * changes it sees, 400,000 of them for 0.2s. Time here only moves at a
		 * poll, every few hundred branches, so each change would cost a whole
		 * poll: 20s of start up on the harness and far worse on a console. So a
		 * latch moves the timers on one tick, taken off the next real step. */
		step_timer(0, 1);
		step_timer(1, 1);
		ticks_ahead++;
		iomd.read[(a >> 4) & 1] = iomd.count[(a >> 4) & 1] & 0xFFFF;
		break;
	case 0x68: iomd.mskc = (u8)v; break;
	case 0x6C: iomd.vidmux = (u8)v; break;
	case 0x78: iomd.mskd = (u8)v; break;
	case 0x80: iomd.romcr[0] = (u8)v; break;
	case 0x84: iomd.romcr[1] = (u8)v; break;
	case 0x88: iomd.dramcr = v & 0xFF; break;
	case 0x8C: iomd.refcr = (u8)v; break;
	case 0xA0: iomd.mousex = (u16)v; break;
	case 0xA4: iomd.mousey = (u16)v; break;
	case 0xC0: iomd.dmatcr = (u8)v; break;
	case 0xC4: iomd.iotcr = (u8)v; break;
	case 0xC8: iomd.ectcr = (u8)v; break;
	case 0xCC: iomd.dmaext = (u8)v; break;
	case 0x180: case 0x184: case 0x188: case 0x18C: case 0x190:
		io_sync();
		sound_write(reg, v);
		break;
	case 0x1C0: iomd.curscur = v; break;
	case 0x1C4: iomd.cursinit = v; break;
	case 0x1D0: iomd.vidcur = v; break;
	case 0x1D4: iomd.vidend = v; break;
	case 0x1D8: iomd.vidstart = v; break;
	case 0x1DC: iomd.vidinit = v; break;
	case 0x1E0: iomd.vidcr = v; break;
	case 0x1F8: iomd.dmamsk = (u8)v; break;
	default:
		IOLOG("iomd write %03X=%08X\n", reg, v);
		break;
	}
	/* Only a mask can make a waiting interrupt deliverable. Polling after every
	 * write would cost the harness 40us of its clock for each bit of I2C. */
	if (reg == 0x18 || reg == 0x28 || reg == 0x38 || reg == 0x68 || reg == 0x78 || reg == 0x1F8)
		update_irq();
}

static u32 iomd_read(u32 a)
{
	u32 reg = a & 0x1FC, v;
	switch (reg) {
	case 0x00:
		return (cmos_scl() ? 2u : 0) | (cmos_sda() ? 1u : 0) | (flyback ? 0x80u : 0) | iomd.ctrl | 0x40;
	case 0x04:
		v = kb.data;
		kb.rx_full = 0;
		kb.rx_at = last_us + 1000;
		iomd.irqb &= (u8)~IRQB_KRX;
		return v;
	case 0x08:
		/* Bit 2 is the parity bit that came with the byte, which is odd parity */
		return 0x03u | (__builtin_popcount(kb.data) & 1 ? 0 : 0x04u) | (kb.enabled ? 0x08u : 0) |
		       (kb.rx_full ? 0x20u : 0) | (kb.tx_at ? 0 : 0x80u);
	case 0x0C: return 0xFF;
	case 0x10:
		io_sync();
		return iomd.irqa | 0x80u;
	case 0x14:
		io_sync();
		return (iomd.irqa | 0x80u) & iomd.mska;
	case 0x18: return iomd.mska;
	case 0x1C: return iomd.susmode;
	case 0x20: return iomd.irqb;
	case 0x24: return iomd.irqb & iomd.mskb;
	case 0x28: return iomd.mskb;
	case 0x30: return iomd.fiq | 0x80u;
	case 0x34: return (iomd.fiq | 0x80u) & iomd.mskf;
	case 0x38: return iomd.mskf;
	case 0x3C: return iomd.clkctl;
	case 0x40: case 0x50: return iomd.read[(a >> 4) & 1] & 0xFF;
	case 0x44: case 0x54: return iomd.read[(a >> 4) & 1] >> 8;
	case 0x60: return iomd.irqc;
	case 0x64: return iomd.irqc & iomd.mskc;
	case 0x68: return iomd.mskc;
	case 0x6C: return iomd.vidmux;
	case 0x70: return iomd.irqd;
	case 0x74: return iomd.irqd & iomd.mskd;
	case 0x78: return iomd.mskd;
	case 0x80: return iomd.romcr[0];
	case 0x84: return iomd.romcr[1];
	case 0x88: return iomd.dramcr;
	case 0x8C: return iomd.refcr;
	case 0x94: return 0xE7; /* IOMD, as in a Risc PC */
	case 0x98: return 0xD4;
	case 0x9C: return 0;
	case 0xA0: return iomd.mousex;
	case 0xA4: return iomd.mousey;
	case 0xC0: return iomd.dmatcr;
	case 0xC4: return iomd.iotcr;
	case 0xC8: return iomd.ectcr;
	case 0xCC: return iomd.dmaext;
	case 0x180: return snd.cur[0];
	case 0x184: return snd.end[0];
	case 0x188: return snd.cur[1];
	case 0x18C: return snd.end[1];
	case 0x190: return snd.enabled ? 0x20 : 0;
	case 0x194:
		io_sync();
		return sound_status();
	case 0x1C0: return iomd.curscur;
	case 0x1C4: return iomd.cursinit;
	case 0x1D0: return iomd.vidcur;
	case 0x1D4: return iomd.vidend;
	case 0x1D8: return iomd.vidstart;
	case 0x1DC: return iomd.vidinit;
	case 0x1E0: return iomd.vidcr | 0x50;
	case 0x1F0: return iomd.dmarq;
	case 0x1F4: return iomd.dmarq & iomd.dmamsk;
	case 0x1F8: return iomd.dmamsk;
	}
	IOLOG("iomd read %03X\n", reg);
	return 0;
}

/* --- combo chip ---
 * An SMC 37C665 holds the IDE port, the floppy controller and the serial and
 * parallel ports. The kernel looks for it by unlocking its configuration
 * registers (0x55 twice to port 0x3F0) and reading the device ID. Without that
 * it decides there is no disc hardware at all, and ADFS knows no drives. Only
 * the IDE port has anything behind it here. */
static struct {
	u8 reg[16], index, unlocked, keys;
} superio = {{0x3B, 0x9F, 0xDC, 0x78, 0, 0, 0xFF, 0, 0, 0, 0, 0, 0, 0x65, 0x02, 0}, 0, 0, 0};

static int superio_write(u32 port, u8 v)
{
	if (port == 0x3F0) {
		if (superio.unlocked) {
			if (v == 0xAA)
				superio.unlocked = 0;
			else
				superio.index = v & 15;
			return 1;
		}
		if (v == 0x55 && ++superio.keys == 2) {
			superio.unlocked = 1;
			superio.keys = 0;
		} else if (v != 0x55) {
			superio.keys = 0;
		}
		return 1;
	}
	if (port == 0x3F1 && superio.unlocked) {
		if (superio.index < 0xD)
			superio.reg[superio.index] = v;
		return 1;
	}
	return 0;
}

/* --- bus --- */

/* The task file at 0x1F0 and the control and alternate status port. The floppy
 * controller, serial and parallel ports share the chip and are not fitted. */
#define IDE_PORT(p) (((p) & 0x3F8) == 0x1F0 || (p) == 0x3F6)

#ifdef IDE_TRACE
#define IDELOG(...) plat_log(__VA_ARGS__)
#else
#define IDELOG(...) ((void)0)
#endif

static u32 io_read(u32 a, int word)
{
	/* A loop that watches a status register has to see time pass. The self test
	 * gives flyback 72,000 turns of one to show up, sized for bus cycles that
	 * take most of a microsecond each, so a read is charged as four branches. */
	C->budget -= 4;
	if (a - 0x03200000u < 0x10000u)
		return iomd_read(a);
	if ((a & 0xFFFFF000u) == 0x03010000u && ((a >> 2) & 0x3FF) == 0x3F1 && superio.unlocked)
		return superio.reg[superio.index];
	if (ide_owns(a) && IDE_PORT((a >> 2) & 0x3FF)) {
		u32 v = ide_read(a, word);
		IDELOG("ide rd %03X = %04X\n", (a - 0x03010000u) >> 2, v);
		return v;
	}
	if ((a & 0xFFFF0000u) == 0x03310000u) /* mouse buttons, active low */
		return 0x8F | (kb.buttons & 1 ? 0 : 0x40) | (kb.buttons & 2 ? 0 : 0x20) | (kb.buttons & 4 ? 0 : 0x10);
	IOLOG("io read %08X pc=%07X\n", a, C->cur);
	return word ? 0xFFFFFFFFu : 0xFF;
}

static void io_write(u32 a, u32 v, int word)
{
	if (a - 0x03200000u < 0x10000u) {
		iomd_write(a, v);
	} else if (a - 0x03400000u < 0x00200000u) {
		vidc_write(v);
	} else if ((a & 0xFFFFF000u) == 0x03010000u && superio_write((a >> 2) & 0x3FF, (u8)v)) {
		;
	} else if (ide_owns(a) && IDE_PORT((a >> 2) & 0x3FF)) {
		IDELOG("ide wr %03X = %04X\n", (a - 0x03010000u) >> 2, word ? v & 0xFFFF : v & 0xFF);
		ide_write(a, word ? v & 0xFFFF : v, word);
	} else {
#ifdef HW_LOG
		/* The self test blinks fault codes on the floppy drive's light. Its fault
		 * bits are in FIQ mode's r12, with status in the low nine. */
		static int logged;
		if ((a & ~3u) == 0x03010FC8u && !logged++)
			if (cpu_state.fiq[4] & ~0x1FFu) plat_log("self test faults %08lX\n", (unsigned long)(cpu_state.fiq[4] & ~0x1FFu));
#endif
		IOLOG("io write %08X=%08X pc=%07X\n", a, v, C->cur);
	}
}

/* --- control flow --- */

#ifdef ARM_INTERP
void arm_interp(u32 pc);
#endif

static void prefetch_abort(u32 pc)
{
	static u32 count;
	if (count++ < 8)
		plat_log("prefetch abort at pc=%07X r14=%08X mode=%02X\n", pc, R(14), mode5);
#ifndef __sh__
	if (getenv("DREAM_ABORT_STOP"))
		plat_fatal("stopping at the first prefetch abort\n");
#endif
	cp15.far = pc;
	take_exception(7, pc + 4, 0);
	TAIL(dispatch(0x0C));
}

static block_fn table_find(const block_t *table, u32 mask, u32 key)
{
	u32 slot = ((key >> 2) * 2654435761u) >> 8 & mask;
	for (;; slot = (slot + 1) & mask) {
		const block_t *b = &table[slot];
		if (!b->fn)
			return 0;
		if (b->key == key)
			return b->fn;
	}
}

/* Recompiled blocks are keyed by ROM address; anything else is interpreted */
/* --- bundled app units ---
 * The same scheme as ../mach.c: a game recompiled ahead of time is one unit,
 * loaded into the overlay region when its task jumps to the entry point, and
 * only entered at an address whose instruction is still the one it was built
 * from. Games tied to the display get their own vertical sync period. */
static int ov_unit = -1;
static const ov_header_t *ov_header;
static u32 ov_loads, app_frame_us;
static u8 app_running[8];

static void overlay_use(int unit, u32 pc)
{
	if (ov_unit == unit)
		return;
	ov_unit = unit;
	plat_log("overlay %d for pc=%07X\n", unit, pc);
	ov_header = plat_overlay_load(unit);
	ov_loads++;
}

static block_fn app_find(u32 pc, u32 word)
{
	u32 i;
	for (i = 0; i < ov_app_count; i++) {
		const ov_app_t *a = &ov_apps[i];
		u32 mask, slot;
		if (pc < a->start || pc >= a->end)
			continue;
		if (pc == a->entry && word == a->entry_word)
			app_running[i] = 1;
		if (!app_running[i])
			continue;
		overlay_use((int)a->unit, pc);
		mask = ov_header->mask;
		for (slot = ((pc >> 2) * 2654435761u) >> 8 & mask;; slot = (slot + 1) & mask) {
			const block_t *b = &ov_header->table[slot];
			if (!b->fn)
				break;
			if (b->key == pc) {
				if (ov_header->guard[slot] == word) {
					app_frame_us = a->frame_us;
					app_pad = a->pad[0] == PAD_NONE ? 0 : a->pad;
					return b->fn;
				}
				break;
			}
		}
		app_running[i] = 0;
	}
	return 0;
}

/* The next frame's period, which a game that was running in the last one sets */
static u32 frame_period(void)
{
	u32 period = app_frame_us ? app_frame_us : 20000;
	app_frame_us = 0;
	pad_map = app_pad;
	app_pad = 0;
	return period;
}

static block_fn find_block(u32 pc)
{
	if (!mach_code_page(pc))
		return prefetch_abort;
#ifndef ARM_INTERP_ALL
	if (pc < ROM_BASE && ov_app_count) {
		block_fn fn = app_find(pc, mach_peek(pc));
		if (fn)
			return fn;
	}
	if (block_table_mask) {
		/* Blocks have their ROM address compiled in, so the start up code, which
		 * runs from the image at zero and then from a mapping of physical memory,
		 * is left to the interpreter. */
		if (pc - ROM_BASE < ROM_SIZE && (cp15.control & CTL_M)) {
			block_fn fn = table_find(block_table, block_table_mask, pc);
			if (fn)
				return fn;
		}
	}
#endif
#ifdef ARM_INTERP
	return arm_interp;
#else
	mach_miss_pc = pc;
	plat_fatal("no native code for pc=%07X word=%08X\n", pc, mach_peek(pc));
	return 0;
#endif
}

static u32 jump_ring[32], jump_pos;

void dispatch(u32 pc)
{
	jump_ring[jump_pos++ & 31] = pc;
	if (--C->budget < 0)
		TAIL(mach_poll(pc));
	TAIL(find_block(pc)(pc));
}

/* Screen memory is in DRAM, so IOMD's addresses are offsets into it */
static u32 present(void)
{
	static const u8 depth[8] = {1, 2, 4, 8, 16, 16, 32, 32};
	screen_t s;
	memset(&s, 0, sizeof(s));
	s.vidc20 = 1;
	s.width = (int)vidc.hder - (int)vidc.hdsr;
	s.height = (int)vidc.vder - (int)vidc.vdsr;
	s.bpp = depth[(vidc.control >> 5) & 7];
	s.ram = ram;
	s.ram_size = RAM_SIZE;
	s.start = iomd.vidinit & (RAM_SIZE - 1) & ~15u;
	s.base = iomd.vidstart & (RAM_SIZE - 1) & ~15u;
	s.end = (iomd.vidend & (RAM_SIZE - 1) & ~15u) + 16;
	s.palette = split_line >= 0 ? pal_top : vidc.palette;
	s.palette2 = vidc.palette;
	s.split_line = split_line;
	s.cursor_palette[0] = vidc.cursor[0];
	s.cursor_palette[1] = vidc.cursor[1];
	s.cursor_palette[2] = vidc.cursor[2];
	s.cursor_addr = iomd.cursinit & (RAM_SIZE - 1);
	s.cursor_x = (int)vidc.hcsr - (int)vidc.hdsr;
	s.cursor_y = (int)vidc.vcsr - (int)vidc.vdsr;
	s.cursor_h = (int)vidc.vcer - (int)vidc.vcsr;
	if (s.width <= 0 || s.height <= 0 || s.width > 1024 || s.height > 768)
		s.width = s.height = 0;
	watch_screen(s.base, s.end);
	s.dirty = screen_dirty;
	return plat_frame(&s);
}

/* Timer 0 periods one step went past, handed over one per poll: see the same
 * thing in ../mach.c, which has the history. */
/* Only a period the OS would use for its 100Hz clock is owed anything. The
 * kernel also runs timer 0 at a few us to time loops, and the self test runs it
 * at 32ms and fails if it sees it expire. */
#define T0_IS_CLOCK(period) ((period) >= 2000 && (period) <= 40000)

void mach_clock_read(void)
{
	t0_owed = 0;
}

static void step_timer(int n, u32 ticks)
{
	u32 period = iomd.latch[n] ? iomd.latch[n] + 1 : 0x10001;
	if (ticks >= period) {
		if (n == 0 && T0_IS_CLOCK(period) && (t0_owed += ticks / period) > 6000)
			t0_owed = 6000;
		ticks %= period;
	}
	if (iomd.count[n] >= ticks) {
		iomd.count[n] -= ticks;
		if (ticks == 0 || iomd.count[n])
			return;
	} else {
		iomd.count[n] = period - (ticks - iomd.count[n]);
	}
	iomd.irqa |= n ? IRQA_T1 : IRQA_T0;
}

/* Bring the timers up to the present */
static uint64_t time_sync(void)
{
	uint64_t now = plat_time_us();
	u32 ticks = (u32)(now - last_us) * 2;
	last_us = now;
	if (ticks_ahead >= ticks) {
		ticks_ahead -= ticks;
		ticks = 0;
	} else {
		ticks -= ticks_ahead;
		ticks_ahead = 0;
	}
	step_timer(0, ticks);
	step_timer(1, ticks);
	return now;
}

/* The self test times a frame and two sound buffers against the timers and
 * allows each about 0.2ms of error. Polls come further apart than that on a
 * console, so the registers those loops watch look at the clock themselves.
 * A frame that has come due is timed from here and shown at the next poll,
 * which is the next branch. */
static int frame_due;

static void io_sync(void)
{
	uint64_t now = time_sync();
	if (now >= next_frame_us && !frame_due) {
		frame_due = 1;
		next_frame_us = now + frame_period();
		C->budget = 0;
	}
	sound_tick(now);
}

static void machine_tick(void)
{
	uint64_t now = time_sync();
	u32 took;
	/* Owed ticks go a quarter of a period apart. 3.71 clears timer 0 and then
	 * turns interrupts back on while it handles the tick, so one handed over the
	 * moment it clears lands inside the last one's handler. After a console
	 * stalled for a few seconds, as it can while Dreambox waits on the network,
	 * that nested hundreds deep and ran off the end of the 8K IRQ stack. */
	if (t0_owed && !(iomd.irqa & IRQA_T0) && now >= t0_owed_us) {
		u32 period = iomd.latch[0] ? iomd.latch[0] + 1 : 0x10001;
		t0_owed--;
		iomd.irqa |= IRQA_T0;
		t0_owed_us = now + period / 8; /* ticks are 2MHz */
	}
	if (now >= next_frame_us || frame_due) {
		if (!frame_due)
			next_frame_us = now + frame_period();
		frame_due = 0;
		/* The machine stands still while the platform presents, which takes
		 * anything from nothing to 30ms on a console: the timers and the sound
		 * DMA skip that time, and the frame starts when it is over. The self
		 * test times one flyback to the next with timer 0, and two sound buffers
		 * with timer 1, and allows each 0.2ms of error, so anything that let a
		 * present show up in those would fail it. Timer 0 is also the OS clock,
		 * so the periods it missed are owed to it, as they are after any late
		 * poll, which keeps the time of day right. */
		took = present();
		if (took) {
			u32 period = iomd.latch[0] ? iomd.latch[0] + 1 : 0x10001;
			now += took;
			last_us = now;
			if (snd.next_us)
				snd.next_us += took;
			if (T0_IS_CLOCK(period)) {
				stood_ticks += took * 2;
				t0_owed += stood_ticks / period;
				stood_ticks %= period;
				if (t0_owed > 6000)
					t0_owed = 6000;
			}
		}
		next_frame_us = now + frame_period();
		frame_start_us = now;
		split_line = -1;
		flyback_end_us = now + 2000;
		flyback = 1;
		iomd.irqa |= IRQA_FLYBACK;
	} else if (flyback && now >= flyback_end_us) {
		flyback = 0;
	}
	sound_tick(now);
	ide_tick(now);
	kb_tick(now);
	if (now >= next_input_us) {
		next_input_us = now + 10000;
		plat_poll_input();
	}
}

u32 mach_pc_ring[256];
u32 mach_pc_pos;

#ifdef HW_LOG
/* For the heartbeat in dc/main.c: time between polls, charged to ROM or RAM */
u32 mach_prof[2 + 64], mach_splits;
int mach_split_min = 9999, mach_split_max = -1;
static uint64_t prof_last;
#endif

void mach_poll(u32 pc)
{
#ifdef HW_LOG
	{
		uint64_t now = plat_time_us();
		mach_prof[pc - ROM_BASE < ROM_SIZE ? 0 : 1] += (u32)(now - prof_last);
		prof_last = now;
	}
#endif
#ifndef __sh__
	static u32 limit, checked;
	if (!checked++)
		limit = getenv("DREAM_POLLS") ? (u32)atoi(getenv("DREAM_POLLS")) : 0;
	if (limit && mach_pc_pos >= limit)
		plat_fatal("stopped after %u polls at pc=%07X\n", limit, pc);
#endif
	mach_pc_ring[mach_pc_pos++ & 255] = pc;
	C->budget = POLL_BUDGET;
	machine_tick();
	if (fiq_pending() && !(C->psr & PSR_F)) {
		take_exception(1, pc + 4, PSR_F);
		pc = 0x1C;
	} else if (irq_pending() && !(C->psr & PSR_I)) {
		take_exception(2, pc + 4, 0);
		pc = 0x18;
	}
	TAIL(find_block(pc)(pc));
}

#if defined(ARM_INTERP) && !defined(__sh__)
void mach_break(u32 pc)
{
	int i;
	plat_log("break %08X mode=%02X t=%llu irqa=%02X budget=%d:", pc, mode5, (unsigned long long)last_us, iomd.irqa, (int)C->budget);
	for (i = 0; i < 15; i++)
		plat_log(" %08X", R(i));
	plat_log("\n");
}
#endif

void mach_dump(void)
{
	u32 i;
#if defined(ARM_INTERP) && !defined(__sh__)
	{
		extern unsigned long long arm_insns;
		plat_log("interpreted %llu ARM instructions\n", arm_insns);
	}
#endif
	plat_log("aborts %u, last addr=%08X pc=%07X fsr=%02X; tlb flushes %u\n", abort_count, abort_addr,
		abort_pc, cp15.fsr, tlb_flushes);
#ifndef __sh__
	if (getenv("DREAM_L1"))
		for (i = 0x30; i < 0x48; i++)
			plat_log("l1[%03X]=%08X\n", i, phys_ld32((cp15.ttb & 0xFFFFC000u) + i * 4));
#endif
#ifndef __sh__
	if (getenv("DREAM_ZDUMP")) {
		/* Zero page words that point into the given range, as hex lo-hi */
		u32 lo = 0, hi = 0;
		sscanf(getenv("DREAM_ZDUMP"), "%x-%x", &lo, &hi);
		for (i = 0; i < 0x4000; i += 4) {
			u32 v = mach_peek(i);
			if (v >= lo && v < hi)
				plat_log("zero %04X = %08X\n", i, v);
		}
	}
	if (getenv("DREAM_MDUMP")) {
		/* Logical memory lo-hi as hex words, one a line, to build/mdump.txt */
		u32 lo = 0, hi = 0;
		FILE *f = fopen("build/mdump.txt", "w");
		sscanf(getenv("DREAM_MDUMP"), "%x-%x", &lo, &hi);
		for (u32 a = lo & ~3u; f && a < hi; a += 4)
			fprintf(f, "%08X\n", mach_peek(a));
		if (f)
			fclose(f);
	}
#endif
	plat_log("banked sp: usr=%08X fiq=%08X irq=%08X svc=%08X abt=%08X und=%08X\n", bank_sp[0], bank_sp[1],
		bank_sp[2], bank_sp[3], bank_sp[4], bank_sp[5]);
	plat_log("mode=%02X psr=%08X control=%08X ttb=%08X dacr=%08X\n", mode5, cpsr_get(), cp15.control,
		cp15.ttb, cp15.dacr);
	for (i = 0; i < 15; i++)
		plat_log("r%u=%08X ", i, R(i));
	plat_log("\njumps:");
	for (i = jump_pos > 32 ? jump_pos - 32 : 0; i < jump_pos; i++)
		plat_log(" %07X", jump_ring[i & 31]);
	plat_log("\n");
#if defined(ARM_INTERP) && !defined(__sh__)
	{
		extern u32 arm_jumps[256], arm_jump_pos;
		plat_log("interpreter branches:");
		for (i = arm_jump_pos > 96 ? arm_jump_pos - 96 : 0; i < arm_jump_pos; i++)
			plat_log(" %07X", arm_jumps[i & 255]);
		plat_log("\n");
	}
#endif
	for (i = swi_pos > 64 ? swi_pos - 64 : 0; i < swi_pos; i++)
		plat_log("swi %07X m%02X %06X r0=%08X r1=%08X r2=%08X\n", swi_ring[i & 63].pc,
			swi_ring[i & 63].mode, swi_ring[i & 63].num, swi_ring[i & 63].r0,
			swi_ring[i & 63].r1, swi_ring[i & 63].r2);
#if defined(ARM_INTERP_ALL) && !defined(__sh__)
	if (getenv("DREAM_TRACE_OUT")) {
		/* What this run executed, in the format tools/armxlat.py takes with --trace:
		 * a bit per instruction of the 26-bit address space, for code run and for
		 * branch targets. Later runs add to the files already there, unless
		 * DREAM_TRACE_FRESH is set. */
		extern u32 arm_hist_rom[];
		extern u8 arm_jump_rom[];
		static u8 bits[1 << 21], jump[1 << 21];
		char path[512];
		FILE *f;
		u32 n = 0;
		snprintf(path, sizeof(path), "%s.bits", getenv("DREAM_TRACE_OUT"));
		if (!getenv("DREAM_TRACE_FRESH") && (f = fopen(path, "rb"))) {
			fread(bits, 1, sizeof(bits), f);
			fclose(f);
		}
		for (i = 0; i < ROM_SIZE / 4; i++)
			if (arm_hist_rom[i])
				bits[(ROM_BASE >> 5) + (i >> 3)] |= (u8)(1u << (i & 7));
		for (i = 0; i < sizeof(bits); i++)
			n += (u32)__builtin_popcount(bits[i]);
		if ((f = fopen(path, "wb"))) {
			fwrite(bits, 1, sizeof(bits), f);
			fclose(f);
		}
		snprintf(path, sizeof(path), "%s.jump", getenv("DREAM_TRACE_OUT"));
		if (!getenv("DREAM_TRACE_FRESH") && (f = fopen(path, "rb"))) {
			fread(jump, 1, sizeof(jump), f);
			fclose(f);
		}
		for (i = 0; i < ROM_SIZE / 32; i++)
			jump[(ROM_BASE >> 5) + i] |= arm_jump_rom[i];
		if ((f = fopen(path, "wb"))) {
			fwrite(jump, 1, sizeof(jump), f);
			fclose(f);
		}
		snprintf(path, sizeof(path), "%s.ram", getenv("DREAM_TRACE_OUT"));
		if ((f = fopen(path, "wb")))
			fclose(f); /* code in RAM is the interpreter's here */
		plat_log("trace: %u ROM instructions run so far\n", n);
	}
#endif
#if defined(ARM_INTERP) && !defined(__sh__)
	if (getenv("DREAM_PROF")) {
		/* Start up code runs from the ROM's image at zero: by 1KB of address */
		{
			extern u32 arm_hist[];
			u32 k;
			for (k = 0; k < 0x80000 / 1024; k++) {
				unsigned long long sum = 0;
				for (i = 0; i < 256; i++)
					sum += arm_hist[k * 256 + i];
				if (sum > 500000)
					plat_log("low %05X %llu\n", k * 1024, sum);
			}
		}
		/* The busiest ROM instructions */
		extern u32 arm_hist_rom[];
		int n;
		for (n = 0; n < 16; n++) {
			u32 best = 0, at = 0;
			for (i = 0; i < ROM_SIZE / 4; i++)
				if (arm_hist_rom[i] > best) {
					best = arm_hist_rom[i];
					at = i;
				}
			plat_log("prof %07X %u\n", ROM_BASE + at * 4, best);
			arm_hist_rom[at] = 0;
		}
	}
#endif
	{
		/* Return addresses on the SVC stack, innermost first */
		u32 sp = bank_of(mode5) == BANK_SVC ? R(13) : bank_sp[BANK_SVC], n = 0;
		plat_log("svc stack:");
		for (; sp < 0x01C02000u && sp >= 0x01C00000u && n < 24; sp += 4) {
			u32 w = mach_peek(sp) & 0x03FFFFFCu;
			if (w - ROM_BASE < ROM_SIZE) {
				plat_log(" %07X", w);
				n++;
			}
		}
		plat_log("\n");
	}
	plat_log("IOMD irqa=%02X mska=%02X irqb=%02X mskb=%02X dmarq=%02X dmamsk=%02X vidinit=%08X vidcr=%08X\n",
		iomd.irqa, iomd.mska, iomd.irqb, iomd.mskb, iomd.dmarq, iomd.dmamsk, iomd.vidinit, iomd.vidcr);
	plat_log("palette %07X %07X %07X %07X border %06X; vidstart=%08X vidend=%08X\n", vidc.palette[0],
		vidc.palette[1], vidc.palette[2], vidc.palette[3], vidc.border, iomd.vidstart, iomd.vidend);
	plat_log("VIDC control=%06X h %u-%u v %u-%u; kb scanning=%d enabled=%d queued=%d\n", vidc.control,
		vidc.hdsr, vidc.hder, vidc.vdsr, vidc.vder, kb.scanning, kb.enabled, (kb.tail - kb.head) & 63);
}

/* Checksum of the picture, comparable between platforms. It follows the screen
 * round where hardware scrolling has wrapped it, so a command line that has
 * scrolled sums the same however the memory behind it is laid out. */
u32 mach_screen_sum(const screen_t *s)
{
	u32 size = (u32)(s->width * s->bpp / 8) * (u32)s->height, sum = 2166136261u, i, a = s->start;
	for (i = 0; i < size; i++, a++) {
		if (a >= s->end && s->end > s->base)
			a = s->base;
		if (a >= RAM_SIZE)
			break;
		sum = (sum ^ s->ram[a]) * 16777619u;
	}
	return sum;
}

const u8 *mach_cmos(void)
{
	return cmos_ram();
}

u32 mach_polls(void)
{
	return mach_pc_pos;
}

u32 mach_rom_misses(void)
{
	return 0;
}

u32 mach_overlay_loads(void)
{
	return ov_loads;
}

void mach_stop(void)
{
	longjmp(run_env, 1);
}

void mach_init(const u8 *cmos_image)
{
	u32 page;
	int i;
#ifdef CPU_BASE_REG
	C = &cpu_state;
#endif
	pack_bytes = plat_rom_bytes() > ROM_SIZE ? (plat_rom_bytes() - ROM_SIZE + 0x7FFFu) & ~0x7FFFu : 0;
#ifdef __sh__
	/* 32-byte aligned so the disc driver can DMA straight into it */
	ram = memalign(32, RAM_SIZE);
	rom = memalign(32, ROM_SIZE + pack_bytes);
#else
	ram = malloc(RAM_SIZE);
	rom = malloc(ROM_SIZE + pack_bytes);
#endif
	if (!ram || !rom)
		plat_fatal("cannot allocate memory\n");
	memset(ram, 0, RAM_SIZE);
	for (page = 0; page < (ROM_SIZE + pack_bytes) / 0x8000; page++)
		plat_rom_read(page, rom + page * 0x8000);
	plat_hd_prepare(); /* may drop the card, which moves the archive up to master */
	for (i = 0; i < HD_UNITS; i++) {
		u32 sectors = plat_hd_sectors(i);
		if (!sectors)
			break; /* a slave with no master is never configured */
		ide_init(i, sectors, plat_hd_writable(i) ? "Dreamcast SD" : "Archicast archive");
	}
	hd_units = i;
	sound_init();
#ifndef HW_NO_NET /* KOS taking the adapter from dcload can hang at boot */
	plat_net_init();
#endif
#if defined(ARM_INTERP) && !defined(__sh__)
	if (getenv("DREAM_BREAK")) {
		extern u32 arm_break;
		arm_break = (u32)strtoul(getenv("DREAM_BREAK"), 0, 16);
	}
#endif
	memset(&cpu_state, 0, sizeof(cpu_state));
	cpu_state.psr = PSR_I | PSR_F | MODE_SVC;
	cpu_state.fz = 1;
	mode5 = 3;
	priv = 1;
	tlb_flush();
	update_tables();
	iomd.irqa = IRQA_POR;
	iomd.irqb = IRQB_KTX;
	snd.overrun = snd.irq = 1;
	last_us = plat_time_us();
	next_frame_us = last_us + 20000;
	cmos_init(cmos_image, last_us);
	{
		/* 16-bit sound, as *Configure SoundSystem 16bit would set: logical
		 * CMOS byte 0x84 bit 5. SoundDMA reads it once, at reset. */
		u8 *cm = cmos_ram(), old = cm[0xC4];
		cm[0xC4] = (u8)(old | 0x20);
		cm[0x3F] = (u8)(cm[0x3F] + cm[0xC4] - old);
	}
	if (hd_units) {
		/* ADFS keeps the number of IDE discs in the top bits of logical CMOS byte
		 * 0x87 and its default drive in the low bits of 0x0B, as on 3.11. The
		 * checksum at 0x3F has to follow, or the kernel resets the lot. */
		u8 *cm = cmos_ram(), old = cm[0xC7];
		cm[0xC7] = (u8)((old & 0x3F) | (u8)(hd_units << 6));
		cm[0x3F] = (u8)(cm[0x3F] + cm[0xC7] - old);
		if (plat_hd_writable(0)) {
			old = cm[0x4B];
			cm[0x4B] = (u8)((old & 0xF8) | 4);
			cm[0x3F] = (u8)(cm[0x3F] + cm[0x4B] - old);
		}
	}
	cmos_log_clock();
}

void mach_run(u32 start_pc)
{
	int code = setjmp(run_env);
	if (code == 1)
		return;
	/* An abort can leave a user-checked access half done */
	priv = bank_of(mode5) != BANK_USR;
	update_tables();
	dispatch(code ? (u32)code - 1 : start_pc);
}

/* No floppy drive is fitted, so the disc save in the harness has nothing to do */
int fdc_present(void) { return 0; }
void fdc_copy_sector(int index, u8 *dest) { (void)index; (void)dest; }

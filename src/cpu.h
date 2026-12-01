/* Machine state and helpers shared by recompiled ROM code and native drivers. */
#ifndef CPU_H
#define CPU_H
#include <stdint.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef int32_t s32;
typedef int16_t s16;

#define PSR_I (1u << 27)
#define PSR_F (1u << 26)
#define MODE_USR 0
#define MODE_FIQ 1
#define MODE_IRQ 2
#define MODE_SVC 3
#define PC_MASK 0x3FFFFFCu

/* The first 16 words are reachable with SH-4 short displacements, so they hold
 * the registers and flags used most: r0-r7, r12-r14, flags, budget. */
typedef struct {
	union {
		u32 s[20];
		struct {
			u32 pad_low[11];
			u32 fn, fz, fc, fv; /* N is bit 31 of fn, Z means fz==0, C and V are 0 or 1 */
			s32 budget;
			u32 pad_high[4];
		};
	};
	u32 cur;            /* PC reported if a memory access aborts */
	u32 psr;            /* I, F and mode bits in their R15 positions */
#ifdef MACH_RPC
	struct tlb *rt, *wt; /* translation caches for the current privilege */
#else
	u8 **rt, **wt;      /* page tables for the current privilege */
#endif
	u32 usr[7], fiq[7], irq[2], svc[2]; /* banked r8-r14 */
	u32 m32;            /* Risc PC only: in a 32-bit mode, where r15 is the bare PC */
} cpu_t;

#define SLOT(n) ((n) < 8 ? (n) : (n) < 12 ? (n) + 8 : (n) - 4)
#define R(n) (C->s[SLOT(n)])

/* Needs -ffixed-r14 everywhere: without it GCC still borrows r14 as a scratch
 * register inside functions, and helpers called meanwhile see the wrong C. */
#ifdef __sh__
register cpu_t *C asm("r14");
#define CPU_BASE_REG 1
#else
extern cpu_t cpu_state;
#define C (&cpu_state)
#endif
extern cpu_t cpu_state;

#define TAIL(call) __attribute__((musttail)) return call

#define F_N ((s32)C->fn < 0)
#define F_Z (C->fz == 0)
#define F_C (C->fc)
#define F_V (C->fv)

u32 R15_FULL(u32 pc);

typedef void (*block_fn)(u32);
typedef struct { u32 key; block_fn fn; } block_t;
extern const block_t block_table[], ram_table[];
extern const u32 block_table_mask, ram_table_mask;

/* Code overlays: one unit from disc occupies the overlay region at a time. Nothing
 * on the native stack refers to a block, so any dispatch can swap units. */
#define OV_MAGIC 0x4F564C59u
#ifdef __sh__
#define OV_SECTION __attribute__((section(".ovhdr")))
#else
#define OV_SECTION
#endif
#define OVERLAY_BYTES 0x110000u
typedef struct { u32 magic; const block_t *table; u32 mask; const u32 *guard; } ov_header_t;
typedef struct { u32 start, end, unit; } ov_range_t;
extern const ov_range_t ov_ranges[];
extern const u32 ov_range_count, ov_units;

#define PAD_BUTTONS 8 /* left, right, up, down, A, B, X, Start */

/* Bundled apps. Each is an overlay unit, but its code runs at its load address in
 * RAM, which other tasks share, so entry is by address and instruction word. */
#define PAD_NONE 0xFF
typedef struct { u32 start, end, entry, entry_word, unit, frame_us; u8 pad[PAD_BUTTONS]; } ov_app_t;
extern const ov_app_t ov_apps[];
extern const u32 ov_app_count, rom_ext_pages;

void dispatch(u32 pc);
void mach_poll(u32 pc);
void swi_insn(u32 pc);
void undef_insn(u32 pc);
void psr_write(u32 value);
u32 usr_get(int reg);
void usr_set(int reg, u32 value);

u32 ld32(u32 addr);
u32 ld8(u32 addr);
void st32(u32 addr, u32 value);
void st8(u32 addr, u32 value);
u32 ldm_regs(u32 addr, u32 mask);
void stm_regs(u32 addr, u32 mask);
u32 ld32T(u32 addr, u32 pc);
u32 ld8T(u32 addr, u32 pc);
void st32T(u32 addr, u32 value, u32 pc);
void st8T(u32 addr, u32 value, u32 pc);

#define LIKELY(x) __builtin_expect(!!(x), 1)
#ifdef MACH_RPC
/* Risc PC (RISC OS 3.5 to 3.7): 4KB pages behind an ARM MMU, so the tables are a
 * direct-mapped cache of translations, filled from the guest's own page tables.
 * A slot holds the page it maps or TLB_NONE, and page is the host memory. */
#define PAGE_SHIFT 12
#define PAGE_OFFSET 0xFFFu
#define TLB_SLOTS 1024
#define TLB_NONE 0xFFFFFFFFu
typedef struct tlb { u32 tag; u8 *page; } tlb_t;
typedef tlb_t *mem_table_t;
#define TLB_SLOT(table, a) (&(table)[((a) >> PAGE_SHIFT) & (TLB_SLOTS - 1)])
static inline u8 *mem_page(mem_table_t table, u32 a)
{
	const tlb_t *e = TLB_SLOT(table, a);
	return LIKELY(e->tag == a >> PAGE_SHIFT) ? e->page : 0;
}
#define ADDR_HIGH 0u /* data addresses are 32 bits wide */
/* A value on its way into the PC: all of it in a 32-bit mode */
#define PC_OF(v) ((v) & (__builtin_expect(C->m32, 0) ? 0xFFFFFFFCu : PC_MASK))
u32 arm_mrs(int spsr);
void arm_msr(int spsr, u32 value, int control);
u32 cp15_read(u32 insn);
void cp15_write(u32 insn, u32 value);
int mach_privileged(void);
#else
#define PAGE_SHIFT 15
#define PAGE_OFFSET 0x7FFFu
#define PAGE_INDEX(a) (((a) >> PAGE_SHIFT) & 0x7FF)
typedef u8 **mem_table_t;
static inline u8 *mem_page(mem_table_t table, u32 a)
{
	return table[PAGE_INDEX(a)];
}
#define ADDR_HIGH 0xFC000000u /* a 26-bit address bus */
#endif

static inline u32 shift_r(int kind, u32 v, u32 s)
{
	if (!s)
		return v;
	switch (kind) {
	case 0: return s > 31 ? 0 : v << s;
	case 1: return s > 31 ? 0 : v >> s;
	case 2: return (u32)((s32)v >> (s > 31 ? 31 : s));
	}
	s &= 31;
	return s ? (v >> s) | (v << (32 - s)) : v;
}

static inline u32 shift_c(int kind, u32 v, u32 s, u32 *carry)
{
	if (!s)
		return v;
	switch (kind) {
	case 0: *carry = s > 32 ? 0 : (v >> (32 - s)) & 1; break;
	case 1: *carry = s > 32 ? 0 : (v >> (s - 1)) & 1; break;
	case 2: *carry = s > 31 ? v >> 31 : (v >> (s - 1)) & 1; break;
	default: *carry = (v >> ((s - 1) & 31)) & 1; break;
	}
	return shift_r(kind, v, s);
}

/* Native machine layer (mach.c) */
void mach_init(const u8 *cmos_image);
void mach_run(u32 start_pc);
void mach_stop(void);
void mach_key(int row, int col, int down);
const u8 *mach_pad_map(void);
void mach_mouse(int dx, int dy, int buttons);

/* Screen description handed to the platform on each frame */
typedef struct {
	int width, height, bpp;
	const u8 *ram;
	u32 ram_size, start, base, end; /* physical byte offsets; wraps end to base */
	int vidc20;                      /* palettes are 256 entries of 0x00BBGGRR, not VIDC1's */
	const u32 *palette;              /* VIDC 13-bit entries; 16 logical + border */
	const u32 *palette2;             /* in force from split_line down, if that is not -1 */
	int split_line;
	u32 cursor_palette[3];
	u32 cursor_addr;                 /* physical */
	int cursor_x, cursor_y, cursor_h;
	const u8 *dirty;                 /* per 4KB page of RAM, written since mach_screen_clean; null if not tracked */
} screen_t;

void mach_screen_clean(void);

u32 mach_screen_sum(const screen_t *s);
u32 mach_polls(void);
u32 mach_rom_misses(void);
u32 mach_overlay_loads(void);
const u8 *mach_cmos(void);

/* The PCF8583 clock chip and its CMOS RAM on the I2C lines (cmos.c). Both
 * machines wire it to the same two bits of their I/O control register. */
void cmos_init(const u8 *image, uint64_t now);
void cmos_i2c(int clock, int data, uint64_t now);
int cmos_scl(void);
int cmos_sda(void);
u8 *cmos_ram(void);
void cmos_log_clock(void);
void mach_clock_read(void); /* the kernel is setting its clock from the chip */

/* Floppy driver (fdc.c) */
void fdc_init(void);
void fdc_tick(uint64_t now);
void fdc_write(u32 addr, u32 value);
u32 fdc_read(u32 addr);
void fdc_latch_a(u32 value);
void fdc_latch_b(u32 value);
int fdc_ready(void);
int fdc_present(void);
void fdc_copy_sector(int index, u8 *dest); /* 1024 bytes */

/* IDE drives (ide.c) and the formatter (hdformat.c). Unit 0 is the master, which
 * is the card when there is one, and unit 1 the slave. */
#define HD_UNITS 2
#define HD_HEADS 16
#define HD_SPT 63
void ide_init(int unit, u32 sectors, const char *model);
void ide_tick(uint64_t now);
int ide_owns(u32 addr);
u32 ide_read(u32 addr, int word);
void ide_write(u32 addr, u32 value, int word);
int hd_is_formatted(void);
int hd_format(u32 sectors);
void mach_irqb(u32 bits);
void mach_irqb_clear(u32 bits);
void mach_fiq(u32 bits);
void mach_fiq_clear(u32 bits);

/* DreamNet SWIs (net.c): a chunk from the range RISC OS leaves to users */
#define NET_SWI_BASE 0xCDC00u
#define NET_SWI_MASK 0x3Fu
void net_swi(u32 op);

/* Provided by each platform */
uint64_t plat_time_us(void);
int64_t plat_rtc_secs(void);     /* the platform's clock: Unix seconds, local time */
void plat_rtc_set(int64_t secs); /* RISC OS set its clock; keep it where it survives power off */
void plat_rom_read(u32 page, u8 *dest); /* one 32KB ROM page; may block on disc */
u32 plat_rom_bytes(void);              /* the size of rom.bin: the ROM and the app pack */
const ov_header_t *plat_overlay_load(int unit); /* may block on disc */
int plat_disc_open(void);      /* 0 for an empty drive */
int plat_disc_read(u8 *sector); /* the next 1024 bytes; 0 at the end */
void plat_disc_close(void);
int plat_hd_prepare(void);      /* offers to format the card; declined, it is dropped */
u32 plat_hd_sectors(int unit);  /* 0 when nothing is attached there */
int plat_hd_writable(int unit); /* the card is; a disc streamed off the CD is not */
int plat_hd_read(int unit, u32 lba, u8 *dest);
int plat_hd_write(int unit, u32 lba, const u8 *src);
u32 plat_frame(const screen_t *screen); /* returns the microseconds it took */
void plat_poll_input(void);
void plat_sound(const s16 *stereo, int frames, int rate); /* interleaved left, right */
void plat_log(const char *fmt, ...);
void plat_fatal(const char *fmt, ...);
#endif

/* The minimal ARMv7 interpreter for the obfuscated ADI core. See the
 * header for why it exists. The decode covers the executed classes
 * (131 (cond, op-byte) classes; 76 base mnemonics incl. the NEON subset
 * the cipher path uses); anything outside aborts loudly. */
#include "arminterp.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define AI_MAX_IMAGES 12
#define AI_MAX_EXT    2048

struct ai_image {
	uint8_t *base;           /* host pointer of the mapped segment set */
	uint32_t bias;           /* the address the image's vaddr 0 sits at */
	uint32_t len;            /* mapped length (MemSiz of the PT_LOADs) */
	const void *elf;         /* the original ELF bytes (for .dynsym) */
	size_t elf_len;
};

struct ai_ext {
	/* the C++ mangled names routinely run past 64 bytes (the libc++
	 * shared_weak_count/type_info names), and a truncated name never
	 * matches its lookup again -- size the slot for the real names. */
	char name[256];
	uint32_t (*fn)(arm_interp_t *, void *ud);
	void *ud;
};

struct arm_interp {
	struct ai_image imgs[AI_MAX_IMAGES];
	int nimgs;
	uint32_t img_len;        /* the bias-0 image length (the stack window
				  * sits directly above it in the same block) */
	struct ai_ext ext[AI_MAX_EXT];
	int next_ext;
	uint32_t heap_top;       /* bump pointer in the heap region */
	uint32_t r[16];          /* r0..r12, sp, lr, pc */
	uint32_t cpsr;           /* N Z C V in bits 31..28 */
	uint64_t d[32];          /* the NEON/FP d registers (q = pairs) */
	uint32_t *regs;          /* scratch: the caller's stack region */
	uint32_t ret_sentinel;
	uint32_t it_cond, it_mask; /* the Thumb IT block state */
	int running;
};

/* ---- the ARM address space: images, a heap, and a stack -------------- */

static void ai_ring_dump(arm_interp_t *ai);

/* the last-decoded ring: the fault dump shows the path that led there */
#define AI_RING 32
static uint32_t g_ring_pc[AI_RING], g_ring_w[AI_RING];
static int g_ring_i;

/* The stack: a fixed window above the bias-0 image. The obfuscated code
 * uses sp-relative addressing only. */
#define AI_STACK_BASE 0x7ff00000u
#define AI_STACK_SIZE 0x00100000u

static uint8_t *ai_ptr(arm_interp_t *ai, uint32_t addr, uint32_t len) {
	for (int i = 0; i < ai->nimgs; i++) {
		uint32_t off = addr - ai->imgs[i].bias;
		if (off < ai->imgs[i].len && len <= ai->imgs[i].len - off)
			return ai->imgs[i].base + off;
	}
	if (addr >= AI_HEAP_BASE && addr - AI_HEAP_BASE < AI_HEAP_SIZE &&
	    len <= AI_HEAP_SIZE - (addr - AI_HEAP_BASE))
		return ai->imgs[0].base + ai->imgs[0].len + AI_STACK_SIZE +
		       (addr - AI_HEAP_BASE);
	return NULL;
}

static uint8_t *ai_stack_ptr(arm_interp_t *ai, uint32_t addr, uint32_t len) {
	if (addr >= AI_STACK_BASE && addr - AI_STACK_BASE < AI_STACK_SIZE &&
	    len <= AI_STACK_SIZE - (addr - AI_STACK_BASE))
		return ai->imgs[0].base + ai->imgs[0].len +
		       (addr - AI_STACK_BASE);
	return NULL;
}

static uint8_t *ai_mem(arm_interp_t *ai, uint32_t addr, uint32_t len) {
	uint8_t *p = ai_ptr(ai, addr, len);
	if (p)
		return p;
	return ai_stack_ptr(ai, addr, len);
}

static uint32_t ai_ld(arm_interp_t *ai, uint32_t addr) {
	uint8_t *p = ai_mem(ai, addr, 4);
	if (!p) {
		fprintf(stderr, "arminterp: load fault at %#x (pc=%#x)\n",
			addr, ai->r[15]);
		ai_ring_dump(ai);
		ai->running = 0;
		return 0;
	}
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void ai_st(arm_interp_t *ai, uint32_t addr, uint32_t v) {
	uint8_t *p = ai_mem(ai, addr, 4);
	if (!p) {
		fprintf(stderr, "arminterp: store fault at %#x (pc=%#x)\n",
			addr, ai->r[15]);
		ai_ring_dump(ai);
		ai->running = 0;
		return;
	}
	p[0] = v & 0xff;
	p[1] = (v >> 8) & 0xff;
	p[2] = (v >> 16) & 0xff;
	p[3] = (v >> 24) & 0xff;
}

/* ---- flags ----------------------------------------------------------- */

static void ai_setnz(arm_interp_t *ai, uint32_t v) {
	ai->cpsr &= ~0xC0000000u;
	if (v & 0x80000000u)
		ai->cpsr |= 0x80000000u;
	if (v == 0)
		ai->cpsr |= 0x40000000u;
}

static int ai_cond(arm_interp_t *ai, uint32_t cond) {
	uint32_t f = ai->cpsr >> 28;
	int N = (f >> 3) & 1, Z = (f >> 2) & 1, C = (f >> 1) & 1, V = f & 1;
	switch (cond) {
	case 0: return Z;
	case 1: return !Z;
	case 2: return C;
	case 3: return !C;
	case 4: return N;
	case 5: return !N;
	case 6: return V;
	case 7: return !V;
	case 8: return C && !Z;
	case 9: return !C || Z;
	case 10: return N == V;
	case 11: return N != V;
	case 12: return !Z && (N == V);
	case 13: return Z || (N != V);
	case 14: return 1;
	default: return 0;
	}
}

/* ---- the barrel shifter (with carry) ---------------------------------- */

static uint32_t ai_shf(arm_interp_t *ai, uint32_t v, uint32_t type,
		       uint32_t amt, int *carry) {
	amt &= 0xff;
	if (type == 0) { /* LSL */
		if (amt == 0) return v;
		if (amt > 32) { if (carry) *carry = 0; return 0; }
		if (carry) *carry = amt <= 32 ? ((v >> (32 - amt)) & 1) : 0;
		return amt == 32 ? 0 : v << amt;
	}
	if (type == 1) { /* LSR */
		if (amt == 0) { if (carry) *carry = (v >> 31) & 1; return 0; }
		if (carry) *carry = (v >> (amt - 1)) & 1;
		return amt >= 32 ? 0 : v >> amt;
	}
	if (type == 2) { /* ASR */
		if (amt == 0) { if (carry) *carry = (v >> 31) & 1; return v; }
		if (carry) *carry = (v >> (amt - 1)) & 1;
		return amt >= 32
			   ? ((v & 0x80000000u) ? 0xffffffffu : 0)
			   : (uint32_t)((int32_t)v >> amt);
	}
	/* ROR / RRX */
	if (amt == 0) { /* RRX */
		uint32_t c = carry ? *carry : ((ai->cpsr >> 29) & 1);
		if (carry) *carry = v & 1;
		return (v >> 1) | (c << 31);
	}
	if (carry) *carry = (v >> ((amt - 1) & 31)) & 1;
	amt &= 31;
	return (v >> amt) | (v << ((32 - amt) & 31));
}

/* ---- the interpreter loop --------------------------------------------- */

static uint32_t ai_ror_imm(arm_interp_t *ai, uint32_t imm12, int *carry) {
	uint32_t r = imm12 & 0xff, s = (imm12 >> 8) & 0xf;
	if (s == 0)
		return r; /* rotate 0: the value unchanged (not RRX) */
	return ai_shf(ai, r, 3, s * 2, carry);
}

/* NEON helpers: the executed subset operates on q/d registers as bytes. */
static uint8_t *ai_dreg(arm_interp_t *ai, int d) {
	return (uint8_t *)&ai->d[d & 31];
}

static void ai_ring_dump(arm_interp_t *ai) {
	fprintf(stderr, "arminterp: ring (pc, w):\n");
	for (int k = 0; k < AI_RING; k++) {
		int i = (g_ring_i + k) % AI_RING;
		if (!g_ring_pc[i])
			continue;
		fprintf(stderr, "  pc=%08x w=%08x\n", g_ring_pc[i],
			g_ring_w[i]);
	}
	fprintf(stderr, "  r0=%08x r1=%08x r2=%08x r3=%08x r4=%08x r5=%08x\n",
		ai->r[0], ai->r[1], ai->r[2], ai->r[3], ai->r[4], ai->r[5]);
}

static void ai_undef_op(arm_interp_t *ai, uint32_t w) {
	fprintf(stderr, "arminterp: unhandled instruction %#x at pc=%#x\n",
		w, ai->r[15]);
	ai_ring_dump(ai);
	ai->running = 0;
}

/* ---- the Thumb / Thumb-2 subset ----------------------------------------
 * The C++ runtime closure (the ctors and the helpers the obfuscated
 * entry points reach) is compiled Thumb. The decoder covers the
 * compiler-generated subset: the 16-bit moves/loads/stores/branches,
 * cbz/cbnz, the IT block condition tracking, and the 32-bit T2 data
 * processing, load/store (immediate/pre/post), ldm/stm, ldrd/strd and
 * the branch family. Anything else stops loudly. */

static uint16_t ai_ldh(arm_interp_t *ai, uint32_t addr) {
	uint8_t *p = ai_mem(ai, addr, 2);
	if (!p) {
		fprintf(stderr,
			"arminterp: load16 fault at %#x (pc=%#x)\n",
			addr, ai->r[15]);
		ai_ring_dump(ai);
		ai->running = 0;
		return 0;
	}
	return (uint16_t)(p[0] | (p[1] << 8));
}

/* flag helpers shared with the Thumb decode */
static void ai_setnzcv(arm_interp_t *ai, uint32_t res, int carry,
		       int carry_in) {
	(void)carry_in;
	ai_setnz(ai, res);
	if (carry >= 0)
		ai->cpsr = (ai->cpsr & ~(1u << 29)) |
			   (uint32_t)(carry ? 1u : 0u) << 29;
}

static void ai_thumb_undef(arm_interp_t *ai, uint32_t pc, uint16_t hw1,
			   uint16_t hw2) {
	fprintf(stderr,
		"arminterp: unhandled Thumb %#04x%04x at pc=%#x\n",
		hw1, hw2, pc);
	ai_ring_dump(ai);
	ai->running = 0;
}

static uint32_t g_watch_pc;
static int g_watch_init;

static void ai_step_thumb(arm_interp_t *ai) {
	uint32_t pc0 = ai->r[15] & ~1u; /* the Thumb pc: current + 4 base */
	uint16_t hw = ai_ldh(ai, pc0);
	if (!ai->running)
		return;
	if (pc0 >= 0x100fa114 && pc0 <= 0x100fa124)
		fprintf(stderr, "T pc=%08x hw=%04x r0=%08x r7=%08x r15=%08x\n",
				pc0, hw, ai->r[0], ai->r[7], ai->r[15]);
	if (!g_watch_init) {
		g_watch_init = 1;
		const char *e = getenv("AI_WATCH_PC");
		if (e)
			g_watch_pc = (uint32_t)strtoul(e, NULL, 16);
	}
	if (g_watch_pc && (pc0 == g_watch_pc || (pc0 | 1u) == g_watch_pc)) {
		fprintf(stderr,
			"TWATCH pc=%08x: r0=%08x r1=%08x r2=%08x r3=%08x "
			"r4=%08x r5=%08x r7=%08x r8=%08x r9=%08x sp=%08x lr=%08x "
			"it_cond=%x it_mask=%x cpsr=%08x\n",
			pc0, ai->r[0], ai->r[1], ai->r[2], ai->r[3], ai->r[4],
			ai->r[5], ai->r[7], ai->r[8], ai->r[9], ai->r[13],
			ai->r[14], ai->it_cond, ai->it_mask, ai->cpsr);
		fprintf(stderr, "  hw=%04x\n", hw);
		for (int k = 0; k < 8; k++) {
			uint32_t v = 0;
			arm_interp_read(ai, ai->r[0] + (uint32_t)k * 4, &v, 4);
			fprintf(stderr, "  [r0+%02x] = %08x\n", k * 4, v);
		}
	}
	g_ring_pc[g_ring_i] = pc0;
	g_ring_w[g_ring_i] = hw;
	g_ring_i = (g_ring_i + 1) % AI_RING;
	uint32_t next = pc0 + ((hw & 0xE000) == 0xE000 &&
			       (hw & 0x1800) != 0x0000
			       ? 4 : 2); /* 32-bit T2 instructions */
	uint32_t nextpc = next;

	/* the IT condition for this instruction */
	uint32_t cond = 0xe;
	if (ai->it_mask) {
		cond = ai->it_cond ^
		       (((ai->it_mask >> 3) & 1) ? 0 : 1);
		ai->it_mask = (ai->it_mask << 1) & 0xf;
	}
	if (cond != 0xf && !ai_cond(ai, cond)) {
		/* a conditional-fail still consumes 32-bit forms */
		ai->r[15] = nextpc | 1u;
		return;
	}

	/* ---- 32-bit Thumb-2 ---- */
	if ((hw & 0xE000) == 0xE000 && (hw & 0x1800) != 0x0000) {
		uint16_t hw2 = ai_ldh(ai, pc0 + 2);
		if (!ai->running)
			return;
		if (g_ring_i > 0) {
			g_ring_w[(g_ring_i + AI_RING - 1) % AI_RING] |=
				((uint32_t)hw2 << 16);
		}
		uint32_t w = ((uint32_t)hw << 16) | hw2;
		uint32_t rn = (w >> 16) & 0xf;
		uint32_t rd = (w >> 8) & 0xf;
		uint32_t rm = w & 0xf;
		/* the branch family: hw2 bits 15..14 = 11 (BL/BLX) or
		 * 10 (B.W T3/T4); the DP/load-store use 00/01 */
		if ((hw2 & 0xC000) == 0xC000) {
			/* BL (bit 12 = 1, the Thumb target) / BLX (bit
			 * 12 = 0, the ARM target) */
			int32_t off = ((w >> 26) & 1) << 24;
			off |= ((~((hw2 >> 13) & 1) ^ ((w >> 26) & 1)) & 1)
				       << 23;
			off |= ((~((hw2 >> 11) & 1) ^ ((w >> 26) & 1)) & 1)
				       << 22;
			off |= (hw & 0x3ff) << 12;
			off |= ((hw2 >> 1) & 0x7ff) << 1;
			if (off & 0x1000000)
				off -= 0x2000000;
			ai->r[14] = nextpc | 1u;
			ai->r[15] = (pc0 + off) | ((hw2 & 0x1000) ? 1u : 0u);
			return;
		}
		if ((hw2 & 0xC000) == 0x8000) {
			if (hw2 & 0x1000) {
				/* B.W (T4) */
				int32_t off = ((w >> 26) & 1) << 24;
				off |= ((~((hw2 >> 13) & 1) ^
					 ((w >> 26) & 1)) & 1)
					       << 23;
				off |= ((~((hw2 >> 11) & 1) ^
					 ((w >> 26) & 1)) & 1)
					       << 22;
				off |= (hw & 0x3ff) << 12;
				off |= (hw2 & 0x7ff) << 1;
				if (off & 0x1000000)
					off -= 0x2000000;
				ai->r[15] = (pc0 + off) | 1u;
				return;
			}
			/* B<cc>.W (T3) */
			uint32_t c = (hw >> 6) & 0xf;
			int32_t off = ((w >> 26) & 1) << 20;
			off |= ((~((hw2 >> 13) & 1) ^ ((w >> 26) & 1)) & 1)
				       << 19;
			off |= ((~((hw2 >> 11) & 1) ^ ((w >> 26) & 1)) & 1)
				       << 18;
			off |= (hw & 0x3f) << 12;
			off |= (hw2 & 0x7ff) << 1;
			if (off & 0x100000)
				off -= 0x200000;
			if (ai_cond(ai, c)) {
				ai->r[15] = (pc0 + off) | 1u;
				return;
			}
			ai->r[15] = nextpc | 1u;
			return;
		}
		/* LDM / STM (T2): bit 6 = 0 (the dual forms have 1) */
		if ((hw & 0xFE40) == 0xE800) {
			uint32_t P = (hw >> 8) & 1, U = (hw >> 7) & 1;
			uint32_t Wb = (hw >> 5) & 1, L = (hw >> 4) & 1;
			uint32_t list = hw2;
			int cnt = __builtin_popcount(list);
			uint32_t addr = ai->r[rn];
			uint32_t wb = addr;
			if (P && !U) { /* DB */
				addr -= cnt * 4;
				wb = addr;
			}
			for (int i = 0; i < 16; i++) {
				if (!(list & (1u << i)))
					continue;
				if (L) {
					uint32_t v = ai_ld(ai, addr);
					ai->r[i] = v; /* pc keeps bit 0 */
				} else {
					ai_st(ai, addr, i == 15 ? pc0 + 4
								: ai->r[i]);
				}
				addr += 4;
			}
			if (Wb && rn != 15)
				ai->r[rn] = (!P && U) ? wb + cnt * 4 : wb;
			if (!(list & 0x8000))
				ai->r[15] = nextpc | 1u;
			return;
		}
		/* LDRD / STRD (T1) */
		if ((hw & 0xFE40) == 0xE840) {
			uint32_t P = (hw >> 8) & 1, U = (hw >> 7) & 1;
			uint32_t Wb = (hw >> 5) & 1, L = (hw >> 4) & 1;
			uint32_t rt = (hw2 >> 12) & 0xf;
			uint32_t rt2 = (hw2 >> 8) & 0xf;
			int32_t imm = ((hw2 >> 0) & 0xff);
			if (imm & 0x80)
				imm -= 0x100;
			imm *= 4;
			uint32_t addr = ai->r[rn] + (P ? (U ? imm : -imm)
						       : 0);
			if (L) {
				ai->r[rt] = ai_ld(ai, addr);
				ai->r[rt2] = ai_ld(ai, addr + 4);
			} else {
				ai_st(ai, addr, ai->r[rt]);
				ai_st(ai, addr + 4, ai->r[rt2]);
			}
			if (Wb)
				ai->r[rn] = ai->r[rn] + (U ? imm : -imm);
			ai->r[15] = nextpc | 1u;
			return;
		}
		/* load/store single (T2/T3): 0xf8xx */
		if ((hw & 0xFFF0) == 0xF890 || (hw & 0xFFF0) == 0xF8D0 ||
		    (hw & 0xFFF0) == 0xF810 || (hw & 0xFFF0) == 0xF850 ||
		    (hw & 0xFFF0) == 0xF800 || (hw & 0xFFF0) == 0xF840 ||
		    (hw & 0xFFF0) == 0xF8A0 || (hw & 0xFFF0) == 0xF8C0 ||
		    (hw & 0xFFF0) == 0xF820 || (hw & 0xFFF0) == 0xF860) {
			uint32_t size = 4, sgn = 0;
			uint32_t L = (hw >> 4) & 1;
			/* bits 5..4 of hw1 + the encoding nuance: use the
			 * standard table via (hw>>4)&1 and bits 6/5 */
			uint32_t tt = (hw >> 4) & 3;
			if (tt == 1)
				size = 1; /* B */
			if (tt == 2)
				size = 2; /* H */
			if ((hw & 0xF0) == 0xF0 || (hw & 0xF0) == 0xD0)
				sgn = 1; /* SB/SH */
			uint32_t P = (hw2 >> 10) & 1, U = (hw2 >> 9) & 1;
			uint32_t Wb = (hw2 >> 8) & 1;
			uint32_t off;
			if (P && !(hw2 & 0x800)) { /* T3: imm12 */
				off = hw2 & 0xfff;
			} else { /* T1/T2: Rn, Rm, shift */
				uint32_t sh = (hw2 >> 4) & 3;
				off = ai_shf(ai, ai->r[rm], sh,
					     (hw2 >> 6) & 0x1f, 0);
			}
			uint32_t addr = ai->r[rn] +
					(P ? (U ? off : -off) : 0);
			if (L) {
				uint32_t v;
				if (size == 4)
					v = ai_ld(ai, addr);
				else if (size == 1) {
					uint8_t *q = ai_mem(ai, addr, 1);
					if (!q) {
						ai->running = 0;
						return;
					}
					v = sgn ? (uint32_t)(int32_t)
							  (int8_t)*q
						: *q;
				} else {
					uint16_t h = ai_ldh(ai, addr);
					if (!ai->running)
						return;
					v = sgn ? (uint32_t)(int32_t)
						  (int16_t)h
						: h;
				}
				ai->r[rd] = v; /* pc keeps bit 0 */
			} else {
				uint32_t v = ai->r[rd];
				if (size == 4)
					ai_st(ai, addr, v);
				else if (size == 1) {
					uint8_t *q = ai_mem(ai, addr, 1);
					if (!q) {
						ai->running = 0;
						return;
					}
					*q = v & 0xff;
				} else {
					uint8_t *q = ai_mem(ai, addr, 2);
					if (!q) {
						ai->running = 0;
						return;
					}
					q[0] = v & 0xff;
					q[1] = (v >> 8) & 0xff;
				}
			}
			if (Wb && rn != 15)
				ai->r[rn] = P ? ai->r[rn] +
							(U ? off : -off)
					      : ai->r[rn] +
							(U ? off : -off);
			ai->r[15] = nextpc | 1u;
			return;
		}
		/* data processing (shifted register, T2): 0xea00-0xebff */
		if ((hw & 0xFE00) == 0xEA00) {
			uint32_t op = (hw >> 5) & 0xf;
			uint32_t S = (hw >> 4) & 1;
			int carry = (int)((ai->cpsr >> 29) & 1);
			uint32_t imm3 = (hw2 >> 12) & 7;
			uint32_t imm2 = (hw2 >> 6) & 3;
			uint32_t sh_t = (hw2 >> 4) & 3;
			uint32_t b = ai_shf(ai, ai->r[rm], sh_t,
					    (imm3 << 2) | imm2, &carry);
			uint32_t a = rn == 15 ? pc0 + 4 : ai->r[rn];
			uint32_t res = 0;
			switch (op) {
			case 0: res = a & b; break;      /* AND */
			case 1: res = a & ~b; break;     /* BIC */
			case 2: res = a | b; break;      /* ORR */
			case 3: res = a | ~b; break;     /* ORN */
			case 4: res = a ^ b; break;      /* EOR */
			case 8: res = a + b; break;      /* ADD */
			case 9: res = a + b + (uint32_t)carry; break; /* ADC */
			case 11: res = a - b - (1 - (uint32_t)carry); break; /* SBC */
			case 13: res = a - b; break;     /* SUB */
			case 14: res = a + ~b + 1; break; /* RSB */
			default:
				ai_thumb_undef(ai, pc0, hw, hw2);
				return;
			}
			if (S)
				ai_setnz(ai, res);
			ai->r[rd] = res;
			ai->r[15] = nextpc | 1u;
			return;
		}
		/* MOVW / MOVT (T2): hw1 = 11110 i 0 11 00 Rd */
		if ((hw & 0xFBF0) == 0xF240 || (hw & 0xFBF0) == 0xF2C0) {
			uint32_t rdt = (hw2 >> 8) & 0xf;
			uint32_t imm16 = (((hw >> 0) & 0xf) << 12) |
					 (hw2 & 0xfff);
			if ((hw & 0xFBF0) == 0xF240)
				ai->r[rdt] = imm16;
			else
				ai->r[rdt] = (imm16 << 16) |
					     (ai->r[rdt] & 0xffff);
			ai->r[15] = nextpc | 1u;
			return;
		}
		/* data processing (modified immediate, T2): hw1 =
		 * 11110xxx with hw2 bits 15..14 < 10 (the branches are
		 * handled above) */
		if ((hw & 0xF800) == 0xF000) {
			int carry = (int)((ai->cpsr >> 29) & 1);
			/* the imm12: i:imm3:imm8 rotate-expansion */
			uint32_t i = (hw >> 10) & 1;
			uint32_t imm3 = (hw2 >> 12) & 7;
			uint32_t imm8 = hw2 & 0xff;
			uint32_t imm12 = (i << 11) | (imm3 << 8) | imm8;
			uint32_t b;
			if ((imm12 >> 10) == 0) {
				uint32_t t = ((imm12 >> 8) & 3);
				b = ((imm12 & 0xff) | (t ? 0x100 : 0)) >>
				    (t ? (8 - t) : 0);
			} else {
				uint32_t rot = (imm12 >> 7) & 0x1f;
				uint32_t v = (imm12 & 0x7f) | 0x80;
				b = (v >> (rot & 31)) |
				    (v << ((32 - rot) & 31));
				if (rot)
					b = (v >> rot) | (v << ((32 - rot) & 31));
			}
			uint32_t op = ((hw >> 5) & 0xf);
			uint32_t S = (hw >> 4) & 1;
			uint32_t a = rn == 15 ? pc0 + 4 : ai->r[rn];
			uint32_t res = 0;
			switch (op) {
			case 0:                          /* AND / TST */
				res = a & b;
				if (rd == 15) {
					ai_setnz(ai, res);
					ai->r[15] = nextpc | 1u;
					return;
				}
				break;
			case 1: res = a & ~b; break;     /* BIC */
			case 2: res = a | b; break;      /* ORR */
			case 3: res = a | ~b; break;     /* ORN */
			case 4:                          /* EOR / TEQ */
				res = a ^ b;
				if (rd == 15) {
					ai_setnz(ai, res);
					ai->r[15] = nextpc | 1u;
					return;
				}
				break;
			case 8:                          /* ADD / CMN */
				res = a + b;
				if (rd == 15) {
					ai_setnz(ai, res);
					ai->r[15] = nextpc | 1u;
					return;
				}
				break;
			case 9: res = a + b + (uint32_t)carry; break; /* ADC */
			case 11: res = a - b - (1 - (uint32_t)carry); break; /* SBC */
			case 13:                         /* SUB / CMP */
				res = a - b;
				if (rd == 15) {
					ai_setnz(ai, res);
					ai->cpsr = (ai->cpsr & ~(1u << 29)) |
						   (a >= b ? 1u : 0u) << 29;
					ai->r[15] = nextpc | 1u;
					return;
				}
				break;
			case 14: res = a + ~b + 1; break; /* RSB */
			case 15: res = ~b; break;        /* MVN */
			default:
				ai_thumb_undef(ai, pc0, hw, hw2);
				return;
			}
			if (S)
				ai_setnz(ai, res);
			ai->r[rd] = res;
			ai->r[15] = nextpc | 1u;
			return;
		}
		ai_thumb_undef(ai, pc0, hw, hw2);
		return;
	}

	/* ---- 16-bit ---- */
	switch (hw >> 12) {
	case 0x0: case 0x1: { /* shifts and add/sub */
		if ((hw & 0x1800) == 0x0000) { /* LSL/LSR/ASR imm */
			uint32_t op = (hw >> 11) & 3;
			uint32_t rd = hw & 7, rm = (hw >> 3) & 7;
			uint32_t imm = (hw >> 6) & 0x1f;
			int carry = (int)((ai->cpsr >> 29) & 1);
			uint32_t res = ai_shf(ai, ai->r[rm], op,
					      imm ? imm : (op == 0 ? 0 : 32),
					      &carry);
			ai_setnzcv(ai, res, carry, 0);
			ai->r[rd] = res;
		} else { /* ADD/SUB reg or imm3 */
			uint32_t sub = (hw >> 9) & 1;
			uint32_t immf = (hw >> 10) & 1;
			uint32_t rd = hw & 7, rn = (hw >> 3) & 7;
			uint32_t b = immf ? ((hw >> 6) & 7) : ai->r[(hw >> 6) & 7];
			uint32_t a = ai->r[rn];
			uint32_t res = sub ? a - b : a + b;
			ai_setnz(ai, res);
			ai->cpsr = (ai->cpsr & ~(1u << 29)) |
				   ((sub ? a >= b : (a + b) < a) ? 1u : 0u)
					   << 29;
			ai->r[rd] = res;
		}
		break;
	}
	case 0x2: /* MOVS Rd, #imm8 */
		ai->r[(hw >> 8) & 7] = hw & 0xff;
		ai_setnz(ai, hw & 0xff);
		break;
	case 0x3: { /* CMP/add/sub imm8 */
		uint32_t op = (hw >> 11) & 3;
		uint32_t rd = (hw >> 8) & 7;
		uint32_t b = hw & 0xff;
		if (op == 1) { /* CMP */
			uint32_t a = ai->r[rd];
			uint32_t res = a - b;
			ai_setnz(ai, res);
			ai->cpsr = (ai->cpsr & ~(1u << 29)) |
				   (a >= b ? 1u : 0u) << 29;
		} else if (op == 2) { /* ADDS */
			uint32_t a = ai->r[rd];
			uint32_t res = a + b;
			ai_setnz(ai, res);
			ai->cpsr = (ai->cpsr & ~(1u << 29)) |
				   (res < a ? 1u : 0u) << 29;
			ai->r[rd] = res;
		} else if (op == 3) { /* SUBS */
			uint32_t a = ai->r[rd];
			uint32_t res = a - b;
			ai_setnz(ai, res);
			ai->cpsr = (ai->cpsr & ~(1u << 29)) |
				   (a >= b ? 1u : 0u) << 29;
			ai->r[rd] = res;
		}
		break;
	}
	case 0x4: { /* DP reg / special / bx / literal */
		/* DP reg is 0100 00xx only. The old mask tested just bit 15,
		 * which also claimed the high-register ADD/CMP/MOV space
		 * (0100 01xx) and LDR literal (0100 1xxx) -- those got
		 * decoded as low-register DP ops with the wrong operands. */
		if ((hw & 0xFC00) == 0x4000) { /* 0100 00xx: DP reg */
			uint32_t op = (hw >> 6) & 0xf;
			uint32_t rd = hw & 7, rm = (hw >> 3) & 7;
			int carry = (int)((ai->cpsr >> 29) & 1);
			uint32_t a = ai->r[rd], b = ai->r[rm];
			uint32_t res = 0;
			if (pc0 == 0x100fa11e)
			switch (op) {
			case 0: res = a & b; break;
			case 1: res = a ^ b; break;
			case 2: res = ai_shf(ai, a, 0, b, &carry); break;
			case 3: res = ai_shf(ai, a, 1, b, &carry); break;
			case 4: res = ai_shf(ai, a, 2, b, &carry); break;
			case 5: res = a + b + carry; break;
			case 6: res = a - b - (1 - carry); break;
			case 7: res = ai_shf(ai, a, 3, b, &carry); break;
			case 8: ai_setnz(ai, a & b); break;
			case 9: res = b - a; break;
			case 10: { /* CMP */
				uint32_t r = a - b;
				ai_setnz(ai, r);
				ai->cpsr = (ai->cpsr & ~(1u << 29)) |
					   (a >= b ? 1u : 0u) << 29;
				break;
			}
			case 11: { /* CMN */
				uint32_t r = a + b;
				ai_setnz(ai, r);
				ai->cpsr = (ai->cpsr & ~(1u << 29)) |
					   (r < a ? 1u : 0u) << 29;
				break;
			}
			case 12: res = a | b; break;
			case 13: res = a * b; break;
			case 14: res = a & ~b; break;
			case 15: res = ~b; break;
			}
			if (op != 8 && op != 10 && op != 11) {
				if (op <= 7 || op >= 12)
					ai_setnz(ai, res);
				ai->r[rd] = res;
			}
			break;
		}
		if ((hw & 0x8700) == 0x4700) { /* BX/BLX reg */
			uint32_t target = ai->r[(hw >> 3) & 0xf];
			if ((hw & 0x80) && !(hw & 0x40))
				ai->r[14] = nextpc | 1u; /* BLX: the
							  * return = Thumb */
			ai->r[15] = target; /* bit 0 = the state */
			return;
		}
		if (pc0 == 0x100fa11c)
		/* LDR literal lives at 0100 1xxx (0x4800..0x4fff). The old
		 * mask tested 0100 01xx -- the high-register ADD/CMP/MOV
		 * space -- so `add r0, pc` was decoded as an LDR and the
		 * actual LDR literal fell through unhandled. */
		if ((hw & 0xF800) == 0x4800) {
			/* ldr literal */
			uint32_t rd = (hw >> 8) & 7;
			uint32_t off = (hw & 0xff) * 4;
			uint32_t la = (pc0 + 4 + off) & ~3u;
			uint32_t lv = ai_ld(ai, la);
			ai->r[rd] = lv;
			break;
		}
		if ((hw & 0xFC00) == 0x4400) { /* ADD/CMP/MOV hi */
			uint32_t op = (hw >> 8) & 3;
			uint32_t rd = (hw & 7) | ((hw >> 4) & 8);
			uint32_t rm = ((hw >> 3) & 0xf);
			/* ADD hi with rm == pc reads current+4 with NO
			 * alignment (only ADR aligns down): masking here
			 * shifted GOT addresses by 2 and made them
			 * unaligned, which read garbage pointers. */
			uint32_t rmv = (rm == 15) ? (pc0 + 4) : ai->r[rm];
			if (pc0 >= 0x8ba7c && pc0 <= 0x8ba84)
			if (op == 0)
				ai->r[rd] = ai->r[rd] + rmv;
			else if (op == 1) { /* CMP */
				uint32_t a = ai->r[rd], b = ai->r[rm];
				uint32_t res = a - b;
				ai_setnz(ai, res);
				ai->cpsr = (ai->cpsr & ~(1u << 29)) |
					   (a >= b ? 1u : 0u) << 29;
			} else if (op == 2)
				ai->r[rd] = rmv;
			break;
		}
		if ((hw & 0xF800) == 0xB000) { /* SXTH/SXTB/UXTH/UXTB */
			uint32_t rd = hw & 7, rm = (hw >> 3) & 7;
			uint32_t op = (hw >> 6) & 3;
			uint32_t v = ai->r[rm] & 0xffff;
			switch (op) {
			case 0: ai->r[rd] = (uint32_t)(int32_t)(int16_t)v; break;
			case 1: ai->r[rd] = (uint32_t)(int32_t)(int8_t)v; break;
			case 2: ai->r[rd] = v; break;
			case 3: ai->r[rd] = v & 0xff; break;
			}
			break;
		}
		if ((hw & 0xFE00) == 0x5600) {
			/* LDRSB/LDRSH reg */
			uint32_t rd = hw & 7, rn = (hw >> 3) & 7;
			uint32_t rm = (hw >> 6) & 7;
			uint32_t addr = ai->r[rn] + ai->r[rm];
			uint8_t *q = ai_mem(ai, addr, 2);
			if (!q) {
				ai->running = 0;
				return;
			}
			ai->r[rd] = ((hw & 0x0200) && (hw & 0x0400))
					    ? (uint32_t)(int32_t)(int16_t)
						      (q[0] | (q[1] << 8))
				    : (uint32_t)(int32_t)(int8_t)q[0];
			break;
		}
		if ((hw & 0xE000) == 0x5000) { /* load/store reg-offset */
			uint32_t op = (hw >> 9) & 7;
			uint32_t rd = hw & 7, rn = (hw >> 3) & 7;
			uint32_t rm = (hw >> 6) & 7;
			uint32_t addr = ai->r[rn] + ai->r[rm];
			uint8_t *q;
			switch (op) {
			case 0: ai_st(ai, addr, ai->r[rd]); break;
			case 1: { /* STRH */
				q = ai_mem(ai, addr, 2);
				if (!q) { ai->running = 0; return; }
				q[0] = ai->r[rd] & 0xff;
				q[1] = (ai->r[rd] >> 8) & 0xff;
				break;
			}
			case 2: { /* STRB */
				q = ai_mem(ai, addr, 1);
				if (!q) { ai->running = 0; return; }
				*q = ai->r[rd] & 0xff;
				break;
			}
			case 3: { /* LDRSB */
				q = ai_mem(ai, addr, 1);
				if (!q) { ai->running = 0; return; }
				ai->r[rd] = (uint32_t)(int32_t)(int8_t)*q;
				break;
			}
			case 4: ai->r[rd] = ai_ld(ai, addr); break;
			case 5: { /* LDRH */
				uint16_t h = ai_ldh(ai, addr);
				if (!ai->running) return;
				ai->r[rd] = h;
				break;
			}
			case 6: { /* LDRB */
				q = ai_mem(ai, addr, 1);
				if (!q) { ai->running = 0; return; }
				ai->r[rd] = *q;
				break;
			}
			case 7: { /* LDRSH */
				uint16_t h = ai_ldh(ai, addr);
				if (!ai->running) return;
				ai->r[rd] = (uint32_t)(int32_t)(int16_t)h;
				break;
			}
			}
			break;
		}
		ai_thumb_undef(ai, pc0, hw, 0);
		return;
	}
	case 0x5: { /* load/store register-offset (the op = bits 11..9) */
		uint32_t op = (hw >> 9) & 7;
		uint32_t rd = hw & 7, rn = (hw >> 3) & 7;
		uint32_t rm = (hw >> 6) & 7;
		uint32_t addr = ai->r[rn] + ai->r[rm];
		uint8_t *q;
		switch (op) {
		case 0: ai_st(ai, addr, ai->r[rd]); break;
		case 1: { /* STRH */
			q = ai_mem(ai, addr, 2);
			if (!q) { ai->running = 0; return; }
			q[0] = ai->r[rd] & 0xff;
			q[1] = (ai->r[rd] >> 8) & 0xff;
			break;
		}
		case 2: { /* STRB */
			q = ai_mem(ai, addr, 1);
			if (!q) { ai->running = 0; return; }
			*q = ai->r[rd] & 0xff;
			break;
		}
		case 3: { /* LDRSB */
			q = ai_mem(ai, addr, 1);
			if (!q) { ai->running = 0; return; }
			ai->r[rd] = (uint32_t)(int32_t)(int8_t)*q;
			break;
		}
		case 4: ai->r[rd] = ai_ld(ai, addr); break;
		case 5: { /* LDRH */
			uint16_t h = ai_ldh(ai, addr);
			if (!ai->running) return;
			ai->r[rd] = h;
			break;
		}
		case 6: { /* LDRB */
			q = ai_mem(ai, addr, 1);
			if (!q) { ai->running = 0; return; }
			ai->r[rd] = *q;
			break;
		}
		case 7: { /* LDRSH */
			uint16_t h = ai_ldh(ai, addr);
			if (!ai->running) return;
			ai->r[rd] = (uint32_t)(int32_t)(int16_t)h;
			break;
		}
		}
		break;
	}
	case 0x6: case 0x7: { /* STR/LDR imm (word/byte) */
		uint32_t L = (hw >> 11) & 1;
		uint32_t B = (hw >> 12) & 1;
		uint32_t rd = hw & 7, rn = (hw >> 3) & 7;
		uint32_t imm = ((hw >> 6) & 0x1f) * (B ? 1 : 4);
		uint32_t addr = ai->r[rn] + imm;
		if (B) {
			uint8_t *q = ai_mem(ai, addr, 1);
			if (!q) { ai->running = 0; return; }
			if (L)
				ai->r[rd] = *q;
			else
				*q = ai->r[rd] & 0xff;
		} else {
			if (L)
				ai->r[rd] = ai_ld(ai, addr);
			else
				ai_st(ai, addr, ai->r[rd]);
		}
		break;
	}
	case 0x8: { /* STRH/LDRH imm */
		uint32_t L = (hw >> 11) & 1;
		uint32_t rd = hw & 7, rn = (hw >> 3) & 7;
		uint32_t imm = ((hw >> 6) & 0x1f) * 2;
		uint32_t addr = ai->r[rn] + imm;
		uint8_t *q = ai_mem(ai, addr, 2);
		if (!q) { ai->running = 0; return; }
		if (L)
			ai->r[rd] = q[0] | (q[1] << 8);
		else {
			q[0] = ai->r[rd] & 0xff;
			q[1] = (ai->r[rd] >> 8) & 0xff;
		}
		break;
	}
	case 0x9: { /* STR/LDR sp-relative */
		uint32_t L = (hw >> 11) & 1;
		uint32_t rd = (hw >> 8) & 7;
		uint32_t off = (hw & 0xff) * 4;
		uint32_t addr = ai->r[13] + off;
		if (L)
			ai->r[rd] = ai_ld(ai, addr);
		else
			ai_st(ai, addr, ai->r[rd]);
		break;
	}
	case 0xa: { /* ADR / ADD Rd, sp, imm */
		uint32_t rd = (hw >> 8) & 7;
		uint32_t off = (hw & 0xff) * 4;
		ai->r[rd] = ((hw & 0x800) ? ai->r[13] : pc0 + 4) + off;
		break;
	}
	case 0xb: { /* misc: extends, add/sub sp, cbz/cbnz, push/pop, it */
		if ((hw & 0xF800) == 0xB000) { /* SXTH/SXTB/UXTH/UXTB */
			uint32_t rd = hw & 7, rm = (hw >> 3) & 7;
			uint32_t op = (hw >> 6) & 3;
			uint32_t v = ai->r[rm] & 0xffff;
			switch (op) {
			case 0: ai->r[rd] = (uint32_t)(int32_t)(int16_t)v; break;
			case 1: ai->r[rd] = (uint32_t)(int32_t)(int8_t)v; break;
			case 2: ai->r[rd] = v; break;
			case 3: ai->r[rd] = v & 0xff; break;
			}
			break;
		}
		if ((hw & 0xFF00) == 0xB000) { /* ADD sp, imm7 */
			ai->r[13] += ((hw & 0x7f)) * 4;
			break;
		}
		if ((hw & 0xFF00) == 0xB080) { /* SUB sp, imm7 */
			ai->r[13] -= ((hw & 0x7f)) * 4;
			break;
		}
		if ((hw & 0xF500) == 0xB100) { /* CBZ */
			uint32_t rn = hw & 7;
			uint32_t i = (hw >> 9) & 1;
			uint32_t imm = ((i << 6) | ((hw >> 3) & 0x1f)) << 1;
			if (ai->r[rn] == 0) {
				ai->r[15] = ((pc0 + 4 + imm) & ~3u) | 1u;
				return;
			}
			break;
		}
		if ((hw & 0xF500) == 0xB900) { /* CBNZ */
			uint32_t rn = hw & 7;
			uint32_t i = (hw >> 9) & 1;
			uint32_t imm = ((i << 6) | ((hw >> 3) & 0x1f)) << 1;
			if (ai->r[rn] != 0) {
				ai->r[15] = ((pc0 + 4 + imm) & ~3u) | 1u;
				return;
			}
			break;
		}
		if ((hw & 0xFE00) == 0xB400) { /* PUSH */
			uint32_t list = hw & 0xff;
			if (hw & 0x100)
				list |= 1u << 14;
			int cnt = __builtin_popcount(list);
			uint32_t addr = ai->r[13] - cnt * 4;
			for (int i = 0; i < 16; i++) {
				if (!(list & (1u << i)))
					continue;
				ai_st(ai, addr, ai->r[i]);
				addr += 4;
			}
			ai->r[13] = ai->r[13] - cnt * 4;
			break;
		}
		if ((hw & 0xFE00) == 0xBC00) { /* POP */
			uint32_t list = hw & 0xff;
			if (hw & 0x100)
				list |= 1u << 15;
			int cnt = __builtin_popcount(list);
			uint32_t addr = ai->r[13];
			for (int i = 0; i < 16; i++) {
				if (!(list & (1u << i)))
					continue;
				uint32_t v = ai_ld(ai, addr);
				ai->r[i] = v; /* pc keeps bit 0 */
				addr += 4;
			}
			ai->r[13] = ai->r[13] + cnt * 4;
			if (!(list & 0x8000))
				ai->r[15] = nextpc | 1u;
			return;
		}
		if ((hw & 0xFF00) == 0xBF00) { /* IT / NOP / hints */
			if (hw == 0xBF00 || hw == 0xBF30 ||
			    hw == 0xBF20 || hw == 0xBF10) {
				break; /* nop and friends */
			}
			if (hw & 0x0F00) {
				/* ITxxx: firstcond = bits 7..4 */
				ai->it_cond = (hw >> 4) & 0xf;
				ai->it_mask = hw & 0xf;
				break;
			}
			ai_thumb_undef(ai, pc0, hw, 0);
			return;
		}
		ai_thumb_undef(ai, pc0, hw, 0);
		return;
	}
	case 0xc: { /* LDMIA/STMIA reg */
		uint32_t rn = (hw >> 8) & 7;
		uint32_t list = hw & 0xff;
		int cnt = __builtin_popcount(list);
		uint32_t addr = ai->r[rn];
		if (hw & 0x800) { /* LDMIA */
			for (int i = 0; i < 8; i++) {
				if (!(list & (1u << i)))
					continue;
				ai->r[i] = ai_ld(ai, addr);
				addr += 4;
			}
			if (!(list & (1u << rn)))
				ai->r[rn] += cnt * 4;
		} else { /* STMIA */
			for (int i = 0; i < 8; i++) {
				if (!(list & (1u << i)))
					continue;
				ai_st(ai, addr, ai->r[i]);
				addr += 4;
			}
			ai->r[rn] += cnt * 4;
		}
		break;
	}
	case 0xd: { /* B<cc> */
		if ((hw & 0x0F00) == 0x0F00) {
			ai_thumb_undef(ai, pc0, hw, 0); /* SVC */
			return;
		}
		uint32_t c = (hw >> 8) & 0xf;
		int32_t off = hw & 0xff;
		if (off & 0x80)
			off -= 0x100;
		if (ai_cond(ai, c)) {
			ai->r[15] = (pc0 + off * 2) | 1u;
			return;
		}
		break;
	}
	case 0xe: { /* B (unconditional, ±2KB) */
		if ((hw & 0x0800) == 0) {
			int32_t off = hw & 0x7ff;
			if (off & 0x400)
				off -= 0x800;
			ai->r[15] = (pc0 + off * 2) | 1u;
			return;
		}
		ai_thumb_undef(ai, pc0, hw, 0);
		return;
	}
	case 0xf: /* 32-bit handled earlier */
	default:
		ai_thumb_undef(ai, pc0, hw, 0);
		return;
	}
	ai->r[15] = nextpc | 1u;
}

static int g_trace = -1;
static long g_steps;

static int g_pctrace = -1;

static void ai_step(arm_interp_t *ai) {
	uint32_t pc = ai->r[15];
	if (pc & 1) {
		ai->r[15] = pc & ~1u;
		ai_step_thumb(ai);
		return;
	}
	uint32_t w = ai_ld(ai, pc);
	if (!ai->running)
		return;
	if (!g_watch_init) {
		g_watch_init = 1;
		const char *e = getenv("AI_WATCH_PC");
		if (e)
			g_watch_pc = (uint32_t)strtoul(e, NULL, 16);
	}
	if (g_watch_pc && pc == g_watch_pc) {
		fprintf(stderr,
			"WATCH pc=%08x: r0=%08x r1=%08x r2=%08x r3=%08x "
			"r4=%08x r5=%08x r7=%08x r9=%08x sp=%08x\n",
			pc, ai->r[0], ai->r[1], ai->r[2], ai->r[3], ai->r[4],
			ai->r[5], ai->r[7], ai->r[9], ai->r[13]);
		for (int k = 0; k < 16; k++) {
			uint32_t v = 0;
			arm_interp_read(ai, ai->r[4] + (uint32_t)k * 4, &v, 4);
			fprintf(stderr, "  [r4+%02x] = %08x\n", k * 4, v);
		}
	}
	if (g_pctrace < 0)
		g_pctrace = getenv("ARMINT_PCTRACE") ? 1 : 0;
	if (g_pctrace)
		fprintf(stderr, "P:%08x\n", pc);
	g_ring_pc[g_ring_i] = pc;
	g_ring_w[g_ring_i] = w;
	g_ring_i = (g_ring_i + 1) % AI_RING;
	if (g_trace < 0)
		g_trace = getenv("ARMINT_TRACE") ? 1 : 0;
	if (g_trace && g_steps++ < 200)
		fprintf(stderr, "pc=%08x w=%08x op=%02x r0=%08x r1=%08x r2=%08x sp=%08x\n",
			pc, w, (w >> 20) & 0xff, ai->r[0], ai->r[1], ai->r[2],
			ai->r[13]);
	if (!ai->running)
		return;
	uint32_t cond = (w >> 28) & 0xf;
	if (cond != 0xf && !ai_cond(ai, cond)) {
		ai->r[15] = pc + 4;
		return;
	}
	uint32_t op = (w >> 20) & 0xff; /* bits 27..20 */
	uint32_t rn = (w >> 16) & 0xf, rd = (w >> 12) & 0xf;
	uint32_t rm = w & 0xf, rs = (w >> 8) & 0xf;
	uint32_t S = (w >> 20) & 1;
	int carry = (int)((ai->cpsr >> 29) & 1);
	uint32_t next = pc + 4;

	/* ---- B / BL (immediate) ------------------------------------- */
	if ((op & 0xE0) == 0xA0) {
		if (g_trace) fprintf(stderr, "   class: B/BL\n");
		uint32_t L = (op >> 4) & 1; /* the L bit is w bit 24 */
		int32_t imm = w & 0x00ffffff;
		if (imm & 0x800000)
			imm -= 0x1000000;
		if (L)
			ai->r[14] = pc + 4;
		ai->r[15] = pc + 8 + imm * 4;
		return;
	}
	/* ---- LDM / STM ----------------------------------------------- */
	if ((op & 0xE0) == 0x80) {
		if (g_trace) fprintf(stderr, "   class: LDM\n");
		uint32_t U = (w >> 23) & 1, Wb = (w >> 21) & 1;
		uint32_t L = (w >> 20) & 1;
		uint32_t list = w & 0xffff;
		uint32_t addr = ai->r[rn];
		uint32_t wb_base = ai->r[rn];
		if (!U) { /* decrement before */
			int cnt = __builtin_popcount(list);
			addr -= cnt * 4;
			wb_base = addr;
		}
		for (int i = 0; i < 16; i++) {
			if (!(list & (1u << i)))
				continue;
			if (L)
				ai->r[i] = ai_ld(ai, addr);
			else
				ai_st(ai, addr, ai->r[i]);
			addr += 4;
		}
		if (Wb && rn != 15)
			ai->r[rn] = U ? ai->r[rn] + __builtin_popcount(list) * 4
				      : wb_base;
		/* a pc in the list (pop {.., pc}) wins over the fallthrough */
		if (!(list & 0x8000))
			ai->r[15] = next;
		return;
	}
	/* ---- the 01 space: load/store (immediate + register offset) and
	 * the media family. The split is bit 25: 0 = immediate offset
	 * (the 010 space), 1 = register offset (the 011 space); bit 4
	 * picks the media family only inside the 011 space. ---- */
	if ((op & 0xC0) == 0x40) {
		if (g_trace) fprintf(stderr, "   class: 011\n");
		if (!(op & 0x20)) {
			/* the 010 space: load/store immediate (word/byte);
			 * imm12 occupies bits 11..0 (its bit 4 is data) */
			uint32_t P = (w >> 24) & 1, U = (w >> 23) & 1;
			uint32_t Wb = (w >> 21) & 1, L = (w >> 20) & 1;
			uint32_t B = (w >> 22) & 1;
			uint32_t off = w & 0xfff;
			uint32_t rnv = ai->r[rn];
			if (rn == 15)
				rnv += 8;
			uint32_t addr = P ? rnv + (U ? off : -off) : rnv;
			if (L) {
				if (B) {
					uint8_t *q = ai_mem(ai, addr, 1);
					if (!q) { ai->running = 0; return; }
					ai->r[rd] = *q;
				} else {
					ai->r[rd] = ai_ld(ai, addr);
				}
			} else {
				if (B) {
					uint8_t *q = ai_mem(ai, addr, 1);
					if (!q) { ai->running = 0; return; }
					*q = ai->r[rd] & 0xff;
				} else {
					ai_st(ai, addr, ai->r[rd]);
				}
			}
			if (Wb && rn != 15)
				ai->r[rn] = P ? addr
					      : rnv + (U ? off : -off);
			/* a pc load carries the target (the PLT jump) */
			if (rd != 15)
				ai->r[15] = next;
			return;
		}
		if (!(w & 0x10)) { /* the 011 space: register offset */
			uint32_t P = (w >> 24) & 1, U = (w >> 23) & 1;
			uint32_t Wb = (w >> 21) & 1, L = (w >> 20) & 1;
			uint32_t B = (w >> 22) & 1;
			uint32_t shift_t = (w >> 5) & 3, shift_n = (w >> 7) & 0x1f;
			uint32_t off = ai_shf(ai, ai->r[rm], shift_t, shift_n,
					      &carry);
			uint32_t rnv = ai->r[rn];
			if (rn == 15)
				rnv += 8;
			uint32_t addr = P ? rnv + (U ? off : -off) : rnv;
			if (L) {
				if (B) {
					uint8_t *q = ai_mem(ai, addr, 1);
					if (!q) { ai->running = 0; return; }
					ai->r[rd] = *q;
				} else {
					ai->r[rd] = ai_ld(ai, addr);
				}
			} else {
				if (B) {
					uint8_t *q = ai_mem(ai, addr, 1);
					if (!q) { ai->running = 0; return; }
					*q = ai->r[rd] & 0xff;
				} else {
					ai_st(ai, addr, ai->r[rd]);
				}
			}
			if (Wb && rn != 15)
				ai->r[rn] = P ? addr
					      : rnv + (U ? off : -off);
			ai->r[15] = next;
			return;
		}
		/* the media family (bit4 = 1) */
		uint32_t sub = op & 0x3f;
		if (sub == 0x3a && !(op & 0x10)) { /* SSAT */
			uint32_t sat = ((w >> 16) & 0x1f) + 1;
			uint32_t shift_t = (w >> 5) & 3, shift_n = (w >> 7) & 0x1f;
			uint32_t v = ai_shf(ai, ai->r[rm], shift_t, shift_n,
					    &carry);
			int64_t ext = (int64_t)(int32_t)v;
			int64_t lo = -((int64_t)1 << (sat - 1));
			int64_t hi = ((int64_t)1 << (sat - 1)) - 1;
			int32_t res;
			int satd = 0;
			if (ext > hi) { res = (int32_t)hi; satd = 1; }
			else if (ext < lo) { res = (int32_t)lo; satd = 1; }
			else res = (int32_t)ext;
			ai->r[rd] = (uint32_t)res;
			if (satd)
				ai->cpsr |= (1u << 27);
			ai->r[15] = next;
			return;
		}
		if (sub == 0x3a && (op & 0x10)) { /* SBFX */
			uint32_t lsb = ((w >> 6) & 0x1f) | ((w >> 7) & 0x20);
			uint32_t width = ((w >> 16) & 0x1f) + 1;
			uint32_t v = ai->r[rm] >> lsb;
			uint32_t sbits = 32 - width;
			ai->r[rd] = (uint32_t)(((int32_t)(v << sbits)) >> sbits);
			ai->r[15] = next;
			return;
		}
		if (sub == 0x3e) { /* UBFX */
			uint32_t lsb = ((w >> 6) & 0x1f) | ((w >> 7) & 0x20);
			uint32_t width = ((w >> 16) & 0x1f) + 1;
			uint32_t v = ai->r[rm] >> lsb;
			uint32_t mask = width == 32 ? 0xffffffffu
						    : ((1u << width) - 1);
			ai->r[rd] = v & mask;
			ai->r[15] = next;
			return;
		}
		if (sub == 0x3c) { /* BFC / BFI */
			uint32_t msb = rd;
			uint32_t lsb = ((w >> 6) & 0x1f) | ((w >> 7) & 0x20);
			uint32_t width = msb - lsb + 1;
			uint32_t mask = width == 32 ? 0xffffffffu
						    : ((1u << width) - 1) << lsb;
			if (rn == 0)
				ai->r[rd] &= ~mask; /* BFC */
			else
				ai->r[rd] = (ai->r[rd] & ~mask) |
					    ((ai->r[rn] << lsb) & mask);
			ai->r[15] = next;
			return;
		}
		if (sub == 0x2c || sub == 0x2d || sub == 0x2e || sub == 0x2f ||
		    sub == 0x6c || sub == 0x6d || sub == 0x6e || sub == 0x6f) {
			/* the extend family: UXTB/UXTH/UXTB16/UXTAB/UXTAH/
			 * UXTAB16 */
			uint32_t rot = ((w >> 10) & 3) * 8;
			uint32_t v = rot == 0 ? ai->r[rm]
					      : ai_shf(ai, ai->r[rm], 3, rot,
						       &carry);
			uint32_t rn2 = (w >> 16) & 0xf;
			uint32_t mask = (op & 0x01)
					    ? 0xffff
					    : (((w >> 5) & 3) == 1
						   ? 0x00ff00ff
						   : ((op & 0x02) ? 0xff
								  : 0x00ff00ff));
			v &= mask;
			if (rn2 == 0xf)
				ai->r[rd] = v;
			else
				ai->r[rd] = ai->r[rn2] + v;
			ai->r[15] = next;
			return;
		}
		ai_undef_op(ai, w);
		return;
	}
	/* ---- the multiply / halfword-transfer space (bits 27..25 = 000,
	 * register operand, bit 7 set) ----
	 * The plain DP register forms with an odd immediate shift amount
	 * also set bit 7 (it is imm5[0]), so the sub-classes are pinned by
	 * bit 4 and the opcode bits:
	 *   classic multiplies    bits 7:4 = 1001, bit 24 = 0
	 *   halfword multiplies   bit 24 = 1, bit 4 = 0,
	 *                         bits 23..20 = 0000 (SMLAxy) / 0110 (SMULxy)
	 *   halfword load/store   bit 24 = 1, bits 7:4 = 1SH1 (never on the
	 *                         executed path; kept for completeness)
	 * everything else falls through to the DP space below. */
	if ((op & 0xC0) == 0x00 && !(w & 0x02000000) && (w & 0x80)) {
		int halfmul = !(w & 0x10) && (op & 0x18) == 0x10 &&
			      ((op & 0x0f) == 0x0 || (op & 0x0f) == 0x6);
		int classic = (w & 0x10) && !(w & 0x60) && !(op & 0x10);
		int hword = (w & 0x10) && (w & 0x60) && (op & 0x10);
		if (halfmul || classic || hword) {
			if (g_trace)
				fprintf(stderr, "   class: media-misc\n");
			if (hword) {
				/* STRH/LDRH/LDRSB/LDRSH: L = bit 20,
				 * SH = bits 6..5, immediate offset when
				 * bit 22 = 1 */
				uint32_t SH = (w >> 5) & 3;
				uint32_t P = (w >> 24) & 1;
				uint32_t U = (w >> 23) & 1, Wb = (w >> 21) & 1;
				uint32_t L = (w >> 20) & 1;
				uint32_t off = (w & 0x00400000) ?
					((w & 0xf) | ((w >> 4) & 0xf0)) :
					ai->r[rm];
				uint32_t addr = ai->r[rn] + (U ? off : -off);
				uint8_t *p;
				if (!L) {
					p = ai_mem(ai, addr, 2);
					if (!p) { ai->running = 0; return; }
					p[0] = ai->r[rd] & 0xff;
					p[1] = (ai->r[rd] >> 8) & 0xff;
				} else if (SH == 2) {
					p = ai_mem(ai, addr, 1);
					if (!p) { ai->running = 0; return; }
					ai->r[rd] =
						(uint32_t)(int32_t)(int8_t)*p;
				} else {
					p = ai_mem(ai, addr, 2);
					if (!p) { ai->running = 0; return; }
					uint32_t v = p[0] | (p[1] << 8);
					ai->r[rd] = (SH == 3) ?
						(uint32_t)(int32_t)(int16_t)v :
						v;
				}
				if (P && Wb && rn != 15)
					ai->r[rn] = addr;
				ai->r[15] = next;
				return;
			}
			if (halfmul) {
				/* the halfword multiplies (SMLAxy / SMULxy
				 * on this path): Rd = bits 19..16,
				 * Ra = bits 15..12, Rm = bits 11..8,
				 * Rn = bits 3..0; x = bit 5 (Rn's half),
				 * y = bit 6 (Rm's half) */
				uint32_t subf = (w >> 21) & 7;
				uint32_t xh = (w >> 5) & 1, yh = (w >> 6) & 1;
				int16_t av = (int16_t)(xh ?
					(ai->r[rm] >> 16) :
					(ai->r[rm] & 0xffff));
				int16_t bv = (int16_t)(yh ?
					(ai->r[rs] >> 16) :
					(ai->r[rs] & 0xffff));
				int32_t prod = (int32_t)av * (int32_t)bv;
				if (subf == 0) { /* SMLAxy: Rd = Ra + prod */
					int64_t sum = (int64_t)prod +
						(int64_t)(int32_t)ai->r[rd];
					ai->r[rn] = (uint32_t)sum;
					if (sum > 0x7fffffffLL ||
					    sum < -2147483648LL)
						ai->cpsr |= (1u << 27);
				} else { /* subf == 3: SMULxy: Rd = prod */
					ai->r[rn] = (uint32_t)prod;
				}
				ai->r[15] = next;
				return;
			}
			/* the classic multiplies (bits 7:4 = 1001, bit 24 = 0):
			 * Rd = bits 19..16, the MLA/MLS accumulate operand
			 * Ra = bits 15..12, Rm = bits 3..0, Rs = bits 11..8 */
			{
				uint32_t subf = (w >> 21) & 7;
				uint32_t a = ai->r[rm], b = ai->r[rs];
				if (subf == 0) { /* MUL */
					ai->r[rn] = a * b;
					if (S)
						ai_setnz(ai, ai->r[rn]);
				} else if (subf == 1) { /* MLA */
					ai->r[rn] = ai->r[rd] + a * b;
					if (S)
						ai_setnz(ai, ai->r[rn]);
				} else if (subf == 3) { /* MLS */
					ai->r[rn] = ai->r[rd] - a * b;
				} else { /* the 64-bit: RdLo = bits 15..12,
					  * RdHi = bits 19..16 */
					uint64_t res;
					if (subf & 2) { /* signed */
						res = (uint64_t)(int64_t)(int32_t)a *
						      (uint64_t)(int64_t)(int32_t)b;
					} else {
						res = (uint64_t)a *
						      (uint64_t)b;
					}
					if (subf & 1) /* accumulate */
						res += ((uint64_t)ai->r[rn] << 32) |
						       ai->r[rd];
					ai->r[rd] = (uint32_t)res;
					ai->r[rn] = (uint32_t)(res >> 32);
					if (S)
						ai_setnz(ai, (uint32_t)(res >> 32));
				}
				ai->r[15] = next;
				return;
			}
		}
	}
	/* ---- the DP space (bits 27..26 = 00) -------------------------- */
	if ((op & 0xC0) == 0x00) {
		if (g_trace) fprintf(stderr, "   class: DP\n");
		/* MOVW / MOVT (op bytes 0x30 / 0x34): the 16-bit immediate
		 * is imm4:imm12; the generic DP switch would decode these
		 * as TST/CMP and corrupt the state. */
		if (op == 0x30 || op == 0x34) {
			uint32_t imm16 = ((w >> 4) & 0xf000) | (w & 0xfff);
			uint32_t rdt = (w >> 12) & 0xf;
			if (op == 0x30)
				ai->r[rdt] = imm16;
			else
				ai->r[rdt] = (imm16 << 16) |
					     (ai->r[rdt] & 0xffff);
			ai->r[15] = next;
			return;
		}
		/* BX/BLX (register): the target's bit 0 carries the
		 * Thumb state -- keep it */
		if ((w & 0x0FFFFFF0) == 0x012FFF10 ||
		    (w & 0x0FFFFFF0) == 0x012FFF30) {
			uint32_t target = ai->r[rm];
			if ((w >> 5) & 1)
				ai->r[14] = pc + 4;
			ai->r[15] = target;
			return;
		}
		/* CLZ */
		if ((w & 0x0F0000F0) == 0x01600010) {
			uint32_t v = ai->r[rm];
			uint32_t n = 32;
			while (n > 0 && !((v >> (n - 1)) & 1))
				n--;
			ai->r[rd] = 32 - n;
			ai->r[15] = next;
			return;
		}
		/* SWP */
		if ((w & 0x0FB00FF0) == 0x01000090) {
			uint32_t v = ai_ld(ai, ai->r[rn]);
			ai_st(ai, ai->r[rn], ai->r[rm]);
			ai->r[rd] = v;
			ai->r[15] = next;
			return;
		}
		uint32_t opc = (op >> 1) & 0x0f; /* bits 24..21 */
		uint32_t is_imm = (w >> 25) & 1;
		uint32_t a = 0, b = 0;
		int sh_carry = carry;
		if (opc == 13 || opc == 15 || (opc >= 8 && opc <= 11 &&
					       is_imm && rn == 0)) {
			a = 0;
		} else {
			a = ai->r[rn];
		}
		uint32_t shift_t = 0, amt = 0;
		if (is_imm) {
			b = ai_ror_imm(ai, w & 0xfff, &sh_carry);
		} else {
			shift_t = (w >> 5) & 3;
			if ((w >> 4) & 1)
				amt = ai->r[rs] & 0xff;
			else
				amt = (w >> 7) & 0x1f;
			b = ai_shf(ai, ai->r[rm], shift_t, amt, &sh_carry);
		}
		if (g_trace)
			fprintf(stderr, "   decode: opc=%u rd=%u rn=%u rm=%u rs=%u is_imm=%u shift_t=%u amt=%u a=%08x b=%08x\n",
				opc, rd, rn, rm, rs, is_imm, shift_t, amt, a, b);
		/* TST/TEQ/CMP/CMN always read Rn and never write Rd. */
		if (opc >= 8 && opc <= 11)
			a = ai->r[rn];
		if (rn == 15)
			a += 8; /* the ARM pipeline read for Rn==pc */
		uint32_t res = 0;
		int setflags = S;
		switch (opc) {
		case 0: res = a & b; if (setflags) { ai_setnz(ai, res);
			ai->cpsr = (ai->cpsr & ~(1u << 29)) |
				   (uint32_t)(sh_carry ? 1u : 0u) << 29; }
			ai->r[rd] = res; break;
		case 1: res = a ^ b; if (setflags) { ai_setnz(ai, res);
			ai->cpsr = (ai->cpsr & ~(1u << 29)) |
				   (uint32_t)(sh_carry ? 1u : 0u) << 29; }
			ai->r[rd] = res; break;
		case 2: res = a - b;
			if (setflags) { ai_setnz(ai, res);
				ai->cpsr = (ai->cpsr & ~(3u << 29)) |
					   ((a >= b) ? 1u : 0u) << 29 |
					   ((((a ^ b) & (a ^ res)) &
					     0x80000000u) ? 2u : 0u) << 29; }
			ai->r[rd] = res; break;
		case 3: res = b - a;
			if (setflags) { ai_setnz(ai, res);
				ai->cpsr = (ai->cpsr & ~(3u << 29)) |
					   ((b >= a) ? 1u : 0u) << 29 |
					   ((((b ^ a) & (b ^ res)) &
					     0x80000000u) ? 2u : 0u) << 29; }
			ai->r[rd] = res; break;
		case 4: res = a + b;
			if (setflags) { ai_setnz(ai, res);
				ai->cpsr = (ai->cpsr & ~(3u << 29)) |
					   ((res < a) ? 1u : 0u) << 29 |
					   (((~(a ^ b) & (a ^ res)) &
					     0x80000000u) ? 2u : 0u) << 29; }
			ai->r[rd] = res; break;
		case 5: res = a + b + (uint32_t)carry;
			if (setflags) { ai_setnz(ai, res);
				ai->cpsr = (ai->cpsr & ~(3u << 29)) |
					   ((res < a) ? 1u : 0u) << 29 |
					   (((~(a ^ b) & (a ^ res)) &
					     0x80000000u) ? 2u : 0u) << 29; }
			ai->r[rd] = res; break;
		case 6: { uint32_t sub = b + (uint32_t)(1 - carry);
			res = a - sub;
			if (setflags) { ai_setnz(ai, res);
				ai->cpsr = (ai->cpsr & ~(3u << 29)) |
					   ((a >= sub) ? 1u : 0u) << 29 |
					   ((((a ^ b) & (a ^ res)) &
					     0x80000000u) ? 2u : 0u) << 29; }
			ai->r[rd] = res; break; }
		case 7: { uint32_t sub = a + (uint32_t)(1 - carry);
			res = b - sub;
			ai->r[rd] = res; break; }
		case 8: res = a & b; ai_setnz(ai, res);
			ai->cpsr = (ai->cpsr & ~(1u << 29)) |
				   (uint32_t)(sh_carry ? 1u : 0u) << 29;
			break;
		case 9: res = a ^ b; ai_setnz(ai, res); break;
		case 10: res = a - b; ai_setnz(ai, res);
			ai->cpsr = (ai->cpsr & ~(3u << 29)) |
				   ((a >= b) ? 1u : 0u) << 29 |
				   ((((a ^ b) & (a ^ res)) & 0x80000000u)
					    ? 2u : 0u) << 29;
			break;
		case 11: res = a + b; ai_setnz(ai, res);
			ai->cpsr = (ai->cpsr & ~(3u << 29)) |
				   ((res < a) ? 1u : 0u) << 29 |
				   (((~(a ^ b) & (a ^ res)) & 0x80000000u)
					    ? 2u : 0u) << 29;
			break;
		case 12: res = a | b; if (setflags) ai_setnz(ai, res);
			ai->r[rd] = res; break;
		case 13: res = b; if (setflags) { ai_setnz(ai, res);
			if (!is_imm) {
				ai->cpsr = (ai->cpsr & ~(1u << 29)) |
					   (uint32_t)(sh_carry ? 1u : 0u) << 29;
			} }
			ai->r[rd] = res; break;
		case 14: res = a & ~b; if (setflags) ai_setnz(ai, res);
			ai->r[rd] = res; break;
		case 15: res = ~b; if (setflags) ai_setnz(ai, res);
			ai->r[rd] = res; break;
		}
		ai->r[15] = next;
		return;
	}
	/* ---- the NEON / VFP space ------------------------------------- */
	/* the VFP transfers: VLDR/VSTR (single d/s reg) and the
	 * VPUSH/VPOP (VLDM/VSTM) forms the callee-save prologues use */
	if ((op & 0xE0) == 0xC0 && ((w & 0x0F00) == 0x0A00 ||
				    (w & 0x0F00) == 0x0B00)) {
		uint32_t P = (w >> 24) & 1, U = (w >> 23) & 1;
		uint32_t D = (w >> 22) & 1, Wb = (w >> 21) & 1, L = (w >> 20) & 1;
		uint32_t dbl = (w & 0x0F00) == 0x0B00;
		uint32_t vfirst = dbl ? (((D << 4) | rd) & 31)
				      : (((rd << 1) | D) & 31);
		uint32_t rnv = ai->r[rn];
		uint32_t size = dbl ? 8 : 4;
		if (P && Wb && !L && rn == 13) {
			/* vpush: count regs, pre-decrement */
			uint32_t count = (w & 0xff) / (dbl ? 2 : 1);
			rnv -= count * size;
			ai->r[13] = rnv;
			for (uint32_t k = 0; k < count; k++) {
				uint8_t *p = ai_mem(ai, rnv + k * size, size);
				if (!p) { ai->running = 0; return; }
				memcpy(p, (uint8_t *)&ai->d[(vfirst + k) & 31],
				       size);
			}
			ai->r[15] = next;
			return;
		}
		if (!P && Wb && L && rn == 13) {
			/* vpop: count regs, increment after */
			uint32_t count = (w & 0xff) / (dbl ? 2 : 1);
			for (uint32_t k = 0; k < count; k++) {
				uint8_t *p = ai_mem(ai, rnv + k * size, size);
				if (!p) { ai->running = 0; return; }
				memcpy((uint8_t *)&ai->d[(vfirst + k) & 31], p,
				       size);
			}
			ai->r[13] = rnv + count * size;
			ai->r[15] = next;
			return;
		}
		if (P && !Wb) {
			/* vldr / vstr: Rn ± imm8*4 */
			uint32_t off = (w & 0xff) * 4;
			uint32_t addr = rnv + (U ? off : -off);
			uint8_t *p = ai_mem(ai, addr, size);
			if (!p) { ai->running = 0; return; }
			if (L)
				memcpy((uint8_t *)&ai->d[vfirst & 31], p, size);
			else
				memcpy(p, (uint8_t *)&ai->d[vfirst & 31], size);
			ai->r[15] = next;
			return;
		}
		ai_undef_op(ai, w);
		return;
	}
	/* VLD1/VST1 (multiple) */
	if ((w & 0xFF000000) == 0xF4000000 || (w & 0xFF000000) == 0xF4200000) {
		uint32_t L = (w >> 20) & 1;
		uint32_t rd_v = ((w >> 18) & 0x10) | ((w >> 12) & 0xf);
		uint32_t type = (w >> 8) & 0xf;
		uint32_t nregs = 1;
		switch (type) {
		case 0x2: nregs = 4; break;
		case 0x4: nregs = 2; break;
		case 0x8: nregs = 3; break;
		case 0x0: nregs = 4; break;
		default: nregs = 1; break;
		}
		uint32_t addr = ai->r[rn];
		for (uint32_t k = 0; k < nregs; k++) {
			uint8_t *dr = ai_dreg(ai, rd_v + k);
			uint8_t *p = ai_mem(ai, addr, 8);
			if (!p) { ai->running = 0; return; }
			if (L)
				memcpy(dr, p, 8);
			else
				memcpy(p, dr, 8);
			addr += 8;
		}
		if (w & 0x01000000) {
			uint32_t rm2 = w & 0xf;
			if (rm2 == 0xf)
				ai->r[rn] += nregs * 8;
			else
				ai->r[rn] += (w & 0x20) ? ai->r[rm2]
							: nregs * 8;
		}
		ai->r[15] = next;
		return;
	}
	/* VLDR/VSTR (single) */
	if ((w & 0x0F000000) == 0x0C000000 && (w & 0x02000000) == 0) {
		uint32_t L = (w >> 20) & 1;
		uint32_t Vd = ((w >> 22) & 0x10) | ((w >> 12) & 0xf);
		uint32_t U = (w >> 23) & 1;
		uint32_t imm8 = w & 0xff;
		uint32_t addr = ai->r[rn] + (U ? imm8 * 4 : -imm8 * 4);
		if (L) {
			uint8_t *p = ai_mem(ai, addr, 4);
			if (!p) { ai->running = 0; return; }
			uint32_t v = p[0] | (p[1] << 8) | (p[2] << 16) |
				     (p[3] << 24);
			memcpy(&ai->d[Vd & 31], &v, 4);
		} else {
			uint32_t v;
			memcpy(&v, &ai->d[Vd & 31], 4);
			ai_st(ai, addr, v);
		}
		ai->r[15] = next;
		return;
	}
	/* VMOV 2-core<->d, VMOV core<->scalar, VDUP */
	if ((w & 0xFE000000) == 0xEC000000 ||
	    (w & 0xFE000000) == 0xEE000000) {
		uint32_t L = (w >> 20) & 1;
		uint32_t Vd = ((w >> 18) & 0x10) | ((w >> 12) & 0xf);
		/* VMOV 2-core <-> d (bits 7..4 = 0011 with opc 0) */
		if ((w & 0x0F10) == 0x0010 && ((w >> 8) & 0xf) == 0x0 &&
		    (w & 0x60) == 0x40 && (w & 0x100) == 0) {
			uint32_t rt = rd, rt2 = rn;
			if (L) {
				ai->r[rt] = (uint32_t)(ai->d[Vd & 31] &
						       0xffffffffu);
				ai->r[rt2] = (uint32_t)(ai->d[Vd & 31] >> 32);
			} else {
				ai->d[Vd & 31] = (uint64_t)ai->r[rt] |
						 ((uint64_t)ai->r[rt2] << 32);
			}
			ai->r[15] = next;
			return;
		}
		/* VMOV core<->scalar byte/word (opc1/2 select the lane) */
		if ((w & 0x0F000000) == 0x0E000000) {
			uint32_t rt = rd;
			uint32_t opc1 = (w >> 21) & 7, opc2 = (w >> 5) & 3;
			uint32_t off = ((opc1 & 1) << 2) | (opc2 & 3);
			uint32_t isbyte = (w >> 16) & 1;
			if (isbyte) {
				if (L)
					ai->r[rt] =
						ai_dreg(ai, Vd & 31)[off];
				else
					ai_dreg(ai, Vd & 31)[off] =
						ai->r[rt] & 0xff;
			} else {
				uint32_t word;
				memcpy(&word, ai_dreg(ai, Vd & 31), 4);
				if (L)
					ai->r[rt] = word;
				else
					memcpy(ai_dreg(ai, Vd & 31), &ai->r[rt],
					       4);
			}
			ai->r[15] = next;
			return;
		}
		ai_undef_op(ai, w);
		return;
	}
	if ((w & 0xFE000000) == 0xEF000000) {
		/* VMOV immediate / VDUP (the A2 forms) */
		uint32_t cmode = (w >> 8) & 0xf;
		uint32_t Vd = ((w >> 18) & 0x10) | ((w >> 12) & 0xf);
		if (cmode >= 0x8 && cmode <= 0xe) {
			uint32_t abc = (((w >> 16) & 0xf) << 4) | (w & 0xf);
			uint32_t bitc = (w >> 5) & 1;
			uint32_t val;
			switch (cmode) {
			case 0x8: val = abc; break;
			case 0x9: val = (abc << 8) | 0xff; break;
			case 0xa: val = (abc << 16) | 0xffff; break;
			case 0xb: val = (abc << 24) | 0xffffff; break;
			case 0xc: val = (abc << 8) | bitc; break;
			case 0xd: val = (abc << 16) | (bitc << 7) | 0x7f; break;
			case 0xe: val = (abc << 24) | (bitc << 15) | 0x7fff;
				  break;
			default: val = abc; break;
			}
			memset(ai_dreg(ai, Vd), 0, 8);
			for (int i = 0; i < 4; i++) {
				ai_dreg(ai, Vd)[i * 4 + 0] = val & 0xff;
				ai_dreg(ai, Vd)[i * 4 + 1] = (val >> 8) & 0xff;
				ai_dreg(ai, Vd)[i * 4 + 2] = (val >> 16) & 0xff;
				ai_dreg(ai, Vd)[i * 4 + 3] = (val >> 24) & 0xff;
			}
			ai->r[15] = next;
			return;
		}
		uint32_t rt = rd;
		uint32_t esz = cmode == 0 ? 32 : cmode == 1 ? 16 : 8;
		uint32_t b = (w >> 5) & 1;
		uint32_t dreg = ((w >> 18) & 0x10) | ((w >> 12) & 0xf);
		memset(ai_dreg(ai, dreg), 0, 16);
		for (int i = 0; i < (int)(16 / (esz / 8)); i++) {
			for (unsigned j = 0; j < esz / 8; j++)
				ai_dreg(ai, dreg)[i * (esz / 8) + j] =
					(ai->r[rt] >> (8 * j)) & 0xff;
		}
		(void)b;
		ai->r[15] = next;
		return;
	}
	/* 3-register NEON data processing */
	if ((w & 0xFE000000) == 0xF2000000 || (w & 0xFE000000) == 0xF3000000) {
		uint32_t a2 = (w >> 19) & 1, b2 = (w >> 21) & 1;
		uint32_t op_hi = (w >> 8) & 0xf;
		uint32_t op_lo = (w >> 4) & 0xf;
		uint32_t Q = (w >> 6) & 1;
		uint32_t Vd = ((w >> 18) & 0x10) | ((w >> 12) & 0xf);
		uint32_t Vn = ((w >> 7) & 0x10) | ((w >> 16) & 0xf);
		uint32_t Vm = ((w >> 5) & 0x10) | (w & 0xf);
		uint32_t sz = (w >> 20) & 3;
		int dlen = Q ? 16 : 8;
		uint8_t *dst = ai_dreg(ai, Vd), *na = ai_dreg(ai, Vn),
			*nb = ai_dreg(ai, Vm);
		if (a2 == 0 && b2 == 0 && op_lo >= 8) {
			switch (op_lo) {
			case 0x8: /* integer ops by op_hi */
				if (op_hi == 0x0) { /* VHADD */ }
				else if (op_hi == 0x1) { /* VAND: n/a here */ }
				else if (op_hi == 0x2) {
					for (int i = 0; i < dlen; i++)
						dst[i] = na[i] + nb[i];
					break;
				} else if (op_hi == 0x4) {
					for (int i = 0; i < dlen; i++)
						dst[i] = na[i] - nb[i];
					break;
				} else { ai_undef_op(ai, w); return; }
				break;
			case 0x0: /* VAND */
				for (int i = 0; i < dlen; i++)
					dst[i] = na[i] & nb[i];
				break;
			case 0x1: /* VBIC */
				for (int i = 0; i < dlen; i++)
					dst[i] = na[i] & ~nb[i];
				break;
			case 0x2: /* VORR */
				for (int i = 0; i < dlen; i++)
					dst[i] = na[i] | nb[i];
				break;
			case 0x3: /* VORN */
				for (int i = 0; i < dlen; i++)
					dst[i] = na[i] | ~nb[i];
				break;
			case 0x4: /* VEOR */
				for (int i = 0; i < dlen; i++)
					dst[i] = na[i] ^ nb[i];
				break;
			case 0x6: /* VBSL */
				for (int i = 0; i < dlen; i++)
					dst[i] = (na[i] & nb[i]) |
						 (dst[i] & ~nb[i]);
				break;
			case 0x9: /* VMUL */
				if (sz == 2) {
					uint32_t *A = (uint32_t *)na,
						 *B = (uint32_t *)nb,
						 *D = (uint32_t *)dst;
					for (int i = 0; i < dlen / 4; i++)
						D[i] = A[i] * B[i];
				} else { ai_undef_op(ai, w); return; }
				break;
			default:
				ai_undef_op(ai, w);
				return;
			}
			ai->r[15] = next;
			return;
		}
		if (a2 == 0 && b2 == 0 && op_lo == 0x1 && op_hi == 0x0) {
			/* VHADD */ ai_undef_op(ai, w); return;
		}
		/* VCEQ (register) */
		if (a2 == 0 && b2 == 1 && op_hi == 0x8 && op_lo == 0x0) {
			int esz = sz == 0 ? 1 : sz == 1 ? 2 : 4;
			for (int i = 0; i < dlen / esz; i++) {
				int eq = 1;
				for (int j = 0; j < esz; j++)
					if (na[i * esz + j] != nb[i * esz + j])
						eq = 0;
				for (int j = 0; j < esz; j++)
					dst[i * esz + j] = eq ? 0xff : 0;
			}
			ai->r[15] = next;
			return;
		}
		/* VMOVL (long extend) */
		if (b2 == 1 && op_hi == 0x3) {
			int esz = sz == 0 ? 8 : sz == 1 ? 16 : 32;
			int from = Vm & 0xf;
			uint8_t *src = ai_dreg(ai, from);
			memset(dst, 0, 16);
			for (int i = 0; i < 8; i++) {
				uint32_t v = 0;
				for (int j = esz / 8 - 1; j >= 0; j--)
					v = (v << 8) |
					    src[i * (esz / 8) + j];
				for (unsigned j = 0; j < esz / 8 && j < 4; j++)
					dst[i * (esz / 8) + j] =
						(v >> (8 * j)) & 0xff;
			}
			ai->r[15] = next;
			return;
		}
		/* VMOVN */
		if (a2 == 1 && b2 == 0 && op_hi == 9 && op_lo == 0x8) {
			int esz = sz == 2 ? 16 : sz == 1 ? 8 : 4;
			int from = Vm & 0xf;
			uint8_t *src = ai_dreg(ai, from);
			for (int i = 0; i < 8; i++)
				dst[i] = src[i * (esz / 8)];
			ai->r[15] = next;
			return;
		}
		/* VSHLL (2-reg, long) */
		if (a2 == 1 && b2 == 1 && op_hi == 0x3 && op_lo == 0x0) {
			int esz = sz == 0 ? 8 : sz == 1 ? 16 : 32;
			int from = Vm & 0xf;
			uint8_t *src = ai_dreg(ai, from);
			uint32_t sh = op_lo | ((w >> 5) & 0x30);
			memset(dst, 0, 16);
			for (int i = 0; i < 8; i++) {
				uint32_t v = 0;
				for (int j = esz / 8 - 1; j >= 0; j--)
					v = (v << 8) |
					    src[i * (esz / 8) + j];
				v <<= sh;
				for (unsigned j = 0; j < esz / 8 && j < 4; j++)
					dst[i * (esz / 8) + j] =
						(v >> (8 * j)) & 0xff;
			}
			ai->r[15] = next;
			return;
		}
		ai_undef_op(ai, w);
		return;
	}
	/* 2-register media (VSHR/VSHL/VNEG/VMVN) */
	if ((w & 0xFF800000) == 0xF3800000) {
		uint32_t U = (w >> 24) & 1;
		uint32_t op_hi = (w >> 8) & 0xf;
		uint32_t op_lo = (w >> 4) & 0xf;
		uint32_t Vd = ((w >> 18) & 0x10) | ((w >> 12) & 0xf);
		uint32_t Vm = ((w >> 5) & 0x10) | (w & 0xf);
		uint32_t sz = (w >> 18) & 3;
		int dlen = 8;
		uint8_t *dst = ai_dreg(ai, Vd), *na = ai_dreg(ai, Vm);
		if (U == 1 && op_hi == 0x0) { /* VSHR.u */
			int esz = sz == 0 ? 8 : sz == 1 ? 16 : sz == 2 ? 32 : 64;
			int n = dlen * 8 / esz;
			int sh = op_lo | ((w >> 5) & 0x30);
			for (int i = 0; i < n; i++) {
				uint64_t v = 0;
				for (int j = esz / 8 - 1; j >= 0; j--)
					v = (v << 8) | na[i * (esz / 8) + j];
				uint64_t m = esz == 64 ? ~0ULL
						       : ((1ULL << esz) - 1);
				v &= m;
				uint64_t r2 = sh >= esz ? 0 : v >> sh;
				for (int j = 0; j < esz / 8; j++)
					dst[i * (esz / 8) + j] =
						(r2 >> (8 * j)) & 0xff;
			}
			ai->r[15] = next;
			return;
		}
		if (U == 0 && op_hi == 0x4) { /* VSHL (register shift) */
			uint32_t Vn2 = ((w >> 7) & 0x10) | ((w >> 16) & 0xf);
			uint8_t *nb = ai_dreg(ai, Vn2);
			int esz = sz == 0 ? 8 : sz == 1 ? 16 : sz == 2 ? 32 : 64;
			int n = dlen * 8 / esz;
			for (int i = 0; i < n; i++) {
				int64_t sh = 0;
				for (int j = esz / 8 - 1; j >= 0; j--)
					sh = (sh << 8) | nb[i * (esz / 8) + j];
				uint64_t v = 0;
				for (int j = esz / 8 - 1; j >= 0; j--)
					v = (v << 8) | na[i * (esz / 8) + j];
				uint64_t r2 = sh >= esz ? 0 : v << sh;
				for (int j = 0; j < esz / 8; j++)
					dst[i * (esz / 8) + j] =
						(r2 >> (8 * j)) & 0xff;
			}
			ai->r[15] = next;
			return;
		}
		if (U == 1 && op_hi == 0xB && op_lo == 0xA) { /* VNEG.s32 */
			for (int i = 0; i < dlen / 4; i++) {
				uint32_t *A = (uint32_t *)na,
					 *D = (uint32_t *)dst;
				D[i] = (uint32_t)(-(int32_t)A[i]);
			}
			ai->r[15] = next;
			return;
		}
		if (U == 1 && op_hi == 0xA && op_lo == 0x0) { /* VMVN */
			for (int i = 0; i < dlen; i++)
				dst[i] = ~na[i];
			ai->r[15] = next;
			return;
		}
		ai_undef_op(ai, w);
		return;
	}
	/* SSAT */
	if ((op & 0x3E) == 0x3A && (w & 0x02000000)) {
		uint32_t sat = ((w >> 16) & 0x1f) + 1;
		uint32_t shift_t = (w >> 5) & 3, shift_n = (w >> 7) & 0x1f;
		uint32_t v = ai_shf(ai, ai->r[rm], shift_t, shift_n, &carry);
		int64_t ext = (int64_t)(int32_t)v;
		int64_t lo = -((int64_t)1 << (sat - 1));
		int64_t hi = ((int64_t)1 << (sat - 1)) - 1;
		int32_t res;
		int satd = 0;
		if (ext > hi) { res = (int32_t)hi; satd = 1; }
		else if (ext < lo) { res = (int32_t)lo; satd = 1; }
		else res = (int32_t)ext;
		ai->r[rd] = (uint32_t)res;
		if (satd)
			ai->cpsr |= (1u << 27);
		ai->r[15] = next;
		return;
	}
	/* UBFX / SBFX */
	if ((op & 0x3F) == 0x3E && (w & 0x02000000)) {
		uint32_t lsb = ((w >> 6) & 0x1f) | ((w >> 7) & 0x20);
		uint32_t width = ((w >> 16) & 0x1f) + 1;
		uint32_t v = ai->r[rn] >> lsb;
		if ((op & 0x40) == 0x40) { /* SBFX */
			uint32_t sbits = 32 - width;
			ai->r[rd] = (uint32_t)(((int32_t)(v << sbits)) >> sbits);
		} else {
			uint32_t mask = width == 32 ? 0xffffffffu
						    : ((1u << width) - 1);
			ai->r[rd] = v & mask;
		}
		ai->r[15] = next;
		return;
	}
	/* BFC / BFI */
	if (op == 0x3E) {
		uint32_t msb = rd;
		uint32_t lsb = ((w >> 6) & 0x1f) | ((w >> 7) & 0x20);
		uint32_t width = msb - lsb + 1;
		uint32_t mask = width == 32 ? 0xffffffffu
					    : ((1u << width) - 1) << lsb;
		if (rn == 15) { /* BFC */
			ai->r[rd] &= ~mask;
		} else { /* BFI */
			ai->r[rd] = (ai->r[rd] & ~mask) |
				    ((ai->r[rn] << lsb) & mask);
		}
		ai->r[15] = next;
		return;
	}
	ai_undef_op(ai, w);
}

/* The external-call stations: pc in the reserved region dispatches to
 * the registered host handler, returns to lr. */
static void ai_ext_call(arm_interp_t *ai) {
	uint32_t idx = (ai->r[15] - AI_EXT_BASE) >> 2;
	if ((int)idx >= ai->next_ext) {
		fprintf(stderr, "arminterp: bad ext station %#x (pc=%#x)\n",
			ai->r[15], ai->r[14]);
		ai->running = 0;
		return;
	}
	struct ai_ext *e = &ai->ext[idx];
	static int ext_log = -1;
	if (ext_log < 0)
		ext_log = getenv("AI_EXT_LOG") ? 1 : 0;
	if (ext_log)
		fprintf(stderr,
			"ext[%s](%08x, %08x, %08x, %08x) from lr=%#x\n",
			e->name, ai->r[0], ai->r[1], ai->r[2], ai->r[3],
			ai->r[14]);
	uint32_t ret = e->fn(ai, e->ud);
	ai->r[0] = ret;
	/* the lr bit 0 carries the return state (Thumb/ARM) */
	ai->r[15] = ai->r[14];
}

uint32_t arm_interp_arg(arm_interp_t *ai, int n) {
	if (n < 0)
		return 0;
	if (n < 4)
		return ai->r[n];
	uint32_t addr = ai->r[13] + (uint32_t)(n - 4) * 4;
	uint32_t v = 0;
	arm_interp_read(ai, addr, &v, 4);
	return v;
}

uint32_t arm_interp_reg(arm_interp_t *ai, int n) {
	if (n < 0 || n > 15)
		return 0;
	return ai->r[n];
}

void arm_interp_set_ret(arm_interp_t *ai, uint32_t v) {
	ai->r[0] = v;
}

int arm_interp_read(arm_interp_t *ai, uint32_t addr, void *out, size_t len) {
	uint8_t *p = ai_mem(ai, addr, (uint32_t)len);
	if (!p)
		return -1;
	memcpy(out, p, len);
	return 0;
}

int arm_interp_write(arm_interp_t *ai, uint32_t addr, const void *in,
		     size_t len) {
	uint8_t *p = ai_mem(ai, addr, (uint32_t)len);
	if (!p)
		return -1;
	memcpy(p, in, len);
	return 0;
}

int arm_interp_read_str(arm_interp_t *ai, uint32_t addr, char *out,
			int outlen) {
	int n = 0;
	while (n + 1 < outlen) {
		uint8_t c;
		if (arm_interp_read(ai, addr + (uint32_t)n, &c, 1))
			return -1;
		out[n++] = (char)c;
		if (!c)
			return n;
	}
	out[n] = 0;
	return n;
}

uint32_t arm_interp_alloc(arm_interp_t *ai, size_t len) {
	uint32_t p = (ai->heap_top + 15u) & ~15u;
	if (p + len > AI_HEAP_BASE + AI_HEAP_SIZE)
		return 0;
	ai->heap_top = p + (uint32_t)len;
	return p;
}

uint32_t arm_interp_call(arm_interp_t *ai, uint32_t func,
			 const uint32_t *args, int nargs,
			 const uint32_t *stack_args, int nstack) {
	uint32_t sp = AI_STACK_BASE + AI_STACK_SIZE - 0x1000;
	ai->ret_sentinel = 0xdead0000;
	/* push the stack args */
	for (int i = nstack - 1; i >= 0; i--) {
		sp -= 4;
		ai_st(ai, sp, stack_args[i]);
	}
	memset(ai->r, 0, sizeof(ai->r));
	for (int i = 0; i < 4 && i < nargs; i++)
		ai->r[i] = args[i];
	ai->r[13] = sp;
	ai->r[14] = ai->ret_sentinel;
	ai->r[15] = func;
	ai->cpsr = 0;
	ai->running = 1;
	g_steps = 0; /* the trace budget is per call */
	g_ring_i = 0;
	memset(g_ring_pc, 0, sizeof(g_ring_pc));
	memset(g_ring_w, 0, sizeof(g_ring_w));
	long steps = 0;
	while (ai->running) {
		if (ai->r[15] == ai->ret_sentinel)
			break;
		if (ai->r[15] >= AI_EXT_BASE) {
			ai_ext_call(ai);
			continue;
		}
		ai_step(ai);
		if (++steps > 400000000L) {
			fprintf(stderr, "arminterp: step limit at pc=%#x\n",
				ai->r[15]);
			break;
		}
	}
	if (g_trace)
		fprintf(stderr, "call done: pc=%#x steps=%ld r0=%#x\n",
			ai->r[15], steps, ai->r[0]);
	return ai->r[0];
}

/* ---- ELF parsing helpers (ARM ELF32 little-endian images) ------------- */

static uint32_t rd32(const uint8_t *p) {
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd16(const uint8_t *p) {
	return (uint16_t)(p[0] | (p[1] << 8));
}

/* Map one image's PT_LOAD segments into a fresh block; returns the host
 * base or NULL. `plen` receives the page-rounded mapped length. `pad`
 * extra bytes follow the image (the stack window + heap of the bias-0
 * image live there). */
static uint8_t *map_loads(const void *elf, size_t len, uint32_t *plen,
			  size_t pad) {
	const uint8_t *e = elf;
	if (len < 0x40 || e[0] != 0x7f || e[1] != 'E')
		return NULL;
	uint32_t e_phoff = rd32(e + 0x1c);
	uint16_t e_phentsize = rd16(e + 0x2a);
	uint16_t e_phnum = rd16(e + 0x2c);
	uint32_t maxva = 0;
	for (uint16_t i = 0; i < e_phnum; i++) {
		const uint8_t *ph = e + e_phoff + i * e_phentsize;
		uint32_t pmsz = rd32(ph + 20);
		uint32_t pva = rd32(ph + 12);
		if (pva + pmsz > maxva)
			maxva = pva + pmsz;
	}
	uint32_t maplen = (maxva + 0xfff) & ~0xfffu;
	uint8_t *m = calloc(1, (size_t)maplen + pad);
	if (!m)
		return NULL;
	for (uint16_t i = 0; i < e_phnum; i++) {
		const uint8_t *ph = e + e_phoff + i * e_phentsize;
		uint32_t ptype = rd32(ph + 0);
		uint32_t poff = rd32(ph + 4);
		uint32_t pva = rd32(ph + 12);
		uint32_t pfsz = rd32(ph + 16);
		if (ptype != 1)
			continue;
		if (pva + pfsz > maplen)
			continue;
		memcpy(m + pva, e + poff, pfsz);
	}
	*plen = maplen;
	return m;
}

/* The .dynsym/.dynstr FILE offsets of a mapped image (via its section
 * headers; the sections' addr can differ from the offset — bionic's
 * small libs have a .dynamic whose addr runs 0x1000 past the offset);
 * returns 0 when the image has none. */
static int image_symtab(const void *elf, size_t len, uint32_t *symva,
			uint32_t *symn, uint32_t *strva) {
	const uint8_t *e = elf;
	if (len < 0x40)
		return -1;
	uint16_t e_shentsize = rd16(e + 0x2e);
	uint16_t e_shnum = rd16(e + 0x30);
	uint16_t e_shstrndx = rd16(e + 0x32);
	uint32_t e_shoff = rd32(e + 0x20);
	if (!e_shoff || !e_shnum || e_shstrndx >= e_shnum)
		return -1;
	const uint8_t *shstr = e + rd32(e + e_shoff + e_shstrndx * e_shentsize +
				       0x10);
	for (uint16_t i = 0; i < e_shnum; i++) {
		const uint8_t *sh = e + e_shoff + i * e_shentsize;
		uint32_t noff = rd32(sh + 0);
		uint32_t stype = rd32(sh + 4);
		if (stype != 11 /* SHT_DYNSYM */)
			continue;
		*symva = rd32(sh + 0x10); /* sh_offset: the file access */
		*symn = rd32(sh + 0x14) / 16;
		/* the linked string table */
		uint32_t linked = rd32(sh + 0x18);
		if (linked >= e_shnum)
			return -1;
		const uint8_t *ls = e + e_shoff + linked * e_shentsize;
		*strva = rd32(ls + 0x10);
		(void)noff;
		(void)shstr;
		return 0;
	}
	return -1;
}

/* Find a defined symbol by name in a mapped image; returns the biased
 * address or 0. */
static uint32_t image_lookup(arm_interp_t *ai, const void *elf, size_t len,
			     uint32_t bias, const char *name) {
	uint32_t symva, symn, strva;
	if (image_symtab(elf, len, &symva, &symn, &strva))
		return 0;
	for (uint32_t i = 0; i < symn; i++) {
		const uint8_t *sym = (const uint8_t *)elf + symva + i * 16;
		uint32_t nameoff = rd32(sym + 0);
		uint32_t value = rd32(sym + 4);
		uint16_t shndx = rd16(sym + 14);
		if (!shndx || !value)
			continue;
		const char *s = (const char *)elf + strva + nameoff;
		if (strcmp(s, name) == 0)
			return value + bias;
	}
	(void)ai;
	return 0;
}

static uint32_t ext_missing(arm_interp_t *ai, void *ud);

static int ext_find(arm_interp_t *ai, const char *name) {
	for (int i = 0; i < ai->next_ext; i++)
		if (strcmp(ai->ext[i].name, name) == 0)
			return i;
	return -1;
}

static int ext_add(arm_interp_t *ai, const char *name,
		   uint32_t (*fn)(arm_interp_t *, void *), void *ud) {
	if (ai->next_ext >= AI_MAX_EXT)
		return -1;
	struct ai_ext *e = &ai->ext[ai->next_ext];
	snprintf(e->name, sizeof(e->name), "%s", name);
	e->fn = fn;
	e->ud = ud;
	return ai->next_ext++;
}

void arm_interp_set_ext(arm_interp_t *ai, const char *name,
			uint32_t (*fn)(arm_interp_t *, void *), void *ud) {
	if (ext_find(ai, name) < 0)
		ext_add(ai, name, fn, ud);
}

uint32_t arm_interp_ext_station(arm_interp_t *ai, const char *name) {
	int xi = ext_find(ai, name);
	if (xi < 0)
		xi = ext_add(ai, name, ext_missing, strdup(name));
	if (xi < 0)
		return 0;
	return AI_EXT_BASE + (uint32_t)xi * 4;
}

void arm_interp_stop(arm_interp_t *ai) {
	ai->running = 0;
}

uint32_t arm_interp_img_lookup(arm_interp_t *ai, int img, const char *name) {
	if (img < 0 || img >= ai->nimgs)
		return 0;
	return image_lookup(ai, ai->imgs[img].elf, ai->imgs[img].elf_len,
			    ai->imgs[img].bias, name);
}

/* The loud missing station: names the symbol the run demands. */
static uint32_t ext_missing(arm_interp_t *ai, void *ud) {
	fprintf(stderr, "arminterp: MISSING external '%s' called from pc=%#x\n",
		(const char *)ud, ai->r[15]);
	return 0;
}

/* Apply the dynamic relocations of a mapped image at `bias`. */
/* the phdr-based vaddr to file-offset conversion (the .dynamic
 * addresses are vaddrs; the file layout can differ from them) */
static uint32_t ai_voff(const void *elf, size_t len, uint32_t va) {
	const uint8_t *e = elf;
	if (len < 0x40)
		return va;
	uint32_t e_phoff = rd32(e + 0x1c);
	uint16_t e_phentsize = rd16(e + 0x2a);
	uint16_t e_phnum = rd16(e + 0x2c);
	for (uint16_t i = 0; i < e_phnum; i++) {
		const uint8_t *ph = e + e_phoff + i * e_phentsize;
		if (rd32(ph) != 1)
			continue;
		uint32_t poff = rd32(ph + 4);
		uint32_t pva = rd32(ph + 12);
		uint32_t pfsz = rd32(ph + 16);
		if (va >= pva && va - pva < pfsz)
			return poff + (va - pva);
	}
	return va;
}

static int apply_relocs(arm_interp_t *ai, const void *elf, size_t len,
			uint32_t bias) {
	const uint8_t *e = elf;
	/* find .dynamic via the section headers, then DT_REL/DT_JMPREL */
	uint16_t e_shentsize = rd16(e + 0x2e);
	uint16_t e_shnum = rd16(e + 0x30);
	uint32_t e_shoff = rd32(e + 0x20);
	if (!e_shoff || !e_shnum)
		return -1;
	for (uint16_t i = 0; i < e_shnum; i++) {
		const uint8_t *sh = e + e_shoff + i * e_shentsize;
		uint32_t stype = rd32(sh + 4);
		if (stype != 6 /* SHT_DYNAMIC */)
			continue;
		uint32_t dynoff = rd32(sh + 0x10); /* sh_offset: the file
						    * access (the addr can
						    * differ!) */
		uint32_t dynsz = rd32(sh + 0x14);
		uint32_t rel = 0, relsz = 0, jmprel = 0, pltrelsz = 0;
		const uint8_t *d = (const uint8_t *)elf + dynoff;
		for (uint32_t j = 0; j + 8 <= dynsz; j += 8) {
			uint32_t tag = rd32(d + j);
			uint32_t val = rd32(d + j + 4);
			if (tag == 17) { rel = val; relsz = 0; }        /* DT_REL */
			else if (tag == 18) relsz = val;               /* DT_RELSZ */
			else if (tag == 23) jmprel = val;              /* DT_JMPREL */
			else if (tag == 2) pltrelsz = val;             /* DT_PLTRELSZ */
		}
		for (int pass = 0; pass < 2; pass++) {
			uint32_t rva = pass ? jmprel : rel;
			uint32_t rsz = pass ? pltrelsz : relsz;
			uint32_t roff = ai_voff(elf, len, rva);
			for (uint32_t j = 0; j + 8 <= rsz; j += 8) {
				const uint8_t *r = (const uint8_t *)elf +
						   roff + j;
				uint32_t off = rd32(r + 0);
				uint32_t info = rd32(r + 4);
				uint32_t type = info & 0xff;
				uint32_t symi = info >> 8;
				uint8_t *slot = ai_ptr(ai, bias + off, 4);
				if (!slot)
					continue;
				if (type == 23) { /* R_ARM_RELATIVE */
					uint32_t v;
					memcpy(&v, slot, 4);
					v += bias;
					memcpy(slot, &v, 4);
					continue;
				}
				if (type != 2 && type != 21 && type != 22)
					continue; /* R_ARM_ABS32/GLOB_DAT/JUMP_SLOT */
				/* the symbol: a defined entry resolves to its
				 * own image (section symbols carry empty
				 * names — they are local by definition);
				 * an undefined one is searched by name in
				 * the other mapped images, then bridged. */
				uint32_t v = 0;
				char name[256] = {0};
				uint32_t symva, symn, strva;
				int _symrc = image_symtab(elf, len, &symva,
							   &symn, &strva);
				if (getenv("AI_RELOC_DEBUG"))
					fprintf(stderr,
						"  reloc off=%#x type=%u sym=%u "
						"symtab_rc=%d symva=%#x symn=%u "
						"strva=%#x\n",
						off, type, symi, _symrc, symva,
						symn, strva);
				uint32_t sym_type = 0;
				if (!_symrc && symi < symn) {
					const uint8_t *sym =
						(const uint8_t *)elf + symva +
						symi * 16;
					uint32_t value = rd32(sym + 4);
					uint16_t shndx = rd16(sym + 14);
					uint32_t nameoff = rd32(sym + 0);
					sym_type = sym[4] & 0xf; /* st_info: OBJECT=1, FUNC=2 */
					snprintf(name, sizeof(name), "%s",
						 (const char *)elf + strva +
							 nameoff);
					if (shndx != 0 && shndx != 0xfff1)
						v = value + bias;
				}
				if (!v) {
					for (int k = 0; k < ai->nimgs && !v;
					     k++) {
						if (ai->imgs[k].elf == elf)
							continue;
						v = image_lookup(
							ai, ai->imgs[k].elf,
							ai->imgs[k].elf_len,
							ai->imgs[k].bias,
							name);
					}
				}
				if (!v && (sym_type == 1 ||
					   (sym_type == 0 && type == 21))) {
					/* STT_OBJECT, and the NOTYPE symbols
					 * that arrive via GLOB_DAT (bionic's
					 * data imports like __stack_chk_guard
					 * and __sF): these need storage in the
					 * interpreter's own space, not a
					 * function station -- the code reads
					 * the variable's value through the
					 * GOT pointer, so a station address
					 * would fault on first touch. */
					v = arm_interp_alloc(ai, 64);
					memcpy(slot, &v, 4);
					continue;
				}
				if (!v) {
					int xi = ext_find(ai, name);
					if (xi < 0) {
						fprintf(stderr,
							"arminterp: unresolved "
							"'%s' (bias=%#x off=%#x)\n",
							name, bias, off);
						xi = ext_add(ai, name,
							     ext_missing,
							     strdup(name));
					}
					if (xi < 0)
						continue;
					/* a station is an absolute jump
					 * target: it replaces the slot
					 * outright for every reloc type --
					 * adding it to the REL addend would
					 * corrupt the address */
					v = AI_EXT_BASE + (uint32_t)xi * 4;
					memcpy(slot, &v, 4);
					continue;
				}
				if (type == 22) { /* JUMP_SLOT: replace */
					memcpy(slot, &v, 4);
				} else {
					/* ABS32 / GLOB_DAT: the addend rides
					 * in the slot (REL form) */
					uint32_t a;
					memcpy(&a, slot, 4);
					a += v;
					memcpy(slot, &a, 4);
				}
			}
		}
		return 0;
	}
	return -1;
}

/* Run an image's DT_INIT / DT_INIT_ARRAY (the constructors the real
 * dlopen would run; the flattened dispatch keys are built by them). */
static int run_init(arm_interp_t *ai, const void *elf, size_t len,
		    uint32_t bias) {
	const uint8_t *e = elf;
	uint16_t e_shentsize = rd16(e + 0x2e);
	uint16_t e_shnum = rd16(e + 0x30);
	uint32_t e_shoff = rd32(e + 0x20);
	if (!e_shoff || !e_shnum)
		return -1;
	for (uint16_t i = 0; i < e_shnum; i++) {
		const uint8_t *sh = e + e_shoff + i * e_shentsize;
		if (rd32(sh + 4) != 6) /* SHT_DYNAMIC */
			continue;
		uint32_t dynoff = rd32(sh + 0x10); /* sh_offset */
		uint32_t dynsz = rd32(sh + 0x14);
		const uint8_t *d = (const uint8_t *)elf + dynoff;
		uint32_t init = 0, arr = 0, arrsz = 0;
		for (uint32_t j = 0; j + 8 <= dynsz; j += 8) {
			uint32_t tag = rd32(d + j);
			uint32_t val = rd32(d + j + 4);
			if (tag == 32) init = val;        /* DT_INIT */
			else if (tag == 25) arr = val;    /* DT_INIT_ARRAY */
			else if (tag == 27) arrsz = val;  /* DT_INIT_ARRAYSZ */
		}
		uint32_t args[4] = {0, 0, 0, 0};
		if (getenv("AI_RELOC_DEBUG"))
			fprintf(stderr, "run_init: bias=%#x init=%#x "
				"arr=%#x arrsz=%#x\n", bias, init, arr,
				arrsz);
		if (init)
			arm_interp_call(ai, bias + init, args, 0, NULL, 0);
		if (arr && arrsz) {
			for (uint32_t j = 0; j + 4 <= arrsz; j += 4) {
				uint32_t fn = 0;
				if (arm_interp_read(ai, bias + arr + j, &fn, 4))
					break;
				/* the array entries are R_ARM_RELATIVE-
				 * relocated already (no extra bias); the
				 * Thumb ones (bit 0) run through the
				 * Thumb decoder */
				if (fn) {
					if (getenv("AI_RELOC_DEBUG") && j < 16)
						fprintf(stderr,
							"  ctor[%u] = %#x\n",
							j / 4, fn);
					uint32_t watch_before = 0, watch_b = 0;
					if (getenv("AI_CTOR_WATCH")) {
						arm_interp_read(ai, bias + 0x1bd114,
								&watch_before, 4);
						arm_interp_read(ai, bias + 0x1cafa6,
								&watch_b, 4);
					}
					arm_interp_call(ai, fn, args, 0,
							NULL, 0);
					if (getenv("AI_CTOR_WATCH")) {
						uint32_t after = 0, after_b = 0;
						arm_interp_read(ai, bias + 0x1bd114,
								&after, 4);
						arm_interp_read(ai, bias + 0x1cafa6,
								&after_b, 4);
						fprintf(stderr,
							"ctor[%u] %#x: data[0x1bd114] %#x -> %#x [0x1cafa6] %#x -> %#x (running=%d)\n",
							j / 4, fn, watch_before,
							after, watch_b, after_b,
							ai->running);
					}
				}
			}
		}
		return 0;
	}
	return -1;
}

int arm_interp_map_image(arm_interp_t *ai, const void *elf, size_t len,
			 uint32_t bias) {
	if (ai->nimgs >= AI_MAX_IMAGES)
		return -1;
	uint32_t mlen = 0;
	uint8_t *m = map_loads(elf, len, &mlen, 0);
	if (!m)
		return -1;
	ai->imgs[ai->nimgs].base = m;
	ai->imgs[ai->nimgs].bias = bias;
	ai->imgs[ai->nimgs].len = mlen;
	ai->imgs[ai->nimgs].elf = elf;
	ai->imgs[ai->nimgs].elf_len = len;
	ai->nimgs++;
	return 0;
}

/* Apply the relocations and run the constructors of mapped image
 * `img`. Call after the external handlers are registered (the import
 * stations are frozen at relocation time). */
int arm_interp_activate(arm_interp_t *ai, int img) {
	if (img < 0 || img >= ai->nimgs)
		return -1;
	int rc = apply_relocs(ai, ai->imgs[img].elf, ai->imgs[img].elf_len,
			      ai->imgs[img].bias);
	run_init(ai, ai->imgs[img].elf, ai->imgs[img].elf_len,
		 ai->imgs[img].bias);
	return rc;
}

arm_interp_t *arm_interp_create(const void *elf, size_t len) {
	arm_interp_t *ai = calloc(1, sizeof(*ai));
	uint32_t mlen = 0;
	uint8_t *m = map_loads(elf, len, &mlen,
			       (size_t)AI_STACK_SIZE + AI_HEAP_SIZE);
	if (!m) {
		free(ai);
		return NULL;
	}
	/* one block: the bias-0 image, then the stack window, then the
	 * heap arena */
	ai->img_len = mlen;
	ai->imgs[0].base = m;
	ai->imgs[0].bias = 0;
	ai->imgs[0].len = mlen;
	ai->imgs[0].elf = elf;
	ai->imgs[0].elf_len = len;
	ai->nimgs = 1;
	ai->heap_top = AI_HEAP_BASE + 0x1000;
	return ai;
}

void arm_interp_destroy(arm_interp_t *ai) {
	if (ai) {
		for (int i = 0; i < ai->nimgs; i++)
			free(ai->imgs[i].base);
		free(ai);
	}
}

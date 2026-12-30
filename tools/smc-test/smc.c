/* smc.c: stale-code cases for the JIT, both CPUs. Results: id, got, want (from RES + 16; RES: count, 0xD07E when done, MAGIC). */
typedef unsigned u32; typedef unsigned short u16; typedef unsigned char u8;
#define V(a) (*(volatile u32*)(a))
#ifdef ARM9
#define RES 0x02380000
#define MAGIC 0x39434D53   /* "SMC9" */
#define POOL 0x02100000
#else
#define RES 0x02381000
#define MAGIC 0x37434D53   /* "SMC7" */
#define POOL 0x02200000
#endif
#define BOX 0x02382000
typedef u32 (*fn)(u32);
#define CALL(a) (((fn)(a))(0))
#define ADD(n) (0xE2800000u | (n))
#define BXLR 0xE12FFF1Eu
#define NOP 0xE1A00000u
#define SET(a) (((u32)(a) * 0x9E3779B1u) >> 16)
static void res(u32 id, u32 got, u32 want) { u32 n = V(RES); V(RES + 16 + n * 12) = id; V(RES + 20 + n * 12) = got; V(RES + 24 + n * 12) = want; V(RES) = n + 1; }
static void put(u32 a, u32 n) { V(a) = ADD(n); V(a + 4) = BXLR; }
static void b(u32 from, u32 to) { V(from) = 0xEA000000u | (((to - from - 8) >> 2) & 0xFFFFFF); }
static void run(u32 a, int n) { while (n--) CALL(a); }
static void wr(int kind, u32 a, u32 n) {
	switch (kind) {
	case 0: V(a) = ADD(n); break;
	case 1: *(volatile u16*)a = n; break;
	case 2: *(volatile u8*)a = n; break;
	case 3: { register u32 r0 __asm__("r0") = a, r1 __asm__("r1") = ADD(n), r2 __asm__("r2") = BXLR; __asm__ volatile("stmia r0,{r1,r2}" :: "r"(r0), "r"(r1), "r"(r2) : "memory"); break; }
	case 4: { u32 t, v = ADD(n); __asm__ volatile("swp %0,%1,[%2]" : "=&r"(t) : "r"(v), "r"(a) : "memory"); break; }
	}
}
/* P -> A chained, A pushed out of its set by four others, A overwritten through wa */
static void evict(u32 id, u32 P, u32 A, u32 wa, u32 pool) {
	u32 s = SET(A), a = pool, n = 0;
	put(A, 1); b(P, A); run(P, 8);
	for (; n < 4; a = (a & 0xFFFFF) < 0xF0000 ? a + 4 : (a & ~0xFFFFFu) + 0x400000) if (SET(a) == s && (a >> 10) != (A >> 10)) { put(a, 9); run(a, 4); n++; a += 1024; }
	res(id | n, CALL(P), 1);
	put(wa, 2); res(id + 0x10, CALL(P), 2);
	put(wa, 3); res(id + 0x20, CALL(P), 3);
}
/* a block that starts at the end of a page; its part on the next page is overwritten */
static void border(u32 id, u32 Q, u32 wofs) {
	for (int k = 0; k < 5; k++, Q += 0x1000) {
		V(Q - 8) = NOP; V(Q - 4) = NOP; put(Q, 1); run(Q - 8, 4);
		wr(k, Q + wofs, 2); res(id + k * 16, CALL(Q - 8), 2);
		wr(k, Q + wofs, 3); res(id + k * 16 + 1, CALL(Q - 8), 3);
	}
}
/* P -> A chained, A killed again and again; and a loop in P that calls on */
static void killed(u32 id, u32 P, u32 A) { put(A, 1); b(P, A); run(P, 4); for (u32 k = 2; k < 6; k++) { wr(0, A, k); res(id + k, CALL(P), k); run(P, 3); } }
/* the same address in THUMB and ARM */
static void isa(u32 id, u32 P, u32 A) {
	put(A, 1); *(volatile u16*)(A + 0x506) = 0x204D; *(volatile u16*)(A + 0x508) = 0x4770;
	b(P, A); run(A | 1, 4); res(id, CALL(P), 1); res(id + 1, CALL(P), 1); res(id + 2, CALL(A | 1), 77); res(id + 3, CALL(P), 1);
}
static void wait(u32 v) { while (V(BOX) != v) for (volatile int i = 0; i < 50; i++); }
int main(void) {
	V(RES) = 0;
	evict(0x1000, POOL + 0xF8000, POOL + 0x100, POOL + 0x100, POOL);
	evict(0x1100, POOL + 0xF8100, POOL + 0x900, POOL + 0x900 + 0x400000, POOL);
	border(0x2000, POOL + 0x40400, 0); border(0x2100, POOL + 0x50400, 0x400000);
	killed(0x3000, POOL + 0xF8200, POOL + 0x60000);
	isa(0x4000, POOL + 0xF8300, POOL + 0x70000);
#ifdef ARM9
	evict(0x1200, 0x00801000, 0x00802100, 0x00802100, POOL); evict(0x1300, 0x00801100, 0x00802900, 0x00002900, POOL);
	border(0x2200, 0x00803400, 0);
	border(0x2300, 0x00800400 + 0x8000, -0x00808000);
#else
	evict(0x1200, 0x03808000, 0x03809100, 0x03809100, POOL); evict(0x1300, 0x03808100, 0x03809900, 0x03819900, POOL);
	border(0x2200, 0x0380A400, 0);
	border(0x2300, 0x03804400, 0x10000);
#endif
	/* cross: 0x02300400 is ARM9's code written by the ARM7, 0x02310400 the other way; .. +0x2100 / +0x3100: evicted code */
	{
		const u32 mine = POOL == 0x02100000 ? 0x02300400 : 0x02310400, other = mine ^ 0x00010000 ^ 0;
		const u32 E = mine + 0x2100, Eo = 0x04610800u - mine + 0x2100, P = POOL + 0xF8400;
		const u32 oth = 0x04610800u - mine; (void)other;
		V(mine - 8) = NOP; V(mine - 4) = NOP; put(mine, 1); run(mine - 8, 4);
		put(E, 1); b(P, E); run(P, 8);
		u32 n = 0; for (u32 a = POOL; n < 4; a = (a & 0xFFFFF) < 0xF0000 ? a + 4 : (a & ~0xFFFFFu) + 0x400000) if (SET(a) == SET(E)) { put(a, 9); run(a, 4); n++; a += 1024; }
#ifdef ARM9
		wait(0x71); wr(0, oth, 2); put(Eo, 2); V(BOX) = 0x91; wait(0x72);
#else
		V(BOX) = 0x71; wait(0x91); wr(0, oth, 2); put(Eo, 2); V(BOX) = 0x72;
#endif
		res(0x5000, CALL(mine - 8), 2); res(0x5010 | n, CALL(P), 2);
	}
	V(RES + 8) = MAGIC; V(RES + 4) = 0xD07E;
	for (;;);
}

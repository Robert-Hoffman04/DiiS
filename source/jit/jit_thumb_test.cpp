/****************************************************************************
 * DiiS ARM7 JIT
 *
 * jit_thumb_test.cpp
 *
 * Synthetic differential test for the THUMB emitter (jit_thumb.cpp). For each
 * test vector it runs the same short instruction sequence twice from an
 * identical ARM7 state -- once through the C++ interpreter one step at a time,
 * once through a freshly compiled JIT block -- and compares R0..R14, the NZCV
 * nibble and the resume PC. Results go to sd:/jit.log.
 *
 * This needs no scheduler integration (P3): it drives armcpu_exec<ARM7>()
 * directly and calls the block through ExecuteJITTrace() with a jit_cpu_state
 * pointing straight at NDS_ARM7. Compiled only when DIIS_JIT_SELFTEST is set.
 ***************************************************************************/

#include "jit.h"

#if defined(DIIS_JIT) && defined(DIIS_JIT_SELFTEST)

#include "jit_trace.h"
#include "../armcpu.h"
#include "../MMU.h"
#include <stdio.h>
#include <string.h>

#define JITT_SCRATCH 0x03801000u   // ARM7 WRAM: code
#define JITT_DATA    0x03805000u   // ARM7 WRAM: seeded data
#define JITT_DATA2   0x03805100u   // ARM7 WRAM: STM/LDM target
#define JITT_STACK   0x03806000u   // ARM7 WRAM: PUSH/POP stack

struct ThumbVec {
	const char* name;
	u16 code[24];
	u8  nreal;       // real instructions (padding SWI follows)
	u32 r[16];
	u32 cpsr;        // full word; NZCV live in bits 31..28
};

// LSL r1,r1,#1 ; ADD r0,r1,r2 ; SUB r3,r0,#5 ; MOVS r4,#0 ; ...
#define X16(v) v,v,v,v,v,v,v,v,v,v,v,v,v,v,v,v
static const ThumbVec kVecs[] = {
	{ "lsl_imm",   {0x0049},                 1, {0,0x40000001,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "lsr_imm",   {0x08C9},                 1, {0,0x00000003,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "asr_imm",   {0x1109},                 1, {0,0x80000000,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "add_reg",   {0x1888},                 1, {5,7,9,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "sub_reg",   {0x1A88},                 1, {5,7,9,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "add_imm3",  {0x1DC8},                 1, {0,0x10,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "mov_imm8",  {0x2000},                 1, {0xdeadbeef,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "cmp_imm8",  {0x2805},                 1, {5,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "add_imm8",  {0x30FF},                 1, {1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "sub_imm8",  {0x3803},                 1, {2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "and_reg",   {0x4008},                 1, {0xff00ff00,0x0ff00ff0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "eor_reg",   {0x4048},                 1, {0xffffffff,0x0f0f0f0f,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "orr_reg",   {0x4308},                 1, {0xf0f0f0f0,0x0f0f0f0f,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "bic_reg",   {0x4388},                 1, {0xffffffff,0x0000ffff,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "mvn_reg",   {0x43C8},                 1, {0,0x0000ffff,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "tst_reg",   {0x4208},                 1, {0xff00,0x00ff,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "cmp_alu",   {0x4288},                 1, {9,4,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "cmn_alu",   {0x42C8},                 1, {0x7fffffff,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "neg_alu",   {0x4248},                 1, {0,7,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "adc_set",   {0x4148},                 1, {10,5,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0x20000000 }, // C=1
	{ "adc_clr",   {0x4148},                 1, {10,5,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "sbc_set",   {0x4188},                 1, {10,3,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0x20000000 },
	{ "sbc_clr",   {0x4188},                 1, {10,3,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "mul_alu",   {0x4348},                 1, {7,6,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "lsl_reg",   {0x4088},                 1, {0x00000001,4,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "lsr_reg",   {0x40C8},                 1, {0x80000000,4,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "asr_reg",   {0x4108},                 1, {0x80000000,4,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "ror_reg",   {0x41C8},                 1, {0x000000ff,4,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "lsl_reg_big",{0x4088},                1, {0x12345678,40,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 }, // >=32 -> bail
	// straight-line multi
	{ "seq3",      {0x0049,0x1888,0x1F03},   3, {0,0x40000001,0x100,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	// branches
	{ "b_uncond",  {0x2005,0xE003},           2, {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 }, // mov r0,#5 ; b +6
	{ "beq_taken", {0x2800,0xD002},          2, {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 }, // cmp r0,#0 -> Z ; beq
	{ "beq_nottak",{0x2801,0xD002},          2, {1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "bne_taken", {0x2801,0xD102},          2, {1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "bcs_taken", {0x2800,0xD202},          2, {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0x20000000 },
	{ "bgt_taken", {0x2900,0xDC02},          2, {0,5,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 }, // cmp r1,#0 -> gt ; bgt
	{ "ble_taken", {0x2900,0xDD02},          2, {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },

	// --- P2b: hi-reg, memory, PUSH/POP, LDM/STM, BX, BL --------------------
	// data scratch at JITT_DATA (pre-seeded 0x11111111,0x22222222,0x33333333,0x44444444)
	{ "hi_mov",    {0x4640},                 1, {0,0,0,0,0,0,0,0,0xcafef00d,0,0,0,0,0,0,0}, 0 }, // mov r0,r8
	{ "hi_add",    {0x4480},                 1, {7,0,0,0,0,0,0,0,10,0,0,0,0,0,0,0}, 0 },         // add r0,r8
	{ "hi_cmp",    {0x4590},                 1, {0,0,0,0,0,0,0,0,5,0,0,0,0,0,0,0}, 0 },          // cmp r0,r10 ; r0=0,r10=? r10=0
	{ "str_ldr_w", {0x6013,0x681C},          2, {0,0xabcd1234,JITT_DATA,0,0,0,0,0,0,0,0,0,0,0,0,0} }, // str r3,[r2] ; ldr r4,[r3]?? -> use r2
	{ "ldr_w",     {0x6810},                 1, {0,JITT_DATA,0,0,0,0,0,0,0,0,0,0,0,0,0,0} },       // ldr r0,[r2,#0]
	{ "ldrb",      {0x7810},                 1, {0,JITT_DATA,0,0,0,0,0,0,0,0,0,0,0,0,0,0} },       // ldrb r0,[r2,#0]
	{ "ldrh",      {0x8810},                 1, {0,JITT_DATA,0,0,0,0,0,0,0,0,0,0,0,0,0,0} },       // ldrh r0,[r2,#0]
	{ "str_w",     {0x6050,0x6810},          2, {0,JITT_DATA,0,0xdeadbeef,0,0,0,0,0,0,0,0,0,0,0,0} }, // str r0? 0x6050: str r0,[r2,#4]; then ldr r0,[r2,#4]
	{ "ldr_regoff",{0x5888},                 1, {0,JITT_DATA,4,0,0,0,0,0,0,0,0,0,0,0,0,0} },      // ldr r0,[r1,r2]
	{ "ldrsb",     {0x5688},                 1, {0,JITT_DATA,3,0,0,0,0,0,0,0,0,0,0,0,0,0} },      // ldrsb r0,[r1,r2]  (byte 0x44 -> +0x44)
	{ "ldr_pcrel", {0x4801},                 1, {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0} },             // ldr r0,[pc,#4]
	{ "ldr_sprel", {0x9802},                 1, {0,0,0,0,0,0,0,0,0,0,0,0,0,JITT_DATA,0,0} },     // ldr r0,[sp,#8]
	{ "str_sprel", {0x9200,0x9A00},          2, {0,0,0xfeedface,0,0,0,0,0,0,0,0,0,0,JITT_DATA2,0,0} }, // str r2,[sp,#0]; ldr r2,[sp,#0]
	{ "add_pc",    {0xA004},                 1, {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0} },             // add r0,pc,#16
	{ "add_sp",    {0xA810},                 1, {0,0,0,0,0,0,0,0,0,0,0,0,0,0x2000,0,0} },        // add r0,sp,#64
	{ "adj_sp_p",  {0xB004},                 1, {0,0,0,0,0,0,0,0,0,0,0,0,0,0x1000,0,0} },        // add sp,#16
	{ "adj_sp_m",  {0xB084},                 1, {0,0,0,0,0,0,0,0,0,0,0,0,0,0x1000,0,0} },        // sub sp,#16
	{ "push_pop",  {0xB407,0x2000,0xBC07},   3, {0xa,0xb,0xc,0,0,0,0,0,0,0,0,0,0,JITT_STACK,0,0} }, // push{r0-r2}; mov r0,#0; pop{r0-r2}
	{ "push_lr_pop_pc",{0xB500,0x46C0,0xBD00},3,{0,0,0,0,0,0,0,0,0,0,0,0,0,JITT_STACK,JITT_SCRATCH+9,0} }, // push{lr}; nop; pop{pc}
	{ "stmia_ldmia",{0xC10C,0xCC60},         2, {0,JITT_DATA2,0xdddd,0xeeee,JITT_DATA2,0,0,0,0,0,0,0,0,0,0,0} }, // stmia r1!,{r2,r3} ; ldmia r4!,{r5,r6}
	{ "bx_r3",     {0x4718},                 1, {0,0,0,JITT_SCRATCH+0x21,0,0,0,0,0,0,0,0,0,0,0,0} }, // bx r3 (thumb target)
	{ "bl_call",   {0xF000,0xF803},          2, {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0} },             // bl +6

	// --- ADDS Rd,Rs,#0 (a move that also clears C and V) and ADDS/SUBS Rd,Rs,#imm3 whose flags die at once ---
	{ "adds0_pos",  {0x1C08},                1, {0,5,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0x30000000 },        // adds r0,r1,#0: C and V were set
	{ "adds0_zero", {0x1C08},                1, {9,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0x30000000 },        // Z
	{ "adds0_neg",  {0x1C08},                1, {0,0x80000000,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0x30000000 },   // N
	{ "adds0_same", {0x1C09},                1, {0,0x80000001,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0x10000000 },   // adds r1,r1,#0
	{ "adds0_hi",   {0x1C3F},                1, {0,0,0,0x7fffffff,0,0,0,0,0,0,0,0,0,0,0,0}, 0x20000000 },   // adds r7,r7?  (rd 7, rs 7)
	{ "adds0_adc",  {0x1C08,0x4148},         2, {0,5,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0x20000000 },        // adds r0,r1,#0 ; adc r0,r1: C is 0 now
	{ "adds0_bcs",  {0x1C08,0xD202},         2, {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0x20000000 },        // C cleared: not taken
	{ "adds0_bvs",  {0x1C08,0xD602},         2, {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0x10000000 },        // V cleared: not taken
	{ "adds0_dead", {0x1C08,0x2800},         2, {0,5,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0x30000000 },        // flags die at the cmp
	{ "adds_imm3_dead", {0x1D48,0x2800},     2, {0,0x7ffffffe,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },        // adds r0,r1,#5 ; cmp r0,#0
	{ "subs_imm3_dead", {0x1F48,0x2800},     2, {0,0x80000000,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },        // subs r0,r1,#5 ; cmp r0,#0
	{ "adds_imm3_ov",   {0x1D48},            1, {0,0x7ffffffe,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },        // V live
	{ "subs_imm3_ov",   {0x1F48},            1, {0,0x80000000,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "adds_imm3_cy",   {0x1DC8},            1, {0,0xfffffffc,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },        // C live
	{ "subs_imm3_bor",  {0x1EC8},            1, {0,3,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	// sixteen in a row, so that what they save shows in the size (it is counted in cache lines): every flag but the last one's is dead
	{ "adds0_x16",      {X16(0x1C08)},      16, {0,7,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0x30000000 },
	{ "adds_imm3_x16",  {X16(0x1D40)},      16, {1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "subs_imm3_x16",  {X16(0x1F40)},      16, {1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },

	// --- count-down delay loops (emitSpinSkip()): SUBS r0,#k ; Bcc back to it ---
	{ "dly_ne_exit", {0x3801,0xD1FD}, 2, {5,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "dly_ne_last", {0x3801,0xD1FD}, 2, {1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "dly_ne_two", {0x3801,0xD1FD}, 2, {2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "dly_ne_long", {0x3801,0xD1FD}, 2, {100000,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "dly_ne_wrap0", {0x3801,0xD1FD}, 2, {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "dly_ne_odd", {0x3803,0xD1FD}, 2, {10,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "dly_ne_imm3", {0x1EC0,0xD1FD}, 2, {300,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "dly_cs_exit", {0x3803,0xD2FD}, 2, {9,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "dly_cs_rem", {0x3803,0xD2FD}, 2, {11,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "dly_cs_long", {0x3803,0xD2FD}, 2, {0x90000000,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "dly_gt_exit", {0x3802,0xDCFD}, 2, {7,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "dly_gt_even", {0x3802,0xDCFD}, 2, {8,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "dly_gt_long", {0x3801,0xDCFD}, 2, {0x7fffffff,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
	{ "dly_gt_neg", {0x3801,0xDCFD}, 2, {0x80000005,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, 0 },
};

// What the last run found, for a harness that reads the console's memory instead of sd:/jit.log: result per vector
// (1 pass, 2 fail, 3 skip) and the words each compiled to.
__attribute__((used)) int g_jitThumbPass, g_jitThumbFail, g_jitThumbSkip;
__attribute__((used)) u8  g_jitThumbResult[sizeof(kVecs) / sizeof(kVecs[0])];
__attribute__((used)) u16 g_jitThumbWords[sizeof(kVecs) / sizeof(kVecs[0])];

static void primeThumb(u32 pc)
{
	NDS_ARM7.instruction      = _MMU_read16<ARMCPU_ARM7, MMU_AT_CODE>(pc & ~1u);
	NDS_ARM7.instruct_adr     = pc;
	NDS_ARM7.next_instruction = pc + 2;
	NDS_ARM7.R[15]            = pc + 4;
}

static void loadState(const ThumbVec& v)
{
	for (int i = 0; i < 16; i++) NDS_ARM7.R[i] = v.r[i];
	NDS_ARM7.CPSR.val = v.cpsr;
	NDS_ARM7.CPSR.bits.T = 1;
	NDS_ARM7.CPSR.bits.mode = SYS;
}

int jitThumbSelfTest()
{
	// The ARM7 slot is allocated lazily (F1) -- make sure it exists.
	if (!jitEnsureArm7()) { printf("[jit] thumb selftest: no profile\n"); return -1; }

	FILE* f = fopen("sd:/jit.log", "a");
	int pass = 0, fail = 0, skip = 0;

	for (const ThumbVec& v : kVecs) {
		const int vi = (int)(&v - kVecs);
		// stage code + a branch terminator past the real instructions
		for (int j = 0; j < v.nreal; j++)
			_MMU_write16<ARMCPU_ARM7>(JITT_SCRATCH + j * 2, v.code[j]);
		_MMU_write16<ARMCPU_ARM7>(JITT_SCRATCH + v.nreal * 2, 0xE000); // B +0: an ordinary branch ends the trace, and is run by the interpreter too (a SWI is compiled and run now)

		// (re)seed data scratch so both runs start from the same memory
		for (int k = 0; k < 8; k++) {
			_MMU_write32<ARMCPU_ARM7>(JITT_DATA  + k * 4, 0x11111111u * (k + 1));
			_MMU_write32<ARMCPU_ARM7>(JITT_DATA2 + k * 4, 0xA0000000u | k);
		}

		// ---- JIT ----
		jitCacheArm7.flushCache();
		BasicBlock* b = jitCompileTrace(JITT_SCRATCH, jitCacheArm7, *jitProfile[JIT_ARM7], /*thumb=*/true);
		g_jitThumbWords[vi] = (u16)(jitCacheArm7.getArenaOffset() / 4);
		if (!b || !b->execute) {
			if (f) fprintf(f, "[jit] thumb %-12s SKIP (not compiled)\n", v.name);
			skip++;
			g_jitThumbResult[vi] = 3;
			continue;
		}
		loadState(v);
		NDS_ARM7.R[15] = JITT_SCRATCH + 4;
		jit_cpu_state st = { &NDS_ARM7.R[0], &NDS_ARM7.CPSR.val, nullptr };
		JITResult r; memset(&r, 0, sizeof r);
		ExecuteJITTrace(b->execute, &r, &st, 0);   // 0 == fixed JIT_YIELD_NUMBER quota
		u32 jR[16]; memcpy(jR, NDS_ARM7.R, sizeof jR);
		u32 jCPSR = NDS_ARM7.CPSR.val;

		// ---- interpreter reference: same number of steps the JIT actually ran ----
		const int steps = (int)r.instructions;   // (the terminator branch counts: straight-line vectors run one past nreal)
		loadState(v);
		primeThumb(JITT_SCRATCH);
		for (int k = 0; k < steps; k++) armcpu_exec<ARMCPU_ARM7>();
		u32 iR[16];   memcpy(iR, NDS_ARM7.R, sizeof iR);
		u32 iCPSR   = NDS_ARM7.CPSR.val;
		// after armcpu_exec the *next* instruction to run sits in instruct_adr
		// (next_instruction is one further along, already prefetched)
		u32 iNext   = NDS_ARM7.instruct_adr;

		// ---- compare ----
		char detail[192]; detail[0] = 0; size_t dl = 0;
		bool ok = true;
		for (int i = 0; i < 15; i++) {
			if (jR[i] != iR[i]) {
				ok = false;
				dl += snprintf(detail + dl, sizeof detail - dl, " R%d j=%08x i=%08x", i, jR[i], iR[i]);
			}
		}
		if ((jCPSR & 0xF0000000u) != (iCPSR & 0xF0000000u)) {
			ok = false;
			dl += snprintf(detail + dl, sizeof detail - dl, " NZCV j=%x i=%x", jCPSR >> 28, iCPSR >> 28);
		}
		// resume PC (interpreter ran the same number of steps the JIT did)
		if (r.nextPC != iNext) {
			ok = false;
			dl += snprintf(detail + dl, sizeof detail - dl, " PC j=%08x i=%08x", r.nextPC, iNext);
		}

		if (ok) pass++; else fail++;
		g_jitThumbResult[vi] = ok ? 1 : 2;
		if (f) fprintf(f, "[jit] thumb %-12s %-4s words=%u ins=%u/%u bail=%u%s\n",
		               v.name, ok ? "PASS" : "FAIL", (unsigned)g_jitThumbWords[vi],
		               (unsigned)r.instructions, (unsigned)v.nreal, (unsigned)r.bailedOut, detail);
	}

	// ARM delay loops: SUBS r0,r0,#k ; B<cond> back to it.
	static const struct { const char* name; u32 sub, br, r0; } kArmVecs[] = {
		{ "a_ne_exit", 0xE2500001, 0x1AFFFFFD, 5 },        { "a_ne_one",  0xE2500001, 0x1AFFFFFD, 1 },
		{ "a_ne_long", 0xE2500001, 0x1AFFFFFD, 100000 },   { "a_ne_wrap0",0xE2500001, 0x1AFFFFFD, 0 },
		{ "a_ne_rot",  0xE2500C01, 0x1AFFFFFD, 0x10000 },  { "a_cs_rem",  0xE2500003, 0x2AFFFFFD, 11 },
		{ "a_cs_long", 0xE2500003, 0x2AFFFFFD, 0x90000000u }, { "a_gt_even", 0xE2500002, 0xCAFFFFFD, 8 },
		{ "a_gt_long", 0xE2500001, 0xCAFFFFFD, 0x7fffffff },
	};
	for (const auto& v : kArmVecs) {
		_MMU_write32<ARMCPU_ARM7>(JITT_SCRATCH, v.sub);
		_MMU_write32<ARMCPU_ARM7>(JITT_SCRATCH + 4, v.br);
		_MMU_write32<ARMCPU_ARM7>(JITT_SCRATCH + 8, 0xEAFFFFFF);   // B +0
		auto loadArm = [&]() {
			memset(NDS_ARM7.R, 0, sizeof NDS_ARM7.R);
			NDS_ARM7.R[0] = v.r0;
			NDS_ARM7.CPSR.val = 0;
			NDS_ARM7.CPSR.bits.mode = SYS;
		};
		jitCacheArm7.flushCache();
		BasicBlock* b = jitCompileTrace(JITT_SCRATCH, jitCacheArm7, *jitProfile[JIT_ARM7], /*thumb=*/false);
		if (!b || !b->execute) { skip++; continue; }
		loadArm();
		NDS_ARM7.R[15] = JITT_SCRATCH + 8;
		jit_cpu_state st = { &NDS_ARM7.R[0], &NDS_ARM7.CPSR.val, nullptr };
		JITResult r; memset(&r, 0, sizeof r);
		ExecuteJITTrace(b->execute, &r, &st, 0);
		const u32 jR0 = NDS_ARM7.R[0], jCPSR = NDS_ARM7.CPSR.val;
		loadArm();
		NDS_ARM7.instruction      = _MMU_read32<ARMCPU_ARM7, MMU_AT_CODE>(JITT_SCRATCH);
		NDS_ARM7.instruct_adr     = JITT_SCRATCH;
		NDS_ARM7.next_instruction = JITT_SCRATCH + 4;
		NDS_ARM7.R[15]            = JITT_SCRATCH + 8;
		for (u32 k = 0; k < r.instructions; k++) armcpu_exec<ARMCPU_ARM7>();
		const bool ok = jR0 == NDS_ARM7.R[0] && (jCPSR >> 28) == (NDS_ARM7.CPSR.val >> 28) && r.nextPC == NDS_ARM7.instruct_adr;
		if (ok) pass++; else fail++;
		if (f) fprintf(f, "[jit] arm %-12s %-4s ins=%u r0 j=%08x i=%08x NZCV j=%x i=%x PC j=%08x i=%08x\n", v.name,
		               ok ? "PASS" : "FAIL", (unsigned)r.instructions, (unsigned)jR0, (unsigned)NDS_ARM7.R[0],
		               (unsigned)(jCPSR >> 28), (unsigned)(NDS_ARM7.CPSR.val >> 28), (unsigned)r.nextPC, (unsigned)NDS_ARM7.instruct_adr);
	}

	// The divider / sqrt result must be there before the event that ends the busy state: a chain runs on
	// without it, and games read the result after enough cycles without asking for the busy bit.
	_MMU_write32<ARMCPU_ARM9>(0x04000280, 0);
	_MMU_write32<ARMCPU_ARM9>(0x04000290, (u32)-1000);
	_MMU_write32<ARMCPU_ARM9>(0x04000298, 7);
	_MMU_write32<ARMCPU_ARM9>(0x0400029C, 0);
	_MMU_write32<ARMCPU_ARM9>(0x040002B0, 0);
	_MMU_write32<ARMCPU_ARM9>(0x040002B8, 144);
	const s32 quot = (s32)_MMU_read32<ARMCPU_ARM9>(0x040002A0), rem = (s32)_MMU_read32<ARMCPU_ARM9>(0x040002A8);
	const u32 root = _MMU_read32<ARMCPU_ARM9>(0x040002B4);
	const bool busy = (_MMU_read32<ARMCPU_ARM9>(0x04000280) & _MMU_read32<ARMCPU_ARM9>(0x040002B0) & 0x8000) != 0;
	const bool mathOk = quot == -142 && rem == -6 && root == 12 && busy;
	if (mathOk) pass++; else fail++;
	if (f) fprintf(f, "[jit] div/sqrt     %s quot=%d rem=%d root=%u busy=%d\n", mathOk ? "PASS" : "FAIL", (int)quot, (int)rem, (unsigned)root, (int)busy);

	if (f) {
		fprintf(f, "[jit] thumb selftest: %d pass, %d fail, %d skip\n", pass, fail, skip);
		fclose(f);
	}
	printf("[jit] thumb selftest: %d pass, %d fail, %d skip\n", pass, fail, skip);
	g_jitThumbPass = pass; g_jitThumbFail = fail; g_jitThumbSkip = skip;
	return fail;
}

#endif // DIIS_JIT && DIIS_JIT_SELFTEST

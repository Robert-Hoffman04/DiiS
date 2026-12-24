/****************************************************************************
 * DiiS ARM7 / ARM9 JIT
 *
 * jit_differential.cpp  -- see jit_differential.h
 ***************************************************************************/

#include "jit_differential.h"

#if defined(DIIS_JIT) && defined(JIT_DIFFERENTIAL_TESTING)

#include "jit.h"
#include "../armcpu.h"
#include "../cp15.h"
#include "../MMU.h"
#include "../NDSSystem.h"
#include <string.h>
#include <stdio.h>
#include <stddef.h>

namespace {

enum Mode { OFF, REAL, REPLAY };
Mode s_mode = OFF;
int  s_proc = 0;
u32  s_depth = 0;        // inside a real access: nested ones are the device's own
u32  s_insns = 0;

// ---- RAM journal ----------------------------------------------------------
struct Cell { u8* p; u32 addr; u8 val; };
struct Journal { u32 n; bool overflow; Cell c[32768]; };
Journal s_jit, s_int;
Journal* s_j = &s_jit;
u8 s_seenJit[32768], s_seenInt[32768];   // the interpreter's final bytes for both cell lists

// ---- events: accesses outside RAM -----------------------------------------
struct Event { u32 addr, val; u8 size, write; };
enum { EV_MAX = 8192 };
Event s_ev[EV_MAX];
u32  s_evN = 0, s_evPos = 0;
bool s_evOverflow = false, s_evBad = false, s_remap = false;
char s_evMsg[128];

// ---- state in front of the dispatch ---------------------------------------
struct Shadow { u32 ime, ie, iff; };
armcpu_t s_cpu0;
armcp15_t s_cp15;
struct Dtcm { u32 w, r, mask, odd; } s_dtcm0;
Dtcm dtcmGet() { return { MMU.DTCMRegion, MMU.DTCMReadRegion, MMU.DTCMMask, MMU.DTCMOdd }; }
void dtcmSet(const Dtcm& d) { MMU.DTCMRegion = d.w; MMU.DTCMReadRegion = d.r; MMU.DTCMMask = d.mask; MMU.DTCMOdd = d.odd; }
Shadow s_irq0, s_irq;    // the replay's IME / IE / IF
bool   s_irqTouched = false;

// ---- I/O shortcuts --------------------------------------------------------
struct IoState {
	u32 ime[2], ie[2], iff[2]; u8 resched; u32 wait[2];
	BOOL divRunning; s64 divResult, divMod; u32 divCnt; u64 divCycles;
	BOOL sqrtRunning; u32 sqrtResult, sqrtCnt; u64 sqrtCycles;
	u8 io[0x100], gx[0x1D0];
};
struct GxRec { u32 port, val; };
enum { GX_OFF, GX_RECORD, GX_BOTH };
int   s_gx = GX_OFF;
GxRec s_gxRec[2][32];
u32   s_gxN[2];
struct Fast { bool active, check; int proc; u32 addr, n, size; u32 vals[16]; } s_fast;
IoState s_ioWant, s_ioHave;

struct Counters {
	const char* tag;
	u64 dispatches, compared, insns;
	u64 skipGba, skipOverflow, skipRemap, notRun;
	u64 reads, writes, fastReads, fastWrites;
	u64 mismatches, irqMissed, cycDrift, cycSum;
	u32 cycMax, logged, lastPc;
	u64 lastReport;
};
Counters s_cnt[2] = { { "diff9" }, { "diff" } };
const u32 MAX_LOGS = 200;

armcpu_t& cpuOf(int proc) { return proc == ARMCPU_ARM9 ? NDS_ARM9 : NDS_ARM7; }

// Host byte behind a RAM address of the core, or null: same decode order as
// _MMU_write* (MMU.h).
u8* ramCell(int proc, u32 adr, bool write = true)
{
	if (proc == ARMCPU_ARM9) {
		if (write ? MMU_inDTCM_W(adr) : MMU_inDTCM_R(adr)) return &MMU.ARM9_DTCM[adr & 0x3FFF];
		if ((adr & 0x0F000000) == 0x02000000)   return &MMU.MAIN_MEM[adr & _MMU_MAIN_MEM_MASK];
		if (adr < 0x02000000)                   return &MMU.ARM9_ITCM[adr & 0x7FFF];
	} else if ((adr & 0x0F000000) == 0x02000000) return &MMU.MAIN_MEM[adr & _MMU_MAIN_MEM_MASK];
	if ((adr >> 24) == 0x03) return &MMU.MMU_MEM[proc][adr >> 20][adr & MMU.MMU_MASK[proc][adr >> 20]];
	return nullptr;
}
// Read without side effects and without a log entry: RAM, and the BIOS.
bool isMemory(int proc, u32 adr)
{
	return (proc == ARMCPU_ARM7 && adr < 0x02000000) || (adr >> 16) == 0xFFFF || ramCell(proc, adr, false) != nullptr;
}

u32 mmuRead(int proc, u32 addr, u32 size)
{
	return size == 1 ? _MMU_read08(proc, MMU_AT_DATA, addr) : size == 2 ? _MMU_read16(proc, MMU_AT_DATA, addr)
	                 : _MMU_read32(proc, MMU_AT_DATA, addr);
}
void mmuWrite(int proc, u32 addr, u32 val, u32 size)
{
	if (size == 1)      _MMU_write08(proc, MMU_AT_DATA, addr, (u8)val);
	else if (size == 2) _MMU_write16(proc, MMU_AT_DATA, addr, (u16)val);
	else                _MMU_write32(proc, MMU_AT_DATA, addr, val);
}
u32 sized(u32 v, u32 size) { return size == 4 ? v : v & ((1u << (8 * size)) - 1); }

void logEvent(u32 addr, u32 val, u32 size, bool write)
{
	if (write && (addr & ~0xFu) == 0x04000240u) s_remap = true;   // VRAMCNT / WRAMCNT
	if (s_evN >= EV_MAX) { s_evOverflow = true; return; }
	s_ev[s_evN++] = { addr, sized(val, size), (u8)size, (u8)write };
}

void badEvent(const char* what, u32 addr, u32 val, u32 size)
{
	if (s_evBad) return;
	s_evBad = true;
	const Event e = s_evPos < s_evN ? s_ev[s_evPos] : Event{};
	snprintf(s_evMsg, sizeof s_evMsg, " IO%u i=%s%u %08x:%08x j=%s%u %08x:%08x at %08x", (unsigned)s_evPos, what, (unsigned)size, (unsigned)addr, (unsigned)val,
	         s_evPos < s_evN ? (e.write ? "W" : "R") : "none", (unsigned)e.size, (unsigned)e.addr, (unsigned)e.val, (unsigned)cpuOf(s_proc).instruct_adr);
}

u32 replayRead(u32 addr, u32 size)
{
	if (s_evPos < s_evN) {
		const Event& e = s_ev[s_evPos];
		if (!e.write && e.addr == addr && e.size == size) { s_evPos++; return e.val; }
	}
	// A poll loop the JIT fast-forwards (emitSpinSkip()) read once for many turns.
	if (s_evPos) {
		const Event& e = s_ev[s_evPos - 1];
		if (!e.write && e.addr == addr && e.size == size) return e.val;
	}
	badEvent("R", addr, 0, size);
	return 0;
}

void replayWrite(u32 addr, u32 val, u32 size)
{
	val = sized(val, size);
	// The interpreter's STMDB / STMDA write from the top down, compiled code upwards:
	// take the store from anywhere in the log's run of word stores.
	if (size == 4)
		for (u32 k = s_evPos; k < s_evN && k < s_evPos + 16 && s_ev[k].write && s_ev[k].size == 4; k++)
			if (s_ev[k].addr == addr && s_ev[k].val == val) {
				const Event hit = s_ev[k];
				for (; k > s_evPos; k--) s_ev[k] = s_ev[k - 1];
				s_ev[k] = hit;
				break;
			}
	const Event* e = s_evPos < s_evN ? &s_ev[s_evPos] : nullptr;
	if (!e || !e->write || e->addr != addr || e->size != size || e->val != val) { badEvent("W", addr, val, size); return; }
	s_evPos++;
	const u32 off = addr - 0x04000208u;
	if (off < 0x10) {
		const u32 sh = 8 * (addr & 3), m = (size == 4 ? ~0u : ((1u << (8 * size)) - 1)) << sh, v = val << sh;
		if (off < 4)       s_irq.ime = (s_irq.ime & ~m) | (v & 1);
		else if (off < 8)  return;
		else if (off < 12) s_irq.ie = (s_irq.ie & ~m) | v;
		else               s_irq.iff &= ~v;
		s_irqTouched = true;
	}
}

// The live mode's own bank slots are only written on a mode switch: fill them, the
// two sides needn't have switched the same way.
void syncBank(armcpu_t& c)
{
	switch (c.CPSR.bits.mode) {
		case USR: case SYS: c.R13_usr = c.R[13]; c.R14_usr = c.R[14]; break;
		case FIQ: c.R13_fiq = c.R[13]; c.R14_fiq = c.R[14]; c.SPSR_fiq = c.SPSR; break;
		case IRQ: c.R13_irq = c.R[13]; c.R14_irq = c.R[14]; c.SPSR_irq = c.SPSR; break;
		case SVC: c.R13_svc = c.R[13]; c.R14_svc = c.R[14]; c.SPSR_svc = c.SPSR; break;
		case ABT: c.R13_abt = c.R[13]; c.R14_abt = c.R[14]; c.SPSR_abt = c.SPSR; break;
		case UND: c.R13_und = c.R[13]; c.R14_und = c.R[14]; c.SPSR_und = c.SPSR; break;
	}
}

void ioCapture(IoState& s)
{
	memset(&s, 0, sizeof s);
	for (int i = 0; i < 2; i++) { s.ime[i] = MMU.reg_IME[i]; s.ie[i] = MMU.reg_IE[i]; s.iff[i] = MMU.reg_IF[i]; s.wait[i] = cpuOf(i).waitIRQ; }
	s.resched = *NDS_RescheduleFlagPtr();
	s.divRunning = MMU.divRunning; s.divResult = MMU.divResult; s.divMod = MMU.divMod; s.divCnt = MMU.divCnt; s.divCycles = MMU.divCycles;
	s.sqrtRunning = MMU.sqrtRunning; s.sqrtResult = MMU.sqrtResult; s.sqrtCnt = MMU.sqrtCnt; s.sqrtCycles = MMU.sqrtCycles;
	memcpy(s.io, MMU.ARM9_REG + 0x200, sizeof s.io);
	memcpy(s.gx, MMU.ARM9_REG + 0x400, sizeof s.gx);
}
void ioRestore(const IoState& s)
{
	for (int i = 0; i < 2; i++) { MMU.reg_IME[i] = s.ime[i]; MMU.reg_IE[i] = s.ie[i]; MMU.reg_IF[i] = s.iff[i]; cpuOf(i).waitIRQ = s.wait[i]; }
	*NDS_RescheduleFlagPtr() = s.resched != 0;
	MMU.divRunning = s.divRunning; MMU.divResult = s.divResult; MMU.divMod = s.divMod; MMU.divCnt = s.divCnt; MMU.divCycles = s.divCycles;
	MMU.sqrtRunning = s.sqrtRunning; MMU.sqrtResult = s.sqrtResult; MMU.sqrtCnt = s.sqrtCnt; MMU.sqrtCycles = s.sqrtCycles;
	memcpy(MMU.ARM9_REG + 0x200, s.io, sizeof s.io);
	memcpy(MMU.ARM9_REG + 0x400, s.gx, sizeof s.gx);
}

void logLine(Counters& C, const char* kind, u32 pc, const char* text)
{
	C.mismatches++;
	if (C.logged >= MAX_LOGS) return;
	C.logged++;
	FILE* f = fopen("sd:/jit.log", "a");
	if (f) { fprintf(f, "[jit] %s %s @%08x%s\n", C.tag, kind, (unsigned)pc, text); fclose(f); }
}

void report(Counters& C)
{
	C.lastReport = C.dispatches;
	FILE* f = fopen("sd:/jit.log", "a");
	if (!f) return;
	fprintf(f, "[jit] %s alive: dispatches=%llu compared=%llu mismatches=%llu insns=%llu | skipped: overflow=%llu remap=%llu gba=%llu notrun=%llu"
	           " | io reads=%llu writes=%llu shortcut reads=%llu writes=%llu | irqMissed=%llu cycDrift=%llu (sum=%llu max=%u)\n",
	        C.tag, (unsigned long long)C.dispatches, (unsigned long long)C.compared, (unsigned long long)C.mismatches, (unsigned long long)C.insns,
	        (unsigned long long)C.skipOverflow, (unsigned long long)C.skipRemap, (unsigned long long)C.skipGba, (unsigned long long)C.notRun,
	        (unsigned long long)C.reads, (unsigned long long)C.writes, (unsigned long long)C.fastReads, (unsigned long long)C.fastWrites,
	        (unsigned long long)C.irqMissed, (unsigned long long)C.cycDrift, (unsigned long long)C.cycSum, (unsigned)C.cycMax);
	fclose(f);
}

} // namespace

// ===========================================================================
// Hooks
// ===========================================================================
void jitDiffJournalNote(int proc, u32 addr, u32 size)
{
	if (s_mode == OFF || proc != s_proc) return;
	Journal& j = *s_j;
	for (u32 i = 0; i < size; i++) {
		u8* p = ramCell(proc, addr + i);
		if (!p) continue;
		if (j.n >= sizeof j.c / sizeof j.c[0]) { j.overflow = true; return; }
		j.c[j.n++] = { p, addr + i, *p };
	}
}

bool jitDiffRead(int proc, u32 addr, u32 size, u32* val)
{
	if (s_mode == OFF || proc != s_proc || s_depth || isMemory(proc, addr)) return false;
	if (s_mode == REPLAY) { *val = replayRead(addr, size); return true; }
	s_depth++;
	*val = mmuRead(proc, addr, size);
	s_depth--;
	logEvent(addr, *val, size, false);
	return true;
}

bool jitDiffWrite(int proc, u32 addr, u32 val, u32 size)
{
	if (s_mode == OFF || proc != s_proc || s_depth) return true;
	if (ramCell(proc, addr)) { jitDiffJournalNote(proc, addr, size); return true; }
	if (s_mode == REPLAY) { replayWrite(addr, val, size); return false; }
	logEvent(addr, val, size, true);
	s_depth++;
	mmuWrite(proc, addr, val, size);
	s_depth--;
	return false;
}

bool jitDiffGx(u32 port, u32 val)
{
	if (s_gx == GX_OFF) return false;
	const int k = s_gx == GX_RECORD ? 0 : 1;
	if (s_gxN[k] < 32) s_gxRec[k][s_gxN[k]] = { port, val };
	s_gxN[k]++;
	return s_gx == GX_RECORD;
}

void jitDiffFastRead(int proc, u32 addr, u32 val, u32 size)
{
	if (s_mode != REAL || proc != s_proc || s_depth) return;
	Counters& C = s_cnt[proc];
	val = sized(val, size);
	if (addr != 0x04100010u) {                              // (the card port has no second read)
		s_depth++;
		const u32 want = sized(mmuRead(proc, addr, size), size);
		s_depth--;
		if (want != val) {
			char d[80]; snprintf(d, sizeof d, " read%u %08x j=%08x i=%08x", (unsigned)size, (unsigned)addr, (unsigned)val, (unsigned)want);
			logLine(C, "IO-DIFF", s_cpu0.instruct_adr, d);
		}
	}
	C.fastReads++;
	logEvent(addr, val, size, false);
}

void jitDiffFastBegin(int proc, u32 addr, const u32* vals, u32 n, u32 size)
{
	jitDiffFastCancel();                                    // a thunk that went on to a C call instead
	s_fast.active = s_mode == REAL && proc == s_proc && !s_depth;
	if (!s_fast.active) return;
	s_fast.proc = proc; s_fast.addr = addr; s_fast.n = n; s_fast.size = size;
	memcpy(s_fast.vals, vals, 4 * n);
	// Only what IoState covers can run dry; the rest (ARM7 SPI) is just logged.
	const u32 off = addr - 0x04000000u;
	s_fast.check = off - 0x208u < 0x10u || (proc == ARMCPU_ARM9 && (off - 0x280u < 0x40u || off - 0x400u < 0x1D0u));
	s_depth++;
	if (!s_fast.check) return;
	IoState before;
	ioCapture(before);
	s_gx = GX_RECORD; s_gxN[0] = s_gxN[1] = 0;
	for (u32 i = 0; i < n; i++) mmuWrite(proc, addr + 4 * i, vals[i], size);
	ioCapture(s_ioWant);
	ioRestore(before);
	s_gx = GX_BOTH;
}

void jitDiffFastCancel()
{
	if (!s_fast.active) return;
	s_fast.active = false;
	s_gx = GX_OFF;
	s_depth--;
}

void jitDiffFastEnd()
{
	if (!s_fast.active) return;
	jitDiffFastCancel();
	Counters& C = s_cnt[s_fast.proc];
	if (s_fast.check) {
		ioCapture(s_ioHave);
		// (the dry run executed no geometry command: only the port words compare)
		if (s_fast.addr - 0x04000400u < 0x1D0u) memcpy(&s_ioWant, &s_ioHave, offsetof(IoState, gx));
		const bool gx = s_gxN[0] != s_gxN[1] || memcmp(s_gxRec[0], s_gxRec[1], sizeof(GxRec) * (s_gxN[0] < 32 ? s_gxN[0] : 32));
		if (gx || memcmp(&s_ioWant, &s_ioHave, sizeof s_ioWant)) {
			u32 k = 0;
			while (k < sizeof s_ioWant && ((u8*)&s_ioWant)[k] == ((u8*)&s_ioHave)[k]) k++;
			char d[120]; snprintf(d, sizeof d, " write%u %08x:%08x n=%u %s state byte %x", (unsigned)s_fast.size, (unsigned)s_fast.addr,
			                      (unsigned)s_fast.vals[0], (unsigned)s_fast.n, gx ? "GX commands" : "", (unsigned)k);
			logLine(C, "IO-DIFF", s_cpu0.instruct_adr, d);
		}
	}
	C.fastWrites++;
	for (u32 i = 0; i < s_fast.n; i++) logEvent(s_fast.addr + 4 * i, s_fast.vals[i], s_fast.size, true);
}

void jitDiffThunkRead9(u32 addr, u32 val, u32 size)  { jitDiffFastRead(ARMCPU_ARM9, addr, val, size); }
void jitDiffThunkBegin9(u32 addr, u32 val, u32 size) { jitDiffFastBegin(ARMCPU_ARM9, addr, &val, 1, size); }

// ===========================================================================
// The bracket
// ===========================================================================
void jitDiffRan(u32 instructions) { s_insns += instructions; }

void jitDiffBegin(int proc)
{
	s_cnt[proc].dispatches++;
	s_insns = 0;
	if (MMU.isGBA) return;
	s_cpu0  = cpuOf(proc);
	s_cp15  = *(armcp15_t*)NDS_ARM9.coproc[15];
	s_dtcm0 = dtcmGet();
	s_irq0  = { MMU.reg_IME[proc], MMU.reg_IE[proc], MMU.reg_IF[proc] };
	s_jit.n = 0; s_jit.overflow = false;
	s_evN = 0; s_evOverflow = s_remap = false;
	s_j = &s_jit;
	s_proc = proc;
	s_mode = REAL;
}

void jitDiffEnd(int proc, u32 cycles)
{
	Counters& C = s_cnt[proc];
	s_mode = OFF;
	if (C.dispatches - C.lastReport >= 100000) report(C);
	if (MMU.isGBA)                    { C.skipGba++; return; }
	if (!s_insns)                     { C.notRun++; return; }
	if (s_jit.overflow || s_evOverflow) { C.skipOverflow++; return; }
	if (s_remap)                      { C.skipRemap++; return; }

	// ---- keep the JIT's state, go back to the one before the dispatch ----
	armcpu_t& cpu = cpuOf(proc);
	const armcpu_t  cpuJ  = cpu;
	armcpu_t cmpJ = cpu; syncBank(cmpJ);
	const armcp15_t cp15J = *(armcp15_t*)NDS_ARM9.coproc[15];
	const Dtcm dtcmJ    = dtcmGet();
	const bool reschedJ = *NDS_RescheduleFlagPtr();
	for (u32 i = s_jit.n; i-- > 0; ) { Cell& c = s_jit.c[i]; const u8 v = *c.p; *c.p = c.val; c.val = v; }
	cpu = s_cpu0;
	*(armcp15_t*)NDS_ARM9.coproc[15] = s_cp15;
	dtcmSet(s_dtcm0);

	// ---- the interpreter, the same number of instructions ----
	const u32  pc0   = s_cpu0.instruct_adr;
	{
		const bool t = cpu.CPSR.bits.T != 0;
		cpu.instruction      = t ? _MMU_read16(proc, MMU_AT_CODE, pc0 & ~1u) : _MMU_read32(proc, MMU_AT_CODE, pc0 & ~3u);
		cpu.next_instruction = pc0 + (t ? 2 : 4);
		cpu.R[15]            = pc0 + (t ? 4 : 8);
	}
	s_int.n = 0; s_int.overflow = false;
	s_j = &s_int;
	s_evPos = 0; s_evBad = false; s_evMsg[0] = 0;
	s_irq = s_irq0; s_irqTouched = false;
	s_mode = REPLAY;
	enum { TRAIL = 24 };
	static u32 trailPc[TRAIL], trailOp[TRAIL];
	u32 n = 0, iCycles = 0, missedAt = 0;
	bool missed = false;
	while (n < s_insns && !cpu.waitIRQ && !s_evBad) {
		trailPc[n % TRAIL] = cpu.instruct_adr; trailOp[n % TRAIL] = cpu.instruction;
		const u32 at = cpu.instruct_adr, iBefore = cpu.CPSR.bits.I;
		iCycles += proc == ARMCPU_ARM9 ? armcpu_exec<ARMCPU_ARM9>() : armcpu_exec<ARMCPU_ARM7>();
		n++;
		if ((s_irqTouched || (iBefore && !cpu.CPSR.bits.I)) && n < s_insns &&
		    !cpu.CPSR.bits.I && s_irq.ime && (s_irq.ie & s_irq.iff) && !missed) { missed = true; missedAt = at; }
		s_irqTouched = false;
	}
	s_mode = OFF;
	armcpu_t cpuI = cpu; syncBank(cpuI);

	// ---- back to the JIT's state ----
	for (u32 i = 0; i < s_jit.n; i++) s_seenJit[i] = *s_jit.c[i].p;
	for (u32 i = 0; i < s_int.n; i++) s_seenInt[i] = *s_int.c[i].p;
	for (u32 i = s_int.n; i-- > 0; ) *s_int.c[i].p = s_int.c[i].val;
	for (u32 i = 0; i < s_jit.n; i++) *s_jit.c[i].p = s_jit.c[i].val;
	cpu = cpuJ;
	*(armcp15_t*)NDS_ARM9.coproc[15] = cp15J;
	dtcmSet(dtcmJ);
	*NDS_RescheduleFlagPtr() = reschedJ;
	if (s_int.overflow) { C.skipOverflow++; return; }

	// ---- compare ----
	C.compared++;
	C.insns += s_insns;
	C.reads  += s_evN;
	for (u32 i = 0; i < s_evN; i++) if (s_ev[i].write) { C.reads--; C.writes++; }
	char d[400]; size_t k = 0; d[0] = 0;
	#define ADD(...) do { if (k < sizeof d - 1) k += snprintf(d + k, sizeof d - k, __VA_ARGS__); } while (0)
	if (s_evBad)                 ADD("%s", s_evMsg);
	else if (n != s_insns)       ADD(" halted after %u", (unsigned)n);
	else if (s_evPos != s_evN)   ADD(" IO %u of %u replayed", (unsigned)s_evPos, (unsigned)s_evN);
	for (int i = 0; i < 15; i++)
		if (cpuJ.R[i] != cpuI.R[i]) ADD(" R%d j=%08x i=%08x", i, (unsigned)cpuJ.R[i], (unsigned)cpuI.R[i]);
	if (cpuJ.CPSR.val != cpuI.CPSR.val) ADD(" CPSR j=%08x i=%08x", (unsigned)cpuJ.CPSR.val, (unsigned)cpuI.CPSR.val);
	if (cpuJ.SPSR.val != cpuI.SPSR.val) ADD(" SPSR j=%08x i=%08x", (unsigned)cpuJ.SPSR.val, (unsigned)cpuI.SPSR.val);
	for (u32 i = 0; i < (offsetof(armcpu_t, coproc) - offsetof(armcpu_t, R13_usr)) / 4; i++) {
		const u32 a = (&cmpJ.R13_usr)[i], b = (&cpuI.R13_usr)[i];
		if (a != b) ADD(" bank%u j=%08x i=%08x", (unsigned)i, (unsigned)a, (unsigned)b);
	}
	if (cpuJ.instruct_adr != cpuI.instruct_adr) ADD(" PC j=%08x i=%08x", (unsigned)cpuJ.instruct_adr, (unsigned)cpuI.instruct_adr);
	if (cpuJ.waitIRQ != cpuI.waitIRQ || cpuJ.wirq != cpuI.wirq) ADD(" halt j=%d%d i=%d%d", cpuJ.waitIRQ, cpuJ.wirq, cpuI.waitIRQ, cpuI.wirq);
	for (int side = 0; side < 2; side++) {
		const Journal& j = side ? s_int : s_jit;
		const u8* seen = side ? s_seenInt : s_seenJit;
		for (u32 i = 0; i < j.n; i++)
			if (*j.c[i].p != seen[i]) { ADD(" [%08x] j=%02x i=%02x", (unsigned)j.c[i].addr, *j.c[i].p, seen[i]); break; }
	}
	#undef ADD
	if (missed) {
		if (C.irqMissed++ < 20) {
			FILE* f = fopen("sd:/jit.log", "a");
			if (f) { fprintf(f, "[jit] %s irq missed in the run @%08x at %08x\n", C.tag, (unsigned)pc0, (unsigned)missedAt); fclose(f); }
		}
	}
	if (cycles != iCycles) {
		const u32 drift = cycles > iCycles ? cycles - iCycles : iCycles - cycles;
		C.cycDrift++; C.cycSum += drift;
		if (drift > C.cycMax) C.cycMax = drift;
	}
	if (d[0]) {
		char head[440]; snprintf(head, sizeof head, " %s ins=%u:%s", s_cpu0.CPSR.bits.T ? "T" : "A", (unsigned)s_insns, d);
		const bool log = C.logged < MAX_LOGS && C.lastPc != pc0;
		logLine(C, "DIFF", pc0, head);
		C.lastPc = pc0;
		FILE* f = log ? fopen("sd:/jit.log", "a") : nullptr;
		if (f) {
			fprintf(f, "[jit]   trail:");
			for (u32 i = n > TRAIL ? n - TRAIL : 0; i < n; i++) fprintf(f, " [%08x]%08x", (unsigned)trailPc[i % TRAIL], (unsigned)trailOp[i % TRAIL]);
			fprintf(f, "\n");
			fclose(f);
		}
	}
}

#endif // DIIS_JIT && JIT_DIFFERENTIAL_TESTING

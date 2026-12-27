/****************************************************************************
 * DiiS - relaxed_timing_diag.cpp
 *
 * -DDIIS_RTDIAG (relaxed_timing.h): proves what relaxed timing may not change.
 * Checked inside a run (each breach is a "V" line and a count):
 *   irq    a shadow IF, fed by the raises and the guest's acknowledges, must
 *          equal reg_IF at every dispatch: no IRQ flag lost or invented.
 *   gx     every entry pushed into the GXFIFO is executed once, in order
 *          (count + ordered hash compared whenever the FIFO runs empty).
 *   ipc    the same for both IPC FIFOs.
 *   late   event, IRQ-entry and GXFIFO-wait lateness against s_bound.
 * Logged to sd:/rtdiag.log for comparison between runs (tools/benchmark/results/
 * relaxed-timing/rtcmp.py): per-type IRQ / DMA counts, FIFO level transitions, lateness
 * histograms, one hash per swap-buffers segment of the GE stream, every IPC word.
 ***************************************************************************/
#include "relaxed_timing.h"
#ifdef DIIS_RTDIAG
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <malloc.h>
#include <gccore.h>
#include "armcpu.h"
#include "FIFO.h"
#include "gfx3d.h"
#include "NDSSystem.h"
#include "saves.h"
#include "harness/harness_frame.h"

extern u64 nds_timer, nds_arm9_timer, nds_arm7_timer;

#define BUFSZ (32 * 1024)   // small: a savestate load needs nearly all of the heap (SM64DS)
static char* s_buf; static u32 s_len, s_lostText;
static void flush();
static u32 s_frame, s_viol, s_violLogged;
// Upper bound for anything the scheduler delivers late, in ARM9 cycles: a dispatch runs at most
// its quota plus the block that crosses it. OFF: 512 + block. Set by "rtdiag bound".
static u32 s_bound = 0;

static void out(const char* fmt, ...)
{
	if (!s_buf) { s_buf = (char*)malloc(BUFSZ); if (!s_buf) return; }
	if (s_len > BUFSZ - 512) flush();
	va_list ap; va_start(ap, fmt); const int n = vsnprintf(s_buf + s_len, 511, fmt, ap); va_end(ap);
	if (n > 510 || n < 0) s_lostText++; else s_len += n;
}
static void flush()
{
	FILE* f = fopen("sd:/rtdiag.log", "a");
	if (!f) s_lostText++;
	if (f) { fwrite(s_buf, 1, s_len, f); fclose(f); }
	s_len = 0;
}
static void viol(const char* what, u32 a, u32 b)
{
	s_viol++;
	if (s_violLogged < 200) { s_violLogged++; out("V %u %s %08x %08x\n", s_frame, what, a, b); }
}

static u32 s_tm0, s_tm1;   // "rtdiag timers": frame window of the timer / IRQ-entry trace

//--- lateness
static inline int bucket(u32 v) { return v ? 32 - __builtin_clz(v) : 0; }   // 0, 1, 2-3, 4-7, ..
struct Late { u32 n, max, maxFrame, h[16]; void add(u32 v) { n++; if (v > max) { max = v; maxFrame = s_frame; } int b = bucket(v); h[b > 15 ? 15 : b]++; } };
static Late s_ev[RTD_EV_N], s_irqLat[2], s_gxAge;
static u32 s_evEarly;

void rtdEvent(int ev, u64 due)
{
	if (nds_timer < due) { s_evEarly++; viol("early", ev, (u32)(due - nds_timer)); return; }
	const u32 l = (u32)(nds_timer - due);
	s_ev[ev].add(l);
	if (s_bound && l > s_bound) viol("late", ev, l);
}

//--- mutations ("rtdiag mut <kind> <n>": hits the n-th candidate)
enum { M_NONE, M_IRQDROP, M_IRQDELAY, M_GXDROP, M_GXSTALL };
static u32 s_mut, s_mutN, s_mutBit = 0; static int s_mutProc; static u64 s_mutAt; static u32 s_mutFlag;

static void rtdGxPoll();

//--- IRQs
static u32 s_shadow[2], s_raise[2][32], s_edge[2][32], s_ack[2][32], s_taken[2][32], s_entries[2], s_withdrawn[2];
static u64 s_since[2], s_prevPoll;

bool rtdRaise(int proc, u32 flag)
{
	for (u32 f = flag; f; f &= f - 1) {
		const int b = __builtin_ctz(f);
		s_raise[proc][b]++;
		if (!(s_shadow[proc] & (1u << b))) s_edge[proc][b]++;
	}
	s_shadow[proc] |= flag;
	if ((s_mut == M_IRQDROP || s_mut == M_IRQDELAY) && proc == s_mutProc && (flag & (1u << s_mutBit)) && s_mutN && --s_mutN == 0) {
		out("M %u irq %s proc=%d flag=%08x\n", s_frame, s_mut == M_IRQDROP ? "dropped" : "delayed", proc, flag);
		if (s_mut == M_IRQDELAY) { s_mutAt = nds_timer + 20000; s_mutFlag = flag; s_shadow[proc] &= ~flag; s_since[proc] = nds_timer; }
		return false;
	}
	return true;
}

void rtdAck(int proc, u32 val)
{
	for (u32 f = val & s_shadow[proc]; f; f &= f - 1) s_ack[proc][__builtin_ctz(f)]++;
	s_shadow[proc] &= ~val;
}

void rtdIfSync(int proc, u32 before, u32 after)   // the GXFIFO level re-asserts / withdraws bit 21
{
	const u32 set = after & ~before, clr = before & ~after;
	for (u32 f = set; f; f &= f - 1) { s_raise[proc][__builtin_ctz(f)]++; s_edge[proc][__builtin_ctz(f)]++; }
	for (u32 f = clr; f; f &= f - 1) s_ack[proc][__builtin_ctz(f)]++;
	s_shadow[proc] = (s_shadow[proc] | set) & ~clr;
}

void rtdTaken(int proc)
{
	const u32 p = MMU.reg_IF[proc] & MMU.reg_IE[proc];
	for (u32 f = p; f; f &= f - 1) s_taken[proc][__builtin_ctz(f)]++;
	s_entries[proc]++;
	if (s_frame >= s_tm0 && s_frame < s_tm1) out("q %u %d %08x t=%u\n", s_frame, proc, p, (u32)nds_timer);
	if (s_since[proc]) {
		const u64 t = proc ? nds_arm7_timer : nds_arm9_timer;
		const u32 l = t > s_since[proc] ? (u32)(t - s_since[proc]) : 0;
		s_irqLat[proc].add(l);
		if (s_bound && l > s_bound + 4000) viol("irqlate", proc, l);   // + a halted CPU's jump, see kIrqWait
	}
	s_since[proc] = 0;
}

void rtdIrqPoll(u64 t9, u64 t7, bool hw)
{
	const u64 lo = hw ? nds_timer : s_prevPoll;   // earliest time it can have become takeable
	for (int p = 0; p < 2; p++) {
		const armcpu_t& c = p ? NDS_ARM7 : NDS_ARM9;
		if (s_mutAt && p == s_mutProc) {
			if (nds_timer >= s_mutAt) { const u32 f = s_mutFlag; const u64 since = s_since[p]; s_mut = M_NONE; s_mutAt = 0; setIF(p, f); s_since[p] = since; }
			else continue;
		}
		if (s_shadow[p] != MMU.reg_IF[p]) { viol("irqflag", (p << 31) | (s_shadow[p] ^ MMU.reg_IF[p]), MMU.reg_IF[p]); s_shadow[p] = MMU.reg_IF[p]; }
		const bool takeable = MMU.reg_IME[p] && (MMU.reg_IE[p] & s_shadow[p]) && !c.CPSR.bits.I;
		if (takeable) { if (!s_since[p]) s_since[p] = lo ? lo : 1; }
		else if (s_since[p]) { s_since[p] = 0; s_withdrawn[p]++; }
	}
	s_prevPoll = t9 < t7 ? t9 : t7;
	rtdGxPoll();
}

//--- scheduler
static u32 s_loops, s_loopResched, s_disp9, s_disp9Full; static u32 s_disp9Max; static u64 s_cyc9;
void rtdLoop(bool r) { s_loops++; if (r) s_loopResched++; }
void rtdDispatch9(u32 budget, u32 cycles)
{
	s_disp9++; s_cyc9 += cycles;
	if (budget > (u32)g_rtArm9QuotaCap && cycles >= (u32)g_rtArm9QuotaCap) s_disp9Full++;   // cut by the quota cap
	const u32 lim = budget < (u32)g_rtArm9QuotaCap ? budget : (u32)g_rtArm9QuotaCap;
	if (cycles > lim && cycles - lim > s_disp9Max) s_disp9Max = cycles - lim;                // overshoot of the last block
}

//--- DMA
static u32 s_dma[2][4][3];
void rtdDma(int proc, int chan, int what, u32 words) { s_dma[proc][chan][what]++; if (!what) s_dma[proc][chan][2] += words; }

//--- GXFIFO / GE
static inline u32 mix(u32 h, u32 v) { return (h ^ v) * 16777619u; }
#define H0 2166136261u
static u32 s_pushN, s_pushH = H0, s_execN, s_execH = H0, s_segH = H0, s_segN, s_seg, s_lvl, s_lvlT[4][4], s_dump0, s_dump1;
static u64 s_gxSince, s_gxStallTo; static u32 s_gxRuns, s_gxIrq[3], s_gxBusy[2]; static bool s_gxWaitSwap;

static void level()
{
	const u32 n = gxFIFO.size, l = n == 0 ? 0 : n < 128 ? 1 : n < 256 ? 2 : 3;
	if (l != s_lvl) { s_lvlT[s_lvl][l]++; s_lvl = l; }
}
void rtdGxPushed(u32 n)
{
	if (gxFIFO.size == n && !isSwapBuffers) s_gxSince = nds_timer;
	u32 i = (gxFIFO.tail + HACK_GXIFO_SIZE - n) % HACK_GXIFO_SIZE;
	for (u32 k = 0; k < n; k++) {
		s_pushH = mix(mix(s_pushH, gxFIFO.cmd[i]), gxFIFO.param[i]);
		if (++i == HACK_GXIFO_SIZE) i = 0;
	}
	s_pushN += n;
}
void rtdGxLevel() { level(); }
bool rtdGxDrop()
{
	if (s_mut != M_GXDROP || !s_mutN || --s_mutN) return false;
	out("M %u gxfifo entry dropped\n", s_frame);
	return true;
}
bool rtdGxStall()
{
	if (s_mut != M_GXSTALL || !gxFIFO.size) return false;
	if (s_mutN && --s_mutN == 0) { s_gxStallTo = nds_timer + 20000; out("M %u GE delayed\n", s_frame); }
	if (s_mutN || nds_timer >= s_gxStallTo) return false;
	NDS_RescheduleGXFIFO(1);
	return true;
}
void rtdGxBusy(u32 bits) { if (bits & 1) s_gxBusy[0]++; if (bits & (1 << 14)) s_gxBusy[1]++; }
void rtdGxIrq(int what) { s_gxIrq[what]++; }
void rtdGxExec(u32 cmd, u32 param)
{
	s_execH = mix(mix(s_execH, cmd), param); s_execN++;
	s_segH = mix(mix(s_segH, cmd), param); s_segN++;
	if (s_seg >= s_dump0 && s_seg < s_dump1) out("G %u %02x %08x\n", s_seg, cmd, param);
	if (cmd == 0x50) { out("S %u %u %08x %u\n", s_seg, s_frame, s_segH, s_segN); s_seg++; s_segH = H0; s_segN = 0; }
}
void rtdGxRan()
{
	s_gxRuns++;
	if (s_gxSince) {
		const u32 l = nds_timer > s_gxSince ? (u32)(nds_timer - s_gxSince) : 0;
		s_gxAge.add(l);
		if (s_bound && l > s_bound) viol("gxlate", l, gxFIFO.size);
	}
	s_gxSince = (gxFIFO.size && !isSwapBuffers) ? nds_timer : 0;   // behind a swap: rtdIrqPoll() restarts it at the VBlank
	level();
	if (gxFIFO.size == 0 && (s_pushN != s_execN || s_pushH != s_execH)) {
		viol("gxstream", s_pushN, s_execN);
		s_execN = s_pushN; s_execH = s_pushH;
	}
}

// Entries that no GE run ever picks up: rtdGxRan() alone can't see those. The VBlank flush
// restarts the clock of the entries that waited behind a SWAP_BUFFERS.
static void rtdGxPoll()
{
	if (isSwapBuffers) { s_gxWaitSwap = true; s_gxSince = 0; return; }
	if (s_gxWaitSwap) { s_gxWaitSwap = false; if (gxFIFO.size && !s_gxSince) s_gxSince = nds_timer; }
	if (!gxFIFO.size) return;
	const u32 l = s_gxSince && nds_timer > s_gxSince ? (u32)(nds_timer - s_gxSince) : 0;
	if (s_bound && l > 2 * s_bound) { viol("gxstuck", l, gxFIFO.size); s_gxSince = nds_timer; }
}

//--- IPC FIFO (index: sender)
static u32 s_ipcPN[2], s_ipcPH[2] = { H0, H0 }, s_ipcRN[2], s_ipcRH[2] = { H0, H0 }, s_ipcClr[2];
void rtdIpc(int proc, bool push, u32 val, u32 sizeAfter)
{
	if (push) { s_ipcPN[proc]++; s_ipcPH[proc] = mix(s_ipcPH[proc], val); out("I %u %d %08x\n", s_frame, proc, val); return; }
	s_ipcRN[proc]++; s_ipcRH[proc] = mix(s_ipcRH[proc], val);
	if (sizeAfter == 0 && (s_ipcPN[proc] != s_ipcRN[proc] || s_ipcPH[proc] != s_ipcRH[proc])) {
		viol("ipcstream", s_ipcPN[proc], s_ipcRN[proc]);
		s_ipcRN[proc] = s_ipcPN[proc]; s_ipcRH[proc] = s_ipcPH[proc];
	}
}
void rtdIpcClear(int proc) { s_ipcClr[proc]++; s_ipcRN[proc] = s_ipcPN[proc]; s_ipcRH[proc] = s_ipcPH[proc]; }

//--- timer reads: the one input that carries the exact cycle into the game ("rtdiag timers a b": frames)
static u32 s_tmN[2];
void rtdTimerRead(int proc, int timer, u32 val)
{
	s_tmN[proc]++;
	if (s_frame >= s_tm0 && s_frame < s_tm1) { armcpu_t& c = proc ? NDS_ARM7 : NDS_ARM9; out("t %u %d %d %04x pc=%08x lr=%08x\n", s_frame, proc, timer, val, (u32)c.R[15], (u32)c.R[14]); }
}

void rtdTimerWrite(int proc, int timer, u32 cnt, u32 reload)
{
	if (s_frame >= s_tm0 && s_frame < s_tm1) { armcpu_t& c = proc ? NDS_ARM7 : NDS_ARM9; out("w %u %d %d cnt=%04x reload=%04x t=%u lr=%08x sp=%08x\n", s_frame, proc, timer, cnt, reload, (u32)nds_timer, (u32)c.R[14], (u32)c.R[13]); }
}

//--- audio
static volatile u32 s_audWant, s_audShort, s_audCalls;
void rtdAudio(u32 wanted, u32 got) { s_audCalls++; s_audWant += wanted; if (got < wanted) s_audShort += wanted - got; }

void rtdRebase()
{
	memset(s_raise, 0, sizeof s_raise); memset(s_edge, 0, sizeof s_edge); memset(s_ack, 0, sizeof s_ack); memset(s_taken, 0, sizeof s_taken);
	memset(s_entries, 0, sizeof s_entries); memset(s_withdrawn, 0, sizeof s_withdrawn); memset(s_dma, 0, sizeof s_dma);
	memset(s_lvlT, 0, sizeof s_lvlT); memset(s_ev, 0, sizeof s_ev); memset(s_irqLat, 0, sizeof s_irqLat); memset(&s_gxAge, 0, sizeof s_gxAge);
	s_seg = 0; for (int p = 0; p < 2; p++) for (int b = 0; b < 32; b++) if (MMU.reg_IF[p] & (1u << b)) s_edge[p][b] = 1;   // pending in the state
	s_shadow[0] = MMU.reg_IF[0]; s_shadow[1] = MMU.reg_IF[1];
	s_since[0] = s_since[1] = 0; s_prevPoll = nds_timer; s_mutAt = 0;
	s_pushN = s_execN = 0; s_pushH = s_execH = H0; s_segH = H0; s_segN = 0;
	if (gxFIFO.size) rtdGxPushed(gxFIFO.size);
	s_gxSince = 0;
	for (int p = 0; p < 2; p++) {   // words already queued: count them in
		s_ipcPN[p] = s_ipcRN[p] = 0; s_ipcPH[p] = s_ipcRH[p] = H0;
		for (u32 k = 0, i = ipc_fifo[p].head; k < ipc_fifo[p].size; k++, i = (i + 1) & 15) { s_ipcPN[p]++; s_ipcPH[p] = mix(s_ipcPH[p], ipc_fifo[p].buf[i]); }
	}
	level();
	out("R %u\n", s_frame);
}

//--- per frame
static u32 s_toggle, s_toggleSet, s_stSave, s_stLoad, s_stSet, s_inSeed, s_inFrame; static bool s_input;
static void lateLine(const char* n, int i, const Late& l)
{
	if (!l.n) return;
	out("L %u %s%d n=%u max=%u@%u h=", s_frame, n, i, l.n, l.max, l.maxFrame);
	for (int k = 0; k < 16; k++) out("%u%c", l.h[k], k == 15 ? '\n' : ',');
}
void rtdFrame()
{
	s_frame++;
	if (s_toggle && (s_frame % s_toggle) == 0) { rtRequest(g_rtFlags ? 0 : s_toggleSet); out("T %u %u\n", s_frame, g_rtFlags ? 0 : s_toggleSet); }
	if (s_frame % 60) { if (s_len > BUFSZ / 2) flush(); return; }
	out("F %u flags=%u quota=%d viol=%u loops=%u resched=%u disp9=%u full9=%u over9=%u cyc9=%u gxruns=%u pc9=%08x pc7=%08x w9=%d w7=%d halt=%d vc=%u lost=%u\n",
	    s_frame, g_rtFlags, (int)g_rtArm9QuotaCap, s_viol, s_loops, s_loopResched, s_disp9, s_disp9Full, s_disp9Max, (u32)s_cyc9, s_gxRuns,
	    (u32)NDS_ARM9.instruct_adr, (u32)NDS_ARM7.instruct_adr, (int)NDS_ARM9.waitIRQ, (int)NDS_ARM7.waitIRQ, (int)nds.sleeping, (u32)nds.VCount, s_lostText);
	s_loops = s_loopResched = s_disp9 = s_disp9Full = s_gxRuns = 0; s_cyc9 = 0;
	out("A %u calls=%u want=%u short=%u\n", s_frame, s_audCalls, s_audWant, s_audShort);
	{ const struct mallinfo mi = mallinfo(); out("M %u mem1=%u mem2=%u used=%u free=%u\n", s_frame, (u32)SYS_GetArena1Size(), (u32)SYS_GetArena2Size(), (u32)mi.uordblks, (u32)mi.fordblks); }
	out("X %u push=%u exec=%u seg=%u ipc97=%u/%u ipc79=%u/%u clr=%u/%u entries=%u/%u withdrawn=%u/%u\n", s_frame, s_pushN, s_execN, s_seg,
	    s_ipcPN[0], s_ipcRN[0], s_ipcPN[1], s_ipcRN[1], s_ipcClr[0], s_ipcClr[1], s_entries[0], s_entries[1], s_withdrawn[0], s_withdrawn[1]);
	out("Y %u gxirq raised=%u skipped=%u statwrite=%u busy test=%u stack=%u\n", s_frame, s_gxIrq[0], s_gxIrq[1], s_gxIrq[2], s_gxBusy[0], s_gxBusy[1]);
	if (s_frame % 600 == 0) {
		for (int p = 0; p < 2; p++)
			for (int b = 0; b < 32; b++)
				if (s_raise[p][b]) out("Q %u cpu%d bit%d raise=%u edge=%u ack=%u taken=%u now=%u\n", s_frame, p ? 7 : 9, b, s_raise[p][b], s_edge[p][b], s_ack[p][b], s_taken[p][b], (s_shadow[p] >> b) & 1);
		for (int p = 0; p < 2; p++)
			for (int c = 0; c < 4; c++)
				if (s_dma[p][c][0]) out("D %u cpu%d ch%d start=%u stop=%u words=%u\n", s_frame, p ? 7 : 9, c, s_dma[p][c][0], s_dma[p][c][1], s_dma[p][c][2]);
		out("W %u", s_frame);
		for (int a = 0; a < 4; a++) for (int b = 0; b < 4; b++) if (a != b) out(" %d>%d=%u", a, b, s_lvlT[a][b]);
		out("\n");
		for (int e = 0; e < RTD_EV_N; e++) lateLine(e < 1 ? "dispcnt" : e < 2 ? "div" : e < 3 ? "sqrt" : e < 4 ? "gxfifo" : e < RTD_EV_TIMER0 ? "dma" : "timer", e < 4 ? 0 : e < RTD_EV_TIMER0 ? e - RTD_EV_DMA0 : e - RTD_EV_TIMER0, s_ev[e]);
		lateLine("irq", 9, s_irqLat[0]); lateLine("irq", 7, s_irqLat[1]); lateLine("gxage", 0, s_gxAge);
	}
	flush();
}

// Scripted input: a frame-indexed pseudo-random mix of button holds and stylus drags, the same
// for every run with the same seed. START is pressed rarely, the shoulder buttons never together.
void rtdInput(u16* keypad)
{
	// between two frames, like the emulator's own quick save / load
	if (s_stSave && s_frame == s_stSave) { s_stSave = 0; out("T %u save ok=%d flags=%u\n", s_frame, savestate_save("sd:/rtdiag.dst"), g_rtFlags); }
	if (s_stLoad && s_frame == s_stLoad) { s_stLoad = 0; const bool ok = savestate_load("sd:/rtdiag.dst"); rtRequest(s_stSet); out("T %u load ok=%d flags->%u\n", s_frame, ok, s_stSet); }
	if (!s_input) return;
	const u32 f = s_inFrame++, slot = f / 24;
	u32 r = (slot + 1) * 2654435761u ^ s_inSeed; r ^= r >> 15; r *= 2246822519u; r ^= r >> 13;
	static const u16 keys[16] = { 1, 1, 1, 2, 0x10, 0x20, 0x40, 0x80, 0x11, 0x21, 0x41, 0x82, 0x400, 0x800, 0x100, 0 };
	u16 k = keys[r & 15];
	if ((slot & 15) == 7) k = 8;                                  // START
	if ((f % 24) > 18) k = 0;                                     // release between slots
	*keypad = k;
	if ((r & 0x300) == 0 && (f % 24) < 16) NDS_setTouchPos(40 + ((r >> 12) & 127) + (f % 24) * 3, 30 + ((r >> 20) & 127));
	else NDS_releaseTouch();
}

void rtdCmd(const char* a)
{
	unsigned x = 0, y = 0, z = 0; char w[16] = "";
	while (*a == ' ') a++;
	if (sscanf(a, "bound %u", &x) == 1) s_bound = x;
	else if (sscanf(a, "input %u", &x) == 1) { s_input = true; s_inSeed = x * 40503u; }
	else if (sscanf(a, "toggle %u %u", &x, &y) == 2) { s_toggle = x; s_toggleSet = y; }
	else if (sscanf(a, "state %u %u %u", &x, &y, &z) == 3) { s_stSave = x; s_stLoad = y; s_stSet = z; }
	else if (sscanf(a, "timers %u %u", &x, &y) == 2) { s_tm0 = x; s_tm1 = y; }
	else if (sscanf(a, "shot %u", &x) == 1) harness_frame_set_every(x);
	else if (sscanf(a, "dump %u %u", &x, &y) == 2) { s_dump0 = x; s_dump1 = y; }
	else if (sscanf(a, "mut %15s %u %u %u", w, &x, &y, &z) >= 2) {
		s_mut = !strcmp(w, "irqdrop") ? M_IRQDROP : !strcmp(w, "irqdelay") ? M_IRQDELAY : !strcmp(w, "gxdrop") ? M_GXDROP : !strcmp(w, "gxstall") ? M_GXSTALL : M_NONE;
		s_mutN = x; s_mutProc = (int)y; s_mutBit = z;
	}
}
#endif // DIIS_RTDIAG

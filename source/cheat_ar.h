/****************************************************************************
 * DiiS - cheat_ar.h
 *
 * The Action Replay DS code interpreter: the code types of GBATEK's "DS Cart
 * Cheat Action Replay DS" with the v1.54 behaviour, and what the flash carts'
 * and nds-bootstrap's engine adds to them (the D4 operations, a condition with
 * an odd address adds the offset). No DS or Wii dependency: memory goes
 * through arRead() / arWrite(), which cheats.cpp implements for the emulator
 * and tools/cheat-test for the PC.
 ***************************************************************************/
#ifndef DIIS_CHEAT_AR_H
#define DIIS_CHEAT_AR_H

#include <stdint.h>
#include <vector>

#define AR_MAX_LINES 8192        // of one cheat
#define AR_MAX_STEPS 1000000     // code lines run plus words copied, in one frame
#define AR_CODE_BASE 0x0E000000u // where a C4 code finds its own cheat; nothing on the DS

enum ArResult {
	AR_DONE,
	AR_TOO_LONG,                 // stopped after AR_MAX_STEPS: an endless loop or a broken length
	AR_UNSUPPORTED               // C1 / C2 (native functions, nds-bootstrap only)
};

struct ArCode {
	std::vector<uint32_t> w;     // two per line; a code can rewrite itself (C4)
	uint32_t counter;            // C5's, kept from frame to frame
	ArCode() : counter(0) {}
};

// One run: what a frame does. Registers and conditions start fresh, as if a D2 code stood in front.
ArResult arRun(ArCode &c);
// false: arRun() cannot run it, or its last E code's data is cut off. word: two per line.
bool arCheck(const uint32_t *word, uint32_t lines);

// size: 1, 2 or 4 bytes; addr is aligned to it.
uint32_t arRead(uint32_t addr, int size);
void arWrite(uint32_t addr, uint32_t val, int size);

#endif // DIIS_CHEAT_AR_H

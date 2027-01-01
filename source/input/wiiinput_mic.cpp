// A Wii Speak: see wiiinput_mic.h.
#ifdef DIIS_WIIINPUT_WIISPEAK

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <gccore.h>
#include <ogc/lwp_watchdog.h>
extern "C" {   // (libwiiinput's input_wiispeak.h has no C++ guard)
#include <input_wiispeak.h>
}
#include "wiiinput_mic.h"
#include "wiiinput_mic_resample.h"
#include "../library/library.h"

static bool s_live;
static MicResampler s_rs;
static char s_name[64];
static u64 s_tried;                       // when it last looked

namespace {
struct SpeakStream {
	uint32_t avail() { return WS_Available(); }
	uint32_t read(int16_t *dst, uint32_t n) { return WS_Read(dst, n); }
};
}

// Nintendo's firmware for the Wii Speak, as the user has it: DiiS/pmic_firm.bin. Freed by the caller.
static u8 *loadFirmware(u32 &size)
{
	size = 0;
	const std::string path = libRoot() + "/pmic_firm.bin";
	FILE *f = fopen(path.c_str(), "rb");
	if (!f) return 0;
	fseek(f, 0, SEEK_END);
	const long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	u8 *buf = n > 0 && n < (1 << 20) ? (u8 *)malloc(n) : 0;   // (the real one is 97,480 bytes)
	if (buf && fread(buf, 1, n, f) == (size_t)n) size = (u32)n;
	else { free(buf); buf = 0; }
	fclose(f);
	return buf;
}

void wiiinputMicOpen()
{
	if (s_live) return;
	const u64 now = gettime();
	if (s_tried && diff_sec(s_tried, now) < 3) return;   // (a game restarting, or a state loading, asks again)
	s_tried = now;
	u32 fwSize;
	if (u8 *fw = loadFirmware(fwSize)) {
		const s32 r = WS_Open(fw, fwSize);
		free(fw);
		if (r == WS_OK) {
			WS_SetFreq(WS_FREQ_16KHZ);
			WS_SetSignalProcessing(false);
			if (WS_Start() == WS_OK) {
				s_live = true;
				s_rs.reset(WS_FreqToHz(WS_FREQ_16KHZ), 0);
				snprintf(s_name, sizeof s_name, "Wii Speak");
				return;
			}
			WS_Close();
		}
	}
}

void wiiinputMicClose()
{
	if (s_live) { WS_Stop(); WS_Close(); }
	s_live = false;
	s_name[0] = 0;
}

bool wiiinputMicLive() { return s_live; }
const char *wiiinputMicName() { return s_name; }

u16 wiiinputMicSample(u64 now)
{
	if (!s_live) return 0x800;
	if (!s_rs.last) s_rs.last = now;       // the first call starts the clock (reset() was given none)
	SpeakStream st;
	return s_rs.sample(now, st);
}

#endif

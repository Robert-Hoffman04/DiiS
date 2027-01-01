// A microphone's sample stream, read at the pace of the emulated DS.
//
// The DS samples its microphone when a game asks (a timer-driven SPI read, about 16 kHz in the games that listen), the host's
// microphone delivers a stream at its own rate in real time. The reader keeps them together: for each emulated tick that has
// passed it takes the stream's samples that belong to it and answers with the last. It has no calls of its own into the Wii
// (the stream is given to it), so that tests/ runs it on the host.
#ifndef WIIINPUT_MIC_RESAMPLE_H
#define WIIINPUT_MIC_RESAMPLE_H

#include <stdint.h>

struct MicResampler {
	enum { TICKS_PER_SEC = 67028000 };   // nds_timer (mic.cpp's TICKS_MS * 1000)
	enum { GAIN = 4 };                   // a microphone is far quieter than a DS's: a speaking voice peaks at a quarter of full scale
	// The stream is behind the emulation when it is slower, ahead when the emulation is: it is kept between these (in ms of
	// stream), what is not wanted is dropped, so that the sound does not lag the picture more and more.
	enum { KEEP_MAX_MS = 200, KEEP_MIN_MS = 50 };
	enum { MAX_STEP_MS = 100 };          // a pause or a menu is no time that passed in the game

	uint32_t rate;                       // stream samples per second
	uint64_t last;                       // the emulated time of the last answer
	uint64_t frac;                       // a part of a stream sample, in ticks * rate (denominator TICKS_PER_SEC)
	int16_t cur;                         // the last sample taken

	void reset(uint32_t hz, uint64_t now) { rate = hz ? hz : 16000; last = now; frac = 0; cur = 0; }

	// 12 bits, 0x800 = silence (mic.h). Stream: uint32_t avail(), uint32_t read(int16_t *dst, uint32_t max).
	template <class Stream> uint16_t sample(uint64_t now, Stream &st)
	{
		uint64_t dt = now >= last ? now - last : 0;   // (time ran backwards: a state was loaded)
		last = now;
		const uint64_t cap = (uint64_t)MAX_STEP_MS * TICKS_PER_SEC / 1000;
		if (dt > cap) dt = cap;
		// Too much waiting in the stream: drop the oldest, down to what is kept.
		const uint32_t hi = rate * KEEP_MAX_MS / 1000, lo = rate * KEEP_MIN_MS / 1000;
		uint32_t a = st.avail();
		if (a > hi) {
			while (a > lo) {
				int16_t junk[64];
				const uint32_t n = st.read(junk, a - lo < 64 ? a - lo : 64);
				if (!n) break;
				a -= n;
			}
		}
		frac += dt * rate;
		uint32_t want = (uint32_t)(frac / TICKS_PER_SEC);
		frac %= TICKS_PER_SEC;
		// The stream owes what it has not delivered: it is not waited for, the last sample stays.
		while (want) {
			int16_t buf[64];
			const uint32_t n = st.read(buf, want < 64 ? want : 64);
			if (!n) break;
			cur = buf[n - 1];
			want -= n;
		}
		int32_t v = 0x800 + (((int32_t)cur * GAIN) >> 4);
		return (uint16_t)(v < 0 ? 0 : v > 0xFFF ? 0xFFF : v);
	}
};

#endif

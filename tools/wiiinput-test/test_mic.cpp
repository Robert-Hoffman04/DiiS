// The microphone's resampler (source/input/wiiinput_mic_resample.h).
#include <cstdint>
#include <vector>
#include "check.h"
#include "wiiinput_mic_resample.h"

// A stream the test fills and the resampler empties, as libwiiinput's ring buffer.
struct FakeStream {
	std::vector<int16_t> q;
	size_t pos = 0;
	uint32_t avail() { return (uint32_t)(q.size() - pos); }
	uint32_t read(int16_t *dst, uint32_t n)
	{
		uint32_t k = avail() < n ? avail() : n;
		for (uint32_t i = 0; i < k; i++) dst[i] = q[pos++];
		return k;
	}
	void push(int16_t v, uint32_t count) { q.insert(q.end(), count, v); }
};

enum { TPS = MicResampler::TICKS_PER_SEC };

TEST(mic_SilenceAndLevels)
{
	MicResampler r;
	FakeStream st;
	r.reset(16000, 0);
	// Silence is the middle of the range, with no stream at all too.
	CHECK(r.sample(TPS / 100, st) == 0x800);
	// A positive and a negative sample, with the gain of four, 16 bits to 12.
	st.push(1024, 1000);
	CHECK(r.sample(TPS / 10, st) == 0x800 + 1024 * 4 / 16);
	st.push(-2048, 1000);
	CHECK(r.sample(TPS / 5, st) == 0x800 - 2048 * 4 / 16);
	// Clipping at both ends.
	st.push(32767, 3000);
	CHECK(r.sample(TPS / 5 + TPS / 20, st) == 0xFFF);
	st.push(-32768, 3000);
	CHECK(r.sample(TPS / 5 + TPS / 10, st) == 0);
}

TEST(mic_Pace)
{
	MicResampler r;
	FakeStream st;
	r.reset(16000, 0);
	// One second of emulated time takes one second of stream, however often it is asked.
	for (int i = 0; i < 16000; i++) st.push((int16_t)i, 1);
	uint64_t t = 0;
	for (int i = 0; i < 1000; i++) {
		t += TPS / 1000;
		r.sample(t, st);
	}
	CHECK(st.pos >= 15990 && st.pos <= 16000);   // (the rest of a second is the part of a sample)
	// Asked at 60 Hz, the same.
	MicResampler r2;
	FakeStream st2;
	r2.reset(48000, 0);
	for (int i = 0; i < 48000; i++) st2.push(0, 1);
	t = 0;
	for (int i = 0; i < 60; i++) {
		t += TPS / 60;
		r2.sample(t, st2);
	}
	CHECK(st2.pos >= 47990 && st2.pos <= 48000);
}

TEST(mic_UnderrunHolds)
{
	MicResampler r;
	FakeStream st;
	r.reset(16000, 0);
	st.push(800, 100);
	const uint16_t v = r.sample(TPS / 100, st);   // takes the 100, wants 160
	CHECK(v == 0x800 + 800 * 4 / 16);
	// Nothing delivered since: the last sample stays, it is not silence.
	CHECK(r.sample(TPS / 50, st) == v);
	CHECK(r.sample(TPS / 25, st) == v);
}

TEST(mic_BacklogDropped)
{
	MicResampler r;
	FakeStream st;
	r.reset(16000, 0);
	// A second of old sound (the emulation was slower than real time): it is cut to what is kept, newest first, so that the
	// sound does not lag. The old (value 100) goes, the new (value 4000) is heard.
	st.push(100, 12000);
	st.push(4000, 4000);
	const uint16_t v = r.sample(TPS / 100, st);
	CHECK(v == 0x800 + 4000 * 4 / 16);
	CHECK(st.avail() <= 16000 * MicResampler::KEEP_MAX_MS / 1000);
}

TEST(mic_TimeJumps)
{
	MicResampler r;
	FakeStream st;
	r.reset(16000, 0);
	st.push(0, 16000 * 5);
	// A pause of ten seconds takes no more than a step of the stream.
	r.sample(10ull * TPS, st);
	CHECK(st.avail() <= 16000 * MicResampler::KEEP_MIN_MS / 1000);   // (the backlog is cut to what is kept, then one step is taken)
	CHECK(st.avail() == 0);   // (the step is longer than what was kept)
	const size_t after = st.pos;
	// Time running backwards (a state loaded) takes nothing, and the next step is from there.
	r.sample(TPS, st);
	CHECK(st.pos == after);
	st.push(0, 1000);
	const size_t before = st.pos;
	r.sample(TPS + TPS / 100, st);
	CHECK(st.pos - before >= 159 && st.pos - before <= 161);
}

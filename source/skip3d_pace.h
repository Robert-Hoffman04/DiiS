/****************************************************************************
 * DiiS - skip3d_pace.h   (see skip3d.h)
 ***************************************************************************/
#ifndef DIIS_SKIP3D_PACE_H
#define DIIS_SKIP3D_PACE_H

// "Running behind", from the time the emulation thread works per frame (the frame limiter's sleep
// left out). On: the average stays over the frame period for ONFRAMES. Off: the average plus what
// the skipped 3D frames would have cost stays under OFFPCT % of the period for `hold` frames; hold
// doubles (up to 16x) each time it has to turn on again soon after. No platform code (host-tested,
// tools/library-test).
struct Skip3dPace {
	enum { ONFRAMES = 30, OFFFRAMES = 60, OFFPCT = 92, SOON = 600 };
	float avg;       // work per frame, us (1/16 EMA)
	float draw;      // CPU time spent on drawing 3D per frame, us (as all of these, a 1/16 EMA)
	float drawn;     // 3D frames drawn per frame
	float rate;      // 3D frames skipped per frame
	int over, under, sinceOff, hold;
	bool on;
	void reset() { avg = draw = drawn = rate = 0; over = under = 0; sinceOff = SOON; hold = 1; on = false; }
	// us: this frame's work; us3d: the part spent drawing 3D; n3d: 3D frames taken for drawing in it (their
	// drawing can end in the next frame); skipped: a 3D frame was skipped; period: us per DS frame.
	void frame(float us, float us3d, int n3d, bool skipped, float period)
	{
		if (us > 3 * period) us = 3 * period;   // a load or a hitch is not a slow game
		avg = avg == 0 ? us : avg + (us - avg) * (1.0f / 16);
		draw += (us3d - draw) * (1.0f / 16);
		drawn += (n3d - drawn) * (1.0f / 16);
		rate += ((skipped ? 1.0f : 0.0f) - rate) * (1.0f / 16);
		if (!on) {
			if (sinceOff < SOON) ++sinceOff;
			else hold = 1;
			over = avg > period * 1.01f ? over + 1 : 0;
			if (over < ONFRAMES) return;
			if (sinceOff < SOON && hold < 16) hold *= 2;
			on = true; under = 0;
		} else {
			under = avg + (drawn > 0 ? draw / drawn * rate : 0) < period * (OFFPCT / 100.0f) ? under + 1 : 0;
			if (under < OFFFRAMES * hold) return;
			on = false; over = 0; sinceOff = 0;
		}
	}
};

#endif // DIIS_SKIP3D_PACE_H

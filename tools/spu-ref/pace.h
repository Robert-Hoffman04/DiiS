// pace.h - how fast the console runs the game: DS time to host time.
#pragma once
#include <vector>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
// "1" full speed, "0.6" 60 % of it, or a text file with one frame time in ms per line (repeats).
// A frame that is done early waits for its 16.7 ms, as the frame limiter makes it.
struct Pace
{
	double speed = 1; std::vector<double> frame, start;
	explicit Pace(const char *a)
	{
		if (FILE *f = fopen(a, "r")) { double v; while (fscanf(f, "%lf", &v) == 1) frame.push_back(v / 1000); fclose(f); } else speed = atof(a);
		double t = 0; if (!frame.empty()) for (int i = 0; i < 20000; i++) { start.push_back(t); t += std::max(frame[i % frame.size()], F / HZ); }
	}
	double host(u64 ds) const    // ds: log ticks since the start
	{
		if (frame.empty()) return ds / HZ / speed;
		const size_t i = std::min<size_t>(ds / F, start.size() - 1);
		return start[i] + (double)(ds - (u64)i * F) / F * frame[i % frame.size()];
	}
	static constexpr double HZ = 67027964.0; static constexpr u64 F = 1120380;
};

/****************************************************************************
 * DiiS - cheat_ar.cpp   (see cheat_ar.h)
 ***************************************************************************/
#pragma GCC optimize ("Os")
#include "cheat_ar.h"

// Lines the data of an E code takes, at most `left`.
static uint32_t dataLines(uint32_t bytes, uint32_t left)
{
	const uint32_t n = bytes / 8 + (bytes % 8 != 0);
	return n < left ? n : left;
}

static uint32_t rd(ArCode &c, uint32_t addr, int size)
{
	addr &= ~(uint32_t)(size - 1);
	const uint32_t in = addr - AR_CODE_BASE;
	if (in >= c.w.size() * 4)
		return arRead(addr, size);
	const uint32_t v = c.w[in / 4] >> (in % 4 * 8);
	return size == 4 ? v : v & (size == 2 ? 0xFFFF : 0xFF);
}

static void wr(ArCode &c, uint32_t addr, uint32_t val, int size)
{
	addr &= ~(uint32_t)(size - 1);
	if (size != 4)
		val &= size == 2 ? 0xFFFF : 0xFF;
	const uint32_t in = addr - AR_CODE_BASE;
	if (in >= c.w.size() * 4) {
		arWrite(addr, val, size);
		return;
	}
	const int sh = in % 4 * 8;
	const uint32_t mask = (size == 4 ? 0xFFFFFFFFu : size == 2 ? 0xFFFFu : 0xFFu) << sh;
	c.w[in / 4] = (c.w[in / 4] & ~mask) | (val << sh);
}

// D4: the last byte of the code picks the operation (0: add, GBATEK's only one).
static uint32_t dataOp(int op, uint32_t d, uint32_t b)
{
	const uint32_t n = b & 0xFF;
	switch (op) {
	case 0: return d + b;
	case 1: return d | b;
	case 2: return d & b;
	case 3: return d ^ b;
	case 4: return n < 32 ? d << n : 0;
	case 5: return n < 32 ? d >> n : 0;
	case 6: return n % 32 ? d >> n % 32 | d << (32 - n % 32) : d;
	case 7: return (uint32_t)((int32_t)d >> (n < 32 ? n : 31));
	case 8: return d * b;
	}
	return d;
}

ArResult arRun(ArCode &c)
{
	const uint32_t lines = c.w.size() / 2;
	uint32_t offset = 0, data = 0;
	uint32_t skip = 0;                                       // bit 0: a condition is false; an IF shifts it left, ENDIF back
	uint32_t loopTop = 0, loopLeft = 0, loopSkip = 0;        // FOR: the line after it, its repeats, `skip` there
	uint32_t steps = 0;

	for (uint32_t i = 0; i < lines; ) {
		if (++steps > AR_MAX_STEPS)
			return AR_TOO_LONG;
		const uint32_t a = c.w[i * 2], b = c.w[i * 2 + 1];
		const uint32_t self = i++, type = a >> 28, sub = a >> 24;
		uint32_t x = a & 0x0FFFFFFF;

		// Not subject to the conditions
		switch (sub) {
		case 0xC1: case 0xC2:
			return AR_UNSUPPORTED;
		case 0xC5:                                           // counts even when it is skipped
			c.counter++;
			if (!(skip & 1))
				skip = skip << 1 | ((c.counter & b & 0xFFFF) != b >> 16);
			continue;
		case 0xCF:                                           // end of the list
			return AR_DONE;
		case 0xD0:
			skip >>= 1;
			continue;
		case 0xD1: case 0xD2:
			skip = loopSkip;
			if (loopLeft) {
				loopLeft--;
				i = loopTop;
			} else if (sub == 0xD2) {
				offset = data = skip = 0;
			}
			continue;
		}
		if (skip & 1) {
			if (type == 0xE)
				i += dataLines(b, lines - i);
			continue;
		}

		switch (type) {
		case 0x0: wr(c, x + offset, b, 4); break;
		case 0x1: wr(c, x + offset, b, 2); break;
		case 0x2: wr(c, x + offset, b, 1); break;

		case 0x3: case 0x4: case 0x5: case 0x6:
		case 0x7: case 0x8: case 0x9: case 0xA: {
			if (x & 1) x += offset - 1;
			if (!x) x = offset;
			const uint32_t v = type < 7 ? rd(c, x, 4) : ~(b >> 16) & rd(c, x, 2);
			const uint32_t y = type < 7 ? b : b & 0xFFFF;
			const int cmp = (type - 3) & 3;
			skip = skip << 1 | !(cmp == 0 ? y > v : cmp == 1 ? y < v : cmp == 2 ? y == v : y != v);
			break;
		}

		case 0xB: offset = rd(c, x + offset, 4); break;

		case 0xC:
			if (sub == 0xC0) {
				loopTop = i;
				loopLeft = b;
				loopSkip = skip;
			} else if (sub == 0xC4) {
				offset = AR_CODE_BASE + self * 8;
			} else if (sub == 0xC6) {
				wr(c, b, offset, 4);
			}
			break;

		case 0xD:
			switch (sub) {
			case 0xD3: offset = b; break;
			case 0xD4: data = dataOp(a & 0xFF, data, b); break;
			case 0xD5: data = b; break;
			case 0xD6: wr(c, b + offset, data, 4); offset += 4; break;
			case 0xD7: wr(c, b + offset, data, 2); offset += 2; break;
			case 0xD8: wr(c, b + offset, data, 1); offset += 1; break;
			case 0xD9: data = rd(c, b + offset, 4); break;
			case 0xDA: data = rd(c, b + offset, 2); break;
			case 0xDB: data = rd(c, b + offset, 1); break;
			case 0xDC: offset += b; break;
			}
			break;

		case 0xE: {                                          // words, then the last 1..3 bytes
			const uint32_t n = dataLines(b, lines - i), max = n * 8, len = b < max ? b : max;
			x += offset;
			for (uint32_t k = 0; k < len; ) {
				const uint32_t src = c.w[i * 2 + k / 4];
				if (len - k >= 4) { wr(c, x + k, src, 4); k += 4; }
				else { wr(c, x + k, src >> (k % 4 * 8), 1); k++; }
			}
			steps += len / 4;
			i += n;
			break;
		}

		case 0xF:
			for (uint32_t k = 0; k < b; ) {
				if (++steps > AR_MAX_STEPS)
					return AR_TOO_LONG;
				if (b - k >= 4) { wr(c, x + k, rd(c, offset + k, 4), 4); k += 4; }
				else { wr(c, x + k, rd(c, offset + k, 1), 1); k++; }
			}
			break;
		}
	}
	return AR_DONE;
}

bool arCheck(const uint32_t *word, uint32_t lines)
{
	if (!lines || lines > AR_MAX_LINES)
		return false;
	for (uint32_t i = 0; i < lines; ) {
		const uint32_t a = word[i * 2], b = word[i * 2 + 1];
		i++;
		if (a >> 24 == 0xC1 || a >> 24 == 0xC2)
			return false;
		if (a >> 28 == 0xE) {
			const uint32_t n = b / 8 + (b % 8 != 0);
			if (n > lines - i)
				return false;
			i += n;
		}
	}
	return true;
}

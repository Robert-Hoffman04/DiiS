/****************************************************************************
 * DiiS - state_check.h
 *
 * A savestate file checked from end to end before a load touches the running
 * game: the header, the whole compressed stream (zlib's adler32 and length)
 * and the list of chunks. Nothing but zlib below it, so it is tested on a PC
 * (tools/state-test).
 ***************************************************************************/
#ifndef STATE_CHECK_H
#define STATE_CHECK_H

enum StateCheck {
	STATE_CHECK_OK,
	STATE_CHECK_BAD,       // cut, changed, or no state of this kind of game
	STATE_CHECK_VERSION,   // a version this build does not load
	STATE_CHECK_READ,      // read() failed although the file is that long
	STATE_CHECK_NOMEM
};

// The next n bytes of the file, from its start on. False: they could not be read.
typedef bool (*StateRead)(void *ctx, void *dst, unsigned n);

// Called once, for a compressed state, with the size its header gives: a buffer of len bytes the state is inflated
// into (the caller's, to free), or NULL to check in small pieces.
typedef unsigned char *(*StateKeep)(void *ctx, unsigned len);

StateCheck stateCheck(StateRead read, void *ctx, unsigned fileSize, bool gba, StateKeep keep = 0);

#endif

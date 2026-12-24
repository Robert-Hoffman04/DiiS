#pragma once
#include "../shim.h"
enum ESynchMode { ESynchMode_DualSynchAsynch, ESynchMode_Synchronous };
enum ESynchMethod { ESynchMethod_N, ESynchMethod_Z, ESynchMethod_P };
struct ISynchronizingAudioBuffer { void enqueue_samples(s16 *, int) {} int output_samples(s16 *, int n) { return n; } };
static inline ISynchronizingAudioBuffer *metaspu_construct(ESynchMethod) { return new ISynchronizingAudioBuffer; }

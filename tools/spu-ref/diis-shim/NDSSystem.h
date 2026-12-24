#pragma once
#include "shim.h"
#include "SPU.h"
struct CommonShim { int spuInterpolationMode; bool spu_muteChannels[16]; }; extern CommonShim CommonSettings;

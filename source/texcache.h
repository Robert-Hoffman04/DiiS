/*
    Copyright (C) 2012 DeSmuMEWii team

    This file is part of DeSmuMEWii

    DeSmuMEWii is free software; you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation; either version 2 of the License, or
    (at your option) any later version.

    DeSmuMEWii is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with DeSmuMEWii; if not, write to the Free Software
    Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
*/
#ifndef _TEXCACHE_H_
#define _TEXCACHE_H_

#include "common.h"
#include "MMU.h"
#include <map>

enum TexCache_TexFormat
{
	TexFormat_None, //used when nothing yet is cached
	TexFormat_32bpp, //used by gx renderer
	TexFormat_15bpp //used by rasterizer
};

class TexCacheItem;

typedef std::multimap<u32,TexCacheItem*> TTexCacheItemMultimap;

class TexCacheItem
{
public:
	TexCacheItem() 
		: decode_len(0)
		, bytes(0)
		, lastUse(0)
		, decoded(NULL)
		, suspectedInvalid(false)
		, deleteCallback(NULL)
		, cacheFormat(TexFormat_None)
	{}
	~TexCacheItem() {
		if(decoded){
			free(decoded);
			decoded = NULL;
		}
		if(deleteCallback) deleteCallback(this);
	}
	u32 decode_len;
	u32 bytes; //all the memory it takes
	u32 lastUse; //g_gfx3dRenderSeq of the last frame that drew it, as of the last trim
	u32 mode;
	u8* decoded; //decoded texture data
	bool suspectedInvalid;
	TTexCacheItemMultimap::iterator iterator;

	u32 texformat, texpal;
	u32 sizeX, sizeY;
	float invSizeX, invSizeY;

	//--DCN: Changed to u32, maybe this will be better?
	u32 texid; //used by gx renderer for the texid
	void (*deleteCallback)(TexCacheItem*);

	TexCache_TexFormat cacheFormat;

	struct Dump {
		~Dump() {
			delete[] texture;
		}
		int textureSize, indexSize;
		u8* texture;
		u8 palette[256*2];
		u32 palGen; //TexCache::Palette::gen of the palette memory last found equal to it
		//4x4: the part of palette memory its blocks use (bytes from the palette address) and its hash
		u32 pal4x4Start, pal4x4End, pal4x4Hash;
		//when (TexCache epoch) and under which mapping texture memory was last found equal to it
		u32 checked;
		MMU_struct::TextureInfo map;
	} dump;
};

void TexCache_Invalidate();
void TexCache_Reset();
//VRAM is being written (offset into MMU.ARM9_LCD), by anyone: the epoch (remaps so far) of the last write to each 1 KB.
enum { kTexVramPages = 0xA4000 >> 10 };
extern u32 g_texVramWritten[kTexVramPages], g_texEpoch;
static inline void TexCache_VramWritten(u32 ofs, u32 size)
{
	for(u32 p = ofs>>10; p <= (ofs+size-1)>>10 && p < kTexVramPages; ++p) g_texVramWritten[p] = g_texEpoch;
}
//Once per 3D frame, when nothing that SetTexture returned is needed any more: when the cache is too large, frees textures no
//recent frame drew, a few per frame.
void TexCache_EvictFrame();
//The GX renderer keeps its own table of what it drew, and asks here only for new textures: writes the items' lastUse from it.
extern void (*g_texCacheStamp)();
struct TexCacheStats { u32 bytes, items, peak, evicted; };
const TexCacheStats& TexCache_Stats(); //peak, evicted: since the last TexCache_Reset()

//Is an item TexCache_SetTexture returned (and not deleted since) still what texture memory holds?
bool TexCache_StillValid(TexCacheItem* item);
TexCacheItem* TexCache_SetTexture(TexCache_TexFormat TEXFORMAT, u32 format, u32 texpal);

#endif
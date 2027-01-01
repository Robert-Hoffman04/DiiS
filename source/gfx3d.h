/*  Copyright (C) 2006 yopyop
    Copyright (C) 2008-2009 DeSmuME team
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

#ifndef _GFX3D_H_
#define _GFX3D_H_

#include <iosfwd>
#include <ostream>
#include <istream>
#include "types.h"
#include "emufile.h"


//geometry engine command numbers
#define GFX3D_NOP 0x00
#define GFX3D_MTX_MODE 0x10
#define GFX3D_MTX_PUSH 0x11
#define GFX3D_MTX_POP 0x12
#define GFX3D_MTX_STORE 0x13
#define GFX3D_MTX_RESTORE 0x14
#define GFX3D_MTX_IDENTITY 0x15
#define GFX3D_MTX_LOAD_4x4 0x16
#define GFX3D_MTX_LOAD_4x3 0x17
#define GFX3D_MTX_MULT_4x4 0x18
#define GFX3D_MTX_MULT_4x3 0x19
#define GFX3D_MTX_MULT_3x3 0x1A
#define GFX3D_MTX_SCALE 0x1B
#define GFX3D_MTX_TRANS 0x1C
#define GFX3D_COLOR 0x20
#define GFX3D_NORMAL 0x21
#define GFX3D_TEXCOORD 0x22
#define GFX3D_VTX_16 0x23
#define GFX3D_VTX_10 0x24
#define GFX3D_XY 0x25
#define GFX3D_XZ 0x26
#define GFX3D_YZ 0x27
#define GFX3D_DIFF 0x28
#define GFX3D_POLYGON_ATTR 0x29
#define GFX3D_TEXIMAGE_PARAM 0x2A
#define GFX3D_PLTT_BASE 0x2B
#define GFX3D_DIF_AMB 0x30
#define GFX3D_SPE_EMI 0x31
#define GFX3D_LIGHT_VECTOR 0x32
#define GFX3D_LIGHT_COLOR 0x33
#define GFX3D_SHININESS 0x34
#define GFX3D_BEGIN_VTXS 0x40
#define GFX3D_END_VTXS 0x41
#define GFX3D_SWAP_BUFFERS 0x50
#define GFX3D_VIEWPORT 0x60
#define GFX3D_BOX_TEST 0x70
#define GFX3D_POS_TEST 0x71
#define GFX3D_VEC_TEST 0x72
#define GFX3D_NOP_NOARG_HACK 0xDD
               
//produce a 32bpp color from a DS RGB16
#define RGB16TO32(col,alpha) (((alpha)<<24) | ((((col) & 0x7C00)>>7)<<16) | ((((col) & 0x3E0)>>2)<<8) | (((col) & 0x1F)<<3))

//produce a 32bpp color from a ds RGB15 plus an 8bit alpha, using a table
#define RGB15TO32(col,alpha8) ( ((alpha8)<<24) | color_15bit_to_24bit[col&0x7FFF] )

//produce a 5555 32bit color from a ds RGB15 plus an 5bit alpha
#define RGB15TO5555(col,alpha5) (((alpha5)<<24) | ((((col) & 0x7C00)>>10)<<16) | ((((col) & 0x3E0)>>5)<<8) | (((col) & 0x1F)))

//produce a 6665 32bit color from a ds RGB15 plus an 5bit alpha
inline u32 RGB15TO6665(u16 col, u8 alpha5)
{
	u32 ret = alpha5<<24;
	u16 r = (col&0x1F)>>0;
	u16 g = (col&0x3E0)>>5;
	u16 b = (col&0x7C00)>>10;
	if(r) ret |= ((r<<1)+1);
	if(g) ret |= ((g<<1)+1)<<8;
	if(b) ret |= ((b<<1)+1)<<16;
	return ret;
}

//produce a 24bpp color from a ds RGB15, using a table
#define RGB15TO24_REVERSE(col) ( color_15bit_to_24bit_reverse[col&0x7FFF] )

//produce a 16bpp color from a ds RGB15, using a table
#define RGB15TO16_REVERSE(col) ( color_15bit_to_16bit_reverse[col&0x7FFF] )

//produce a 32bpp color from a ds RGB15 plus an 8bit alpha, not using a table (but using other tables)
#define RGB15TO32_DIRECT(col,alpha8) ( ((alpha8)<<24) | (material_5bit_to_8bit[((col)>>10)&0x1F]<<16) | (material_5bit_to_8bit[((col)>>5)&0x1F]<<8) | material_5bit_to_8bit[(col)&0x1F] )

//produce a 15bpp color from individual 5bit components
#define R5G5B5TORGB15(r,g,b) ((r)|((g)<<5)|((b)<<10))

//produce a 16bpp color from individual 5bit components
#define R6G6B6TORGB15(r,g,b) ((r>>1)|((g&0x3E)<<4)|((b&0x3E)<<9))

#define GFX3D_5TO6(x) ((x)?(((x)<<1)+1):0)

inline u32 gfx3d_extendDepth_15_to_24(u32 depth)
{
	//formula from http://nocash.emubase.de/gbatek.htm#ds3drearplane
	//return (depth*0x200)+((depth+1)>>15)*0x01FF;
	//I think this might be slightly faster
	if(depth==0x7FFF) return 0x00FFFFFF;
	else return depth<<9;
}

#define TEXMODE_NONE 0
#define TEXMODE_A3I5 1
#define TEXMODE_I2 2
#define TEXMODE_I4 3
#define TEXMODE_I8 4
#define TEXMODE_4X4 5
#define TEXMODE_A5I3 6
#define TEXMODE_16BPP 7

void gfx3d_init();
void gfx3d_reset();
void gfx3d_releaseGame();   // ROM change, before NDS_Reset()

#define OSWRITE(x) os->fwrite((char*)&(x),sizeof((x)));
#define OSREAD(x) is->fread((char*)&(x),sizeof((x)));

struct POLY {
	// Task 3d-percost: type was an int (only 3 or 4); its upper bytes now hold clipOr/clipAnd, so
	// POLY stays 44 bytes. The savestate still writes type as an int (save/load below).
	u8 type; //tri or quad
	// Task 3d-percost: the outcodes of the polygon's vertices as SetVertex computed them from the
	// clip-space floats it stored (gfx3d.cpp GE_VTXCODE): bits 0-5 x<-w, x>w, y<-w, y>w, z<-w, z>w,
	// bit 6 w<=0. clipOr = 0x80 | OR of the vertices' codes, clipAnd = their AND. clipOr == 0:
	// not known (savestate load, -DDSA_GXGEOM_NOCLIPCODES): consumers read the vertices instead.
	u8 clipOr, clipAnd;
	// Task rec-prep-opt: the facing of a polygon with no vertex outside the clip volume, from the
	// screen outline SetVertex computed (gfx3d.cpp GE_POLYFACE): 0x80 | 1 back-facing, 0x80 front,
	// 0 not known (clipped, |2 x area| <= 4 px^2, NaN, not GxFast, savestate load). Read by the
	// GxFast gate instead of the vertices (gxDs3dFrameGate).
	u8 face;
	u16 vertIndexes[4]; //up to four verts can be referenced by this poly
	u32 polyAttr, texParam, texPalette; //the hardware rendering params
	u32 viewport;
	float miny, maxy;
	// current 3D projection / modelview mtx. Task gespeed: pointers into the owning POLYLIST's
	// matrix pool (POLYMTX), one entry per matrix change instead of 128 bytes per polygon.
	const float *projMatrix;
	const float *mvMatrix;
	
	void setVertIndexes(int a, int b, int c, int d=-1)
	{
		vertIndexes[0] = a;
		vertIndexes[1] = b;
		vertIndexes[2] = c;
		if(d != -1) { vertIndexes[3] = d; type = 4; }
		else type = 3;
	}

	bool isTranslucent()
	{
		//alpha != 31 -> translucent
		//except for alpha 0 which is wireframe (unless it has a translucent tex)
		if((polyAttr&0x001F0000) != 0x001F0000 && (polyAttr&0x001F0000) != 0)
			return true;
		int texFormat = (texParam>>26)&7;

		//a5i3 or a3i5 -> translucent
		if(texFormat==1 || texFormat==6)
			return true;
		
		return false;
	}

	int getAlpha() { return (polyAttr>>16)&0x1F; }

	void save(EMUFILE* os)
	{
		int type = this->type;   // (an int in the savestate)
		OSWRITE(type);
		u16 v3 = type == 4 ? vertIndexes[3] : 0;   // (a triangle's is left over from an older list)
		OSWRITE(vertIndexes[0]); OSWRITE(vertIndexes[1]); OSWRITE(vertIndexes[2]); OSWRITE(v3);
		OSWRITE(polyAttr); OSWRITE(texParam); OSWRITE(texPalette);
		OSWRITE(viewport);
		OSWRITE(miny);
		OSWRITE(maxy);
	}

	void load(EMUFILE* is)
	{
		int type;
		OSREAD(type);
		this->type = (u8)type;
		clipOr = clipAnd = face = 0;
		OSREAD(vertIndexes[0]); OSREAD(vertIndexes[1]); OSREAD(vertIndexes[2]); OSREAD(vertIndexes[3]);
		OSREAD(polyAttr); OSREAD(texParam); OSREAD(texPalette);
		OSREAD(viewport);
		OSREAD(miny);
		OSREAD(maxy);
	}
};

// Every polygon, stored or dropped, adds at least one vertex to the list, so VERTLIST_SIZE is the limit that is reached
// and a longer polygon list is never used (static_assert below; it was 40000, 1.8 MB of MEM2 and 220 KB of MEM1 more).
#define POLYLIST_SIZE 20000
// Task gespeed: the projection/modelview pair a run of polygons was built with. SetVertex()
// appends one when a matrix command ran since the last polygon. POLYMTX_SIZE is headroom over
// the hardware's 2048 polygons a frame (see SOFTRAST_MAX_CLIPPED_POLYS); past it the polygons
// get a zero pair and mtxOverflow, and the GX geometry pass rejects the frame (kGatePolyMtx),
// which then takes the CPU rasterizer (it never reads these matrices).
struct POLYMTX {
	float proj[16];
	float mv[16];
};
#define POLYMTX_SIZE 4096
// A DS modelview's last row is (0, 0, 0, 1) within 1e-4 (column-major m[4 * c + r]): the GX fast
// transform folds only such matrices (gxDs3dFastXformBuild; the lane gate reads it precomputed,
// POLYLIST::mtxKey).
static inline bool gfx3d_mtxAffine(const float *mv)
{
	const float eps = 1e-4f;
	return !(__builtin_fabsf(mv[3]) > eps || __builtin_fabsf(mv[7]) > eps ||
	         __builtin_fabsf(mv[11]) > eps || __builtin_fabsf(mv[15] - 1.0f) > eps);
}
struct POLYLIST {
	POLY list[POLYLIST_SIZE];
	int count;
	int dropped;   // Task ge-reject: polygons SetVertex() completed but did not store (GxFast, see there)
	// w of the stored perspective polygons (gfx3d.cpp ge_storedW, for gx_ds_3d_render.cpp's gxDs3dWSetup):
	// range over the ones the near / far planes leave whole, and the indices of the others
	float wMin, wMax;
#define WCUT_MAX 126
	int wCutN;        // > WCUT_MAX: not known (a loaded or materialized list)
	u16 wCut[WCUT_MAX];
	float dropMinW;   // the smallest vertex w the W-buffer setup would have taken from them, 0 = none
	POLYMTX mtx[POLYMTX_SIZE];
	// Task polyrec: per lane slot (an entry gfx3d.cpp's ge_laneSlotNew made; other entries leave it
	// unwritten), for the GxFast lane gate, which then reads 2 bytes per slot instead of its 128:
	// bits 0-14 a projection epoch (two lane slots of the list share one only if their proj is
	// bitwise equal), bit 15 set if mv's last row is not (0, 0, 0, 1) (gfx3d_mtxAffine false:
	// gx_ds_3d_render.cpp's gxDs3dFastXformBuild refuses it).
	u16 mtxKey[POLYMTX_SIZE];
	int mtxCount;
	bool mtxOverflow;
};

// Task ge-lane (GxFast stream lane, gfx3d.cpp "stream lane" section): an opaque BEGIN_VTXS run
// whose polygons GX transforms, clips and culls itself. SetVertex records each vertex's inputs
// here instead of transforming and assembling it; the polygons are counted (POLYLIST::dropped)
// and their vertex slots reserved (VERTLIST::count), but not stored. GeLaneVtx: the raw object
// position (VTX_* s16, 1/4096), the POLYMTX entry of the list its matrices are in, the vertex colour
// (COLOR / lighting result, 8 bits a channel as GX gets it, alpha 255) and the final texcoord. GX
// reads position, colour and texcoord as vertex arrays from here.
struct GeLaneVtx {
	u16 x, y, z, slot;
	u8 rgba[4];
	float s, t;
};
struct GeLaneRun {         // (32 bytes; the viewport is 0xBFFF0000)
	u32 polyAttr, texParam, texPalette;
	int vstart;            // VERTLIST::count at its BEGIN (the first reserved vertex slot)
	u16 v0, nv;            // its vertices: gfx3d_laneRuns' vtx[v0 .. v0 + nv)
	u16 ins;               // POLYLIST::count at its BEGIN (its place among the stored polygons)
	u16 npolys;            // polygons completed
	u16 slotLo, slotHi;    // the POLYMTX entries its vertices use, contiguous (lo > hi: none)
	u8 fmt;                // BEGIN_VTXS primitive type (0 tris, 1 quads, 2 tri strip, 3 quad strip)
	bool ended;            // END_VTXS seen
	u8 shade;              // GX's linear vertex colours would be visibly wrong in it (ge_laneShade)
};
// A real Wii interpolates vertex colours linearly on the screen, the DS (and Dolphin's OpenGL) with
// perspective. In a polygon whose colours span d of the DS's 63 steps and whose w differ by a factor r the two
// are at most d (sqrt r - 1) / (sqrt r + 1) apart. gfx3d_shadeRatio(d): the r where that is kShadeStep (one step
// of a 5-bit colour, as the 3D picture is copied); polygons beyond it get their colour through texture
// coordinates, which GX interpolates with perspective (gx_ds_3d_render.cpp gxDs3dShadeTev).
static constexpr float kShadeStep = 2.0f;
static constexpr float gfx3d_shadeRatio(float d)
{
	return d <= kShadeStep ? 1e30f : ((d + kShadeStep) / (d - kShadeStep)) * ((d + kShadeStep) / (d - kShadeStep));
}
static constexpr float kShadeAnyRatio = gfx3d_shadeRatio(63.0f);   // below it no colours matter
static_assert(sizeof(GeLaneVtx) == 20 && sizeof(GeLaneRun) == 32, "lane record sizes (mem_opt.h MO_LANE_BYTES)");
// Task polyrec: what the GxFast lane gate reads of a run (gx_ds_3d_render.cpp gxDs3dLaneGate),
// 16 bytes per run beside GeLaneRun's 32 (gfx3d_laneKeys, same index). The GE keeps it equal to
// the run's fields: polyAttr with bits 6-7 (render back / front) clear until the run's first
// polygon completes (so a run with none draws nothing to the gate either), and slotLo / slotHi
// valid from that polygon on.
struct GeLaneKey {
	u32 polyAttr, texParam, texPalette;
	u16 slotLo, slotHi;
};

struct VERT {
	union {
		float coord[4];
		struct {
			float x,y,z,w;
		};
	};
	union {
		float texcoord[2];
		struct {
			float u,v;
		};
	};
	void set_coord(float x, float y, float z, float w) {
		this->x = x;
		this->y = y;
		this->z = z;
		this->w = w;
	}
	void set_coord(float* coords) {
		x = coords[0];
		y = coords[1];
		z = coords[2];
		w = coords[3];
	}
	u8 color[3];
	// Task player-tris: gfx3d.cpp's s_mtxEpoch when this vertex was transformed (the pad
	// byte after color). A polygon whose vertices differ was built across a position or
	// projection matrix command (skinned models: SM64DS's characters load a bone matrix
	// mid-strip), so no single mvMatrix/projMatrix snapshot transforms all its objcoords;
	// GxFast re-derives those vertices' object positions from coord[] (gxDs3dMixedObj).
	// Not saved (like objcoord).
	u8 mtxEpoch;
	float fcolor[3];
	// Task 13e (docs/ARCHITECTURE.md): the DS-space OBJECT-space
	// position (post float16table decode, pre mtxCurrent[0] clip transform) -- SetVertex()
	// (gfx3d.cpp) overwrites coord[]/x,y,z,w in place with the clip-space result and never
	// otherwise retains the pre-transform value, so the GX-Fast geometry producer (which needs
	// to feed GX's own hardware transform an object-space vertex, not a pre-transformed one --
	// see docs/ARCHITECTURE.md section 2's revised matrix row) has nothing to read without this.
	// Purely additive: nothing else in this codebase reads it, so it does not affect
	// savestate format (deliberately not in save()/load() below) or CPU rasterizer behaviour.
	float objcoord[3];
	void color_to_float() {
		fcolor[0] = color[0];
		fcolor[1] = color[1];
		fcolor[2] = color[2];
	}
	void save(EMUFILE* os)
	{
		OSWRITE(x); OSWRITE(y); OSWRITE(z); OSWRITE(w);
		OSWRITE(u); OSWRITE(v);
		OSWRITE(color[0]); OSWRITE(color[1]); OSWRITE(color[2]);
		OSWRITE(fcolor[0]); OSWRITE(fcolor[1]); OSWRITE(fcolor[2]);
	}
	void load(EMUFILE* is)
	{
		OSREAD(x); OSREAD(y); OSREAD(z); OSREAD(w);
		OSREAD(u); OSREAD(v);
		OSREAD(color[0]); OSREAD(color[1]); OSREAD(color[2]);
		OSREAD(fcolor[0]); OSREAD(fcolor[1]); OSREAD(fcolor[2]);
	}
};

// Task heap: was 100000. The DS holds at most 6144 vertices per frame
// (GBATEK); 20000 keeps >3x that for pre-clip submissions (this list also holds vertices of
// polygons the hardware would cull or clip away). Two lists are allocated (gfx3d.cpp
// `vertlists`), 52 bytes per VERT with 13e's objcoord, so this frees ~8.3MB of heap.
// SetVertex() refuses a vertex that could index past the end, and gfx3d_loadstate() drops
// the in-progress lists of an old savestate that holds more than this.
#define VERTLIST_SIZE 20000
static_assert(POLYLIST_SIZE >= VERTLIST_SIZE, "POLYLIST_SIZE must not be the binding limit");
struct VERTLIST {
	VERT list[VERTLIST_SIZE];
	int count;
};


struct VIEWPORT {
	int x, y, width, height;
	void decode(u32 v);
};

//ok, imagine the plane that cuts diagonally across a cube such that it clips
//out to be a hexagon. within that plane, draw a quad such that it cuts off
//four corners of the hexagon, and you will observe a decagon
#define MAX_CLIPPED_VERTS 10

class GFX3D_Clipper
{
public:
	
	struct TClippedPoly
	{
		int type; //otherwise known as "count" of verts
		POLY* poly;
		VERT clipVerts[MAX_CLIPPED_VERTS];
	};
	
	//the entry point for poly clipping
	void clipPoly(POLY* poly, VERT** verts);
	
	//the output of clipping operations goes into here.
	//be sure you init it before clipping!
	TClippedPoly *clippedPolys;
	int clippedPolyCounter;
	void reset() { clippedPolyCounter=0; }

private:
	TClippedPoly tempClippedPoly;
	TClippedPoly outClippedPoly;
	FORCEINLINE void clipSegmentVsPlane(VERT** verts, const int coord, int which);
	FORCEINLINE void clipPolyVsPlane(const int coord, int which);
};

//used to communicate state to the renderer
struct GFX3D{
	GFX3D():
		  polylist(0)
		, vertlist(0)		
		, fogColor(0)
		, fogOffset(0)		
		, fogShift(0)
		, shading(TOON)
		, activeFlushCommand(0)
		, pendingFlushCommand(0)
		, clearDepth(1)
		, clearColor(0)	
		, alphaTestRef(0)
		, enableTexturing(true)
		, enableAlphaTest(true)
		, enableAlphaBlending(true)
		, enableAntialiasing(false)
		, enableEdgeMarking(false)
		, enableClearImage(false)
		, enableFog(false)
		, enableFogAlphaOnly(false)
	{
		int i = ARRAY_SIZE(u16ToonTable) - 1;
		do{
			u16ToonTable[i] = 0;
			--i;
		}while(i >= 0);
	}

	static const u32 TOON = 0;
	static const u32 HIGHLIGHT = 1;
	
	int indexlist[POLYLIST_SIZE];
	POLYLIST* polylist;
	VERTLIST* vertlist;
	
	#include "PACKED.h"
	struct {
		u32 fogColor;
		u32 pad[3]; //for savestate compatibility as of 26-jul-09
	};
	#include "PACKED_END.h"

	u32 fogOffset;
	u32 fogShift;

	u32 shading;
	
	u32 activeFlushCommand;
	u32 pendingFlushCommand;
	
	u32 clearDepth;
	u32 clearColor;
	
	u16 u16ToonTable[32];
	
	u8 alphaTestRef;
	
	bool enableTexturing, enableAlphaTest, enableAlphaBlending,
		enableAntialiasing, enableEdgeMarking, enableClearImage, 
		enableFog, enableFogAlphaOnly;
	
	bool wbuffer, sortmode;
	// The savestate SFORMAT entries for the bools above (GSET..GSEO, GSWB, GSSM in
	// gfx3d.cpp) are 4 bytes wide (upstream had BOOL), so loading GSSM writes 3 bytes from
	// &sortmode. Without this slack that ran past the struct into the next .bss object,
	// whichever the linker put there: float16table[0] in some LTO layouts, which turned
	// every 0.0 vertex coordinate into 8.0 after an SM64DS savestate load (Task rslatch).
	// The earlier entries only overwrite bools that the following entries then restore.
	u8 sfLoadSlack[3];
};
extern GFX3D gfx3d;

//---------------------

extern CACHE_ALIGN u32 color_15bit_to_24bit[32768];
extern CACHE_ALIGN u32 color_15bit_to_24bit_reverse[32768];
extern CACHE_ALIGN u16 color_15bit_to_16bit_reverse[32768];
extern CACHE_ALIGN u8 mixTable555[32][32][32];
extern CACHE_ALIGN const int material_5bit_to_31bit[32];
extern CACHE_ALIGN const u8 material_5bit_to_8bit[32];
extern CACHE_ALIGN const u8 material_3bit_to_5bit[8];
extern CACHE_ALIGN const u8 material_3bit_to_6bit[8];
extern CACHE_ALIGN const u8 material_3bit_to_8bit[8];

//these contain the 3d framebuffer converted into the most useful format
//they are stored here instead of in the renderers in order to consolidate the buffers
extern CACHE_ALIGN u8 gfx3d_convertedScreen[256*192*4];
// Bumped every time gfx3d_convertedScreen is (re)written (gfx3d_VBlankEndSignal); GX Engine A's 3D-layer bake gate.
extern u32 g_gfx3dRenderSeq;
extern CACHE_ALIGN u8 gfx3d_convertedAlpha[256*192*2]; //see cpp for explanation of illogical *2

extern BOOL isSwapBuffers;

int _hack_getMatrixStackLevel(int);

void gfx3d_glFlush(u32 v);
// end GE commands

void gfx3d_glClearColor(u32 v);
void gfx3d_glFogColor(u32 v);
void gfx3d_glFogOffset (u32 v);
void gfx3d_glClearDepth(u32 v);
void gfx3d_glSwapScreen(u32 screen);
int gfx3d_GetNumPolys();
int gfx3d_GetNumVertex();
void gfx3d_UpdateToonTable(u8 offset, u16 val);
void gfx3d_UpdateToonTable(u8 offset, u32 val);
s32 gfx3d_GetClipMatrix (u32 index);
s32 gfx3d_GetDirectionalMatrix (u32 index);
void gfx3d_glAlphaFunc(u32 v);
u32 gfx3d_glGetPosRes(u32 index);
u16 gfx3d_glGetVecRes(u32 index);
// next3DSkip: the coming gfx3d_VBlankEndSignal will be a skipped 3D frame (frameskip).
void gfx3d_VBlankSignal(bool next3DSkip);
void gfx3d_VBlankEndSignal(bool skipFrame);
// A 3D frame held back in favour of the previous image (skip3d.h): is there one, and draw it after
// all (why: SKIP3D_R_*; no-op without one). Whatever needs the newest 3D output calls this first.
bool gfx3d_skipHeld();
void gfx3d_skipRelease(int why);
void gfx3d_drawHidden();
// The software raster of a frame the GX geometry pass can draw is deferred (see
// gfx3d_VBlankEndSignal). Anything reading gfx3d_convertedScreen directly calls
// gfx3d_ensureRendered() first; gfx3d_GetLineData*() already do.
void gfx3d_ensureRendered();
bool gfx3d_renderDeferred();
// gfx3d_convertedScreen holds the GX geometry pass's readback of the current frame (a
// deferred GxFast raster resolved on the GPU, gfx3d_ensureRendered), not rasterize.cpp's.
bool gfx3d_renderedByGx();
// CLEAR_COLOR / CLEAR_DEPTH as the raster of the current frame read them (snapshot at
// VBlank end, see gfx3d_rasterLatch in gfx3d.cpp); the GX geometry pass uses these, not
// the live registers a game may already have rewritten for the next frame.
u32 gfx3d_rasterClearColor();
u16 gfx3d_rasterToon(int i);   // TOON_TABLE entry i as the raster reads it (latched at VBlank end)
u32 gfx3d_rasterClearDepth();
// A VRAMCNT write is about to change what texture/palette VRAM the raster would read:
// resolves a deferred raster of a textured frame first.
void gfx3d_vramRemapBarrier();
// Task clearimage: texture VRAM changes only through a VRAMCNT remap (texture-mapped banks
// are not CPU-writable, captures need LCDC) or a savestate load/reset; this counter moves on
// each, so content snapshot from texture VRAM (the GX rear-plane clear image) can key on it.
u32 gfx3d_texVramGen();
// Task ge-lane: the stream-lane runs recorded with `pl` (GxFast; gfx3d.cpp's stream lane
// section) and their vertices; 0 (and NULLs) when it has none or the lane is compiled out.
int gfx3d_laneRuns(const POLYLIST *pl, const GeLaneRun **runs, const GeLaneVtx **vtx);
// Task polyrec: their GeLaneKeys (index k: runs[k]'s), valid while gfx3d_laneRuns returns them.
const GeLaneKey *gfx3d_laneKeys(const POLYLIST *pl);
void gfx3d_Control(u32 v);
void gfx3d_execute3D();
void gfx3d_sendCommandToFIFO(u32 val);
void gfx3d_sendCommandBlockToFIFO(u32 src, u32 srcinc, u32 dst, u32 dstinc, s32 todo);
void gfx3d_sendCommand(u32 cmd, u32 param);
void gfx3d_sendCommandWordsToFIFO(u32 off, const u32 *vals, u32 n);


//other misc stuff
void gfx3d_glGetMatrix(u32 mode, int index, float* dest);
void gfx3d_glGetLightDirection(u32 index, u32* dest);
void gfx3d_glGetLightColor(u32 index, u32* dest);

void gfx3d_GetLineData(int line, u8** dst);
void gfx3d_GetLineData15bpp(int line, u16** dst);

struct SFORMAT;
extern SFORMAT SF_GFX3D[];
void gfx3d_presavestate();   // before SF_GFX3D is written
void gfx3d_savestate(EMUFILE* os);
bool gfx3d_loadstate(EMUFILE* is, int size);
#define GFX3D_FLUSH_UNSAVED 0xFFFFFFFFu
void gfx3d_preloadstate();

void gfx3d_ClearStack();

#endif //_GFX3D_H_




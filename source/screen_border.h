/****************************************************************************
 * DiiS - screen_border.h
 *
 * A console's shell around the game's picture (setting "Screen border") and
 * the buttons on it. docs/ARCHITECTURE.md "Screen borders": how it is drawn,
 * how to add a button or a layout.
 *
 * The pictures are data/borders/<layout>.shl, made by tools/borders/pack.py.
 * Rectangles are pixels of the 640x480 canvas; the picture goes on for
 * XFB_PAD columns either side of it (xfb.h).
 ***************************************************************************/
#ifndef DIIS_SCREEN_BORDER_H
#define DIIS_SCREEN_BORDER_H

#include "types.h"

enum { BORDER_NONE, BORDER_SILVER, BORDER_GREY, BORDER_PURPLE, BORDER_N };   // 1..: the finishes' order in the .shl files

// What a shell button does (main.cpp borderAction()).
enum BorderAction { BA_NONE, BA_SAVE_STATE, BA_LOAD_STATE };

struct BorderRect { int x, y, w, h; };
// Something drawn over the shell this frame; it is copied out again when the rectangle or the stamp changes.
struct BorderOver { BorderRect r; u32 stamp; };

void borderBoot();                    // takes the memory: once, before the first game
void borderRequest(int finish);       // any time; the next present follows
bool borderOn(bool gba, int layout);  // a border is wanted, and there is one for this layout

// The drawing side: draw_thread under vidmutex, or the menu with draw_thread parked. The GPU must be done with the last picture.
bool borderSelect(bool gba, int layout);   // gets the wanted one ready; false: none, present as without borders
void borderInvalidate();              // something else has drawn in the XFBs
void borderDrawAll();                 // all of it, buttons at rest (the menu's picture)
void borderPresentBegin(int fb, const BorderOver *over, int n);   // before the game's picture: what of the shell XFB fb still needs
void borderPresentCopy(int fb);       // in place of the whole screen's copy: that, and the game's rectangles
void borderEdges(int fb, int keep);   // the columns GX cannot reach, border or black; keep: brightness, of 255

// The buttons, once per emulated frame: the cursor on the canvas (shown or not), its button held or not. What was clicked.
BorderAction borderButtons(bool gba, int layout, int x, int y, bool shown, bool down);
bool borderHover();                   // the cursor is over a button
void borderCancel();                  // the press under way clicks nothing

#endif // DIIS_SCREEN_BORDER_H

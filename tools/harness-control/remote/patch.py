#!/usr/bin/env python3
"""patch.py <tree>: remote control of the menus, applied to a COPY of the source."""
import shutil, sys, os
T = sys.argv[1] + '/source/'
shutil.copy(os.path.dirname(os.path.abspath(__file__)) + '/remote.cpp', T + 'remote.cpp')
def sub(f, a, b):
    s = open(T + f, encoding='latin-1').read(); assert s.count(a) == 1, (f, a)
    open(T + f, 'w', encoding='latin-1').write(s.replace(a, b))
n = open(T + 'harness/harness_net.cpp').read(); open(T + 'harness/harness_net.cpp', 'w').write('#define DIIS_HARNESS\n' + n)
sub('main.cpp', '\t\tdiisUpdateStart(argc > 0', '\t\textern void remoteInit(); remoteInit();\n\t\tdiisUpdateStart(argc > 0')
sub('gui/gui_screen.cpp', '\tWPADData *wd = WPAD_Data(0);\n', '\tWPADData *wd = WPAD_Data(0);\n\twd->ir.valid = 0;   // (a Wiimote lying about must not point at anything)\n')
sub('gui/gui_screen.cpp', '\ts_blocked &= held;\n', '\textern u32 remoteButtons(u32); held = remoteButtons(held);\n\tdirs = held & (GUI_BTN_UP | GUI_BTN_DOWN | GUI_BTN_LEFT | GUI_BTN_RIGHT);\n\ts_blocked &= held;\n')
sub('gui/gui_draw.cpp', '\tVIDEO_SetNextFramebuffer(xfb[currfb]);\n\tVIDEO_Flush();\n\tVIDEO_WaitVSync();\n',
    '\tVIDEO_SetNextFramebuffer(xfb[currfb]);\n\tVIDEO_Flush();\n\tVIDEO_WaitVSync();\n\textern void remoteShown(const void *, int, int); remoteShown(xfb[currfb], XFB_W, rmode->xfbHeight);\n')

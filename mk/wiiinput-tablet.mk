# libwiiinput: a USB pen tablet (Wacom, Huion, XP-Pen and others with a standard pen report) or the uDraw GameTablet is the stylus:
# the pen is where it is on the touch screen, touching the tablet touches the screen (source/input/wiiinput_tablet.cpp). Without
# this file tablets are not looked for.
# The three wraps hide a tablet from libogc's own mouse driver (so that a mouse works beside it, and the pen's reports are not
# stolen) and let the library read the uDraw: libwiiinput's README, "Pen tablets" and "uDraw GameTablet".
WIIINPUT_OPTS += WITH_TABLET=1
CFLAGS        += -DDIIS_WIIINPUT_TABLET
LDFLAGS       += -Wl,--wrap=classic_ctrl_handshake,--wrap=parse_event,--wrap=USB_GetDeviceList

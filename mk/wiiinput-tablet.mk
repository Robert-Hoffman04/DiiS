# libwiiinput: a USB pen tablet (Wacom, Huion, XP-Pen and others with a standard pen report) is the stylus, as the uDraw is
# (source/input/wiiinput_tablet.cpp). Without this file no USB tablet is looked for.
# The USB_GetDeviceList wrap hides a tablet from libogc's own mouse driver, so that a mouse works beside it and the pen's reports
# are not stolen: libwiiinput's README, "Pen tablets". The uDraw's two wraps are linked too (WITH_TABLET includes it).
WIIINPUT_OPTS += WITH_TABLET=1
CFLAGS        += -DDIIS_WIIINPUT_TABLET
LDFLAGS       += -Wl,--wrap=classic_ctrl_handshake,--wrap=parse_event,--wrap=USB_GetDeviceList

# libwiiinput: the uDraw GameTablet (on a Wii Remote) is the stylus: the pen is where it is on the touch screen, touching the
# tablet touches the screen (source/input/wiiinput_tablet.cpp). Without this file it is not looked for.
# The two wraps let the library read the uDraw, which libogc takes for a Classic Controller: libwiiinput's README,
# "uDraw GameTablet".
WIIINPUT_OPTS += WITH_UDRAW=1
CFLAGS        += -DDIIS_WIIINPUT_UDRAW
LDFLAGS       += -Wl,--wrap=classic_ctrl_handshake,--wrap=parse_event

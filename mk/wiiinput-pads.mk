# libwiiinput: GameCube controllers that are not in the console's ports (source/input/wiiinput_pads.cpp). Without this file they
# are left out.
#   the GameCube controller adapter for Wii U (WUP-028 and its copies), in the Wii U's Wii mode
#   USB game controllers with Nintendont's layouts: about forty built in, any other from sd:/controllers/VVVV_PPPP.ini
WIIINPUT_OPTS += WITH_GCADAPTER=1 WITH_HIDPADS=1
CFLAGS        += -DDIIS_WIIINPUT_PADS

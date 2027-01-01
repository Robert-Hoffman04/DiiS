# libwiiinput: a USB mouse moves the touch cursor (source/input/wiiinput_mouse.cpp), its left button is the stylus on the touch screen
# and A in the menus. Without this file the mouse is not looked for.
CFLAGS += -DDIIS_WIIINPUT_MOUSE

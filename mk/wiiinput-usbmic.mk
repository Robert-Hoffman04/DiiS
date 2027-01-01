# libwiiinput: a USB microphone (any USB audio class 1.0 one) as the DS's (source/input/wiiinput_mic.cpp, mic.cpp).
# A USB microphone is looked for before the Wii Speak.
WIIINPUT_OPTS += WITH_MIC=1 PMIC_FIRM=none
CFLAGS        += -DDIIS_WIIINPUT_USBMIC

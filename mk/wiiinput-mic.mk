# libwiiinput: a real microphone for the DS's (source/input/wiiinput_mic.cpp, mic.cpp). Without this file the microphone is only
# the blow button.
#   USB microphones: any USB audio class 1.0 one
#   the Wii Speak: it needs Nintendo's firmware, which is not part of DiiS or the library: DiiS/pmic_firm.bin on the SD card
WIIINPUT_OPTS += WITH_MIC=1 PMIC_FIRM=none
CFLAGS        += -DDIIS_WIIINPUT_MIC

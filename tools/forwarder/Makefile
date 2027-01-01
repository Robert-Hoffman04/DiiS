# forwarder.dol: the per-game forwarder, filled in by make_forwarder.py.
DEVKITPPC ?= /opt/devkitpro/devkitPPC
include $(DEVKITPPC)/wii_rules

CFLAGS  := -O2 -Wall $(MACHDEP) -I$(LIBOGC_INC)
LDLIBS  := -L$(LIBOGC_LIB) -lfat -logc -lm

forwarder.dol: forwarder.elf
forwarder.elf: main.c booter.s
	$(CC) $(CFLAGS) $^ $(LDLIBS) -o $@

clean:
	rm -f forwarder.elf forwarder.dol

.PHONY: clean

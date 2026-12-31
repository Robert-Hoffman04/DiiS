# Builds libwiiosk/lib/libwiiosk.a with DiiS's own devkitPPC and libogc.
# libwiiosk's Makefile includes libogc2's wii_rules; this one takes the plain
# devkitPro ones, so DiiS keeps needing only libogc. Run from libwiiosk/:
#   make -C libwiiosk -f ../mk/libwiiosk.mk
ifeq ($(strip $(DEVKITPPC)),)
$(error "Please set DEVKITPPC in your environment. export DEVKITPPC=<path to>devkitPro/devkitPPC")
endif
include $(DEVKITPPC)/wii_rules

AR       := $(PREFIX)ar
SOURCES  := source
BUILD    := build
LIBDIR   := lib
CFLAGS   := -O2 -Wall -Wextra -Wno-unused-parameter $(MACHDEP) -I$(CURDIR)/include -I$(LIBOGC_INC)
# osk_sdl.c and osk_syswiiu.c are the Wii U's
CFILES   := $(filter-out $(SOURCES)/osk_sdl.c $(SOURCES)/osk_syswiiu.c,$(wildcard $(SOURCES)/*.c)) $(wildcard $(SOURCES)/dict/*.c)
OFILES   := $(patsubst $(SOURCES)/%.c,$(BUILD)/%.o,$(CFILES))

all: $(LIBDIR)/libwiiosk.a
$(LIBDIR)/libwiiosk.a: $(OFILES) | $(LIBDIR)
	@echo archiving ... libwiiosk.a
	@rm -f $@
	@$(AR) -rcs $@ $^
$(BUILD)/%.o: $(SOURCES)/%.c | $(BUILD)
	@mkdir -p $(dir $@)
	@echo $(notdir $<)
	@$(CC) -MMD -MP $(CFLAGS) -c $< -o $@
$(BUILD) $(LIBDIR):
	@mkdir -p $@
.PHONY: all
-include $(OFILES:.o=.d)

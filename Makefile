#---------------------------------------------------------------------------------
# Clear the implicit built in rules
#---------------------------------------------------------------------------------
.SUFFIXES:
#---------------------------------------------------------------------------------
ifeq ($(strip $(DEVKITPPC)),)
$(error "Please set DEVKITPPC in your environment. export DEVKITPPC=<path to>devkitPPC")
endif

include $(DEVKITPPC)/wii_rules

#---------------------------------------------------------------------------------
# TARGET is the name of the output
# BUILD is the directory where object files & intermediate files will be placed
# SOURCES is a list of directories containing source code
# INCLUDES is a list of directories containing extra header files
#---------------------------------------------------------------------------------
# Output name is fixed (the repo folder keeps its historical name desmumewii)
TARGET		:=	diis
BUILD		:=	build
SOURCES		:=	source \
				source/addons source/utils source/gekko_utils \
				source/jit source/harness source/gx source/library \
				source/gui source/input
DATA		:=	data/gui data/borders
INCLUDES	:=

#---------------------------------------------------------------------------------
# options for code generation
#---------------------------------------------------------------------------------

# -fno-strict-aliasing / -fwrapv / -fno-aggressive-loop-optimizations:
# the DeSmuME core relies on type-punning, signed-overflow wraparound and
# out-of-bounds pointer arithmetic that was harmless under the 2012 GCC 4.x
# toolchain but is undefined behaviour that modern GCC (13+) exploits at -O3,
# miscompiling the GPU/renderer into a blank screen. These flags disable the
# offending assumptions and restore correct output. Do not remove them.
OPTFLAGS    =   -O3 -fno-strict-aliasing -fwrapv -fno-aggressive-loop-optimizations -flto=auto -funroll-loops

# TESTDEFS/TESTLDFLAGS: empty by default. Pass e.g.
#   make TESTDEFS="-DDIIS_FORCE_CORE=1 -DDIIS_FORCE_ROM"
# to skip the GUI menu and boot
# straight into sd:/DS/ROMS/test.nds for automated testing.

# The ARM9 + ARM7 trace JIT (source/jit/) is always compiled in: a plain  make
# builds it (-DDIIS_JIT, the master gate every JIT #ifdef checks). Whether it
# actually runs is a RUNTIME choice with two values -- Interpreter (both cores
# interpreted) or JIT (both cores JITted, the default) -- picked on the startup
# menu's CPU line or with the harness PKT_CTRL command  cpumode interp|jit  (see
# jitRequestMode() in source/jit/jit.h). Interpreter mode costs ~nothing over a
# JIT-less build: armInnerLoop is instantiated per mode, the MMU SMC hooks are
# one load+branch, and no JIT memory is allocated until the JIT first runs.
#
# NOJIT=1 is the one compile-time escape hatch:  make NOJIT=1  leaves the JIT
# out of the binary entirely (for bisecting a suspected JIT-infrastructure
# problem, or an interpreter-only build to compare against).
#
# JITDEFS: empty by default. Extra JIT debug/diagnostic defines only, e.g.
#   make JITDEFS="-DJIT_DIFFERENTIAL_TESTING"   (interpreter-vs-JIT soak)
#   make JITDEFS="-DJIT_CORE_COST_HISTO"        (per-core dispatch counters)
# These stay compile-time. Toggling NOJIT or JITDEFS needs a  make clean  --
# neither is tracked in the dependency files.
JITDEFS     ?=
ifeq ($(strip $(NOJIT)),1)
JITCORE     :=
else
JITCORE     :=  -DDIIS_JIT
endif

CFLAGS	    =   -D__BIG_ENDIAN__ -DENABLE_PAIRED_SINGLE -g $(OPTFLAGS) -fsigned-char -Wall $(MACHDEP) $(INCLUDE) $(TESTDEFS) $(JITCORE) $(JITDEFS)
CXXFLAGS	=	$(CFLAGS)
# .S files (jit_trampoline.S) are built with -x assembler-with-cpp and see only
# CPPFLAGS/ASFLAGS, not CFLAGS -- carry JITCORE/JITDEFS through so the
# DIIS_JIT guard reaches the assembler too.
ASFLAGS	    =	$(JITCORE) $(JITDEFS)
LDFLAGS	    =	-g $(MACHDEP) $(OPTFLAGS) -Wl,-Map,$(notdir $@).map $(TESTLDFLAGS)
# -DGX_TLUT_CHECK in TESTDEFS: source/gx/gx_tlut_check.cpp wraps these to check CI texture / TLUT ordering.
ifneq (,$(findstring -DGX_TLUT_CHECK,$(TESTDEFS)))
LDFLAGS	    +=	-Wl,--wrap=GX_LoadTlut,--wrap=GX_LoadTexObj,--wrap=GX_Begin
endif
# -DGX_RACE_CHECK in TESTDEFS (not together with GX_TLUT_CHECK): source/gx/gx_race_check.cpp wraps the calls that make the GPU read or write memory.
ifneq (,$(findstring -DGX_RACE_CHECK,$(TESTDEFS)))
LDFLAGS	    +=	-Wl,--wrap=GX_LoadTlut,--wrap=GX_LoadTexObj,--wrap=GX_CallDispList,--wrap=GX_BeginDispList,--wrap=GX_EndDispList
LDFLAGS	    +=	-Wl,--wrap=GX_CopyTex,--wrap=GX_SetTexCopyDst,--wrap=GX_InvalidateTexAll,--wrap=GX_DrawDone
endif
# -DDIIS_MEMTRACK in TESTDEFS: source/mem_track.cpp records every live heap block and its callers.
ifneq (,$(findstring -DDIIS_MEMTRACK,$(TESTDEFS)))
LDFLAGS	    +=	-Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=memalign,--wrap=free
endif

#---------------------------------------------------------------------------------
# any extra libraries we wish to link with the project
#---------------------------------------------------------------------------------
LIBS        := -lz -lfat -linput-wii -lwiiuse -lbte -logc -lm -lwiikeyboard

#---------------------------------------------------------------------------------
# libwiiinput (the libwiiinput/ submodule: git submodule update --init): the
# controllers beyond the Wii's own, a USB mouse, pen tablets and microphones.
# The library is built by its own Makefile into libwiiinput/lib. What it
# builds in is set in mk/wiiinput-*.mk, one small file for each part:
# each adds its libwiiinput option to WIIINPUT_OPTS, its DIIS_WIIINPUT_*
# define to CFLAGS, and any link flags it needs to LDFLAGS. Without a
# file its driver is left out, and so is the source that uses it.
#---------------------------------------------------------------------------------
DIIS_ROOT   := $(patsubst %/,%,$(dir $(abspath $(firstword $(MAKEFILE_LIST)))))
WIIINPUT_DIR := $(DIIS_ROOT)/libwiiinput
WIIINPUT_OPTS :=
-include $(wildcard $(DIIS_ROOT)/mk/wiiinput-*.mk)

#---------------------------------------------------------------------------------
# list of directories containing libraries, this must be the top level containing
# include and lib
#---------------------------------------------------------------------------------
LIBDIRS	:= $(PORTLIBS) $(WIIINPUT_DIR)

#---------------------------------------------------------------------------------
# libwiiupdate (the libwiiupdate/ submodule: git submodule update --init): looks on
# GitHub for a newer release and installs it in place (source/update/). It builds
# with its own Makefile into libwiiupdate/lib, against the libogc this build links.
# The version it compares with is the one in res/hbc/meta.xml (what the release
# zip carries too); make DIIS_VERSION=0.0.1 pretends to be older, to see the popup.
#---------------------------------------------------------------------------------
UPDATE_ROOT := $(patsubst %/,%,$(dir $(abspath $(firstword $(MAKEFILE_LIST)))))
UPDATE_DIR  := $(UPDATE_ROOT)/libwiiupdate
SOURCES     += source/update
LIBDIRS     += $(UPDATE_DIR)
LIBS        := -lwiiupdate $(LIBS)
DIIS_VERSION := $(or $(DIIS_VERSION),$(shell sed -n 's:.*<version>v\{0,1\}\([^<]*\)</version>.*:\1:p' $(UPDATE_ROOT)/res/hbc/meta.xml | head -1))
CFLAGS      += -DDIIS_VERSION=\"$(DIIS_VERSION)\"

#---------------------------------------------------------------------------------
# no real need to edit anything past this point unless you need to add additional
# rules for different file extensions
#---------------------------------------------------------------------------------
ifneq ($(BUILD),$(notdir $(CURDIR)))
#---------------------------------------------------------------------------------

export OUTPUT	:=	$(CURDIR)/$(TARGET)

export VPATH	:=	$(foreach dir,$(SOURCES),$(CURDIR)/$(dir)) \
					$(foreach dir,$(DATA),$(CURDIR)/$(dir))

export DEPSDIR	:=	$(CURDIR)/$(BUILD)

#---------------------------------------------------------------------------------
# automatically build a list of object files for our project
#---------------------------------------------------------------------------------
CFILES		:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
CPPFILES	:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.cpp)))
sFILES		:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.s)))
SFILES		:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.S)))
BINFILES	:=	$(foreach dir,$(DATA),$(notdir $(wildcard $(dir)/*.*)))

#---------------------------------------------------------------------------------
# use CXX for linking C++ projects, CC for standard C
#---------------------------------------------------------------------------------
ifeq ($(strip $(CPPFILES)),)
	export LD	:=	$(CC)
else
	export LD	:=	$(CXX)
endif

export OFILES	:=	$(addsuffix .o,$(BINFILES)) \
					$(CPPFILES:.cpp=.o) $(CFILES:.c=.o) \
					$(sFILES:.s=.o) $(SFILES:.S=.o) \
					$(CURDIR)/source/gekko_utils/ehcmodule.elf.o

#---------------------------------------------------------------------------------
# build a list of include paths
#---------------------------------------------------------------------------------
export INCLUDE	:=	$(foreach dir,$(INCLUDES), -iquote $(CURDIR)/$(dir)) \
					$(foreach dir,$(LIBDIRS),-I$(dir)/include) \
					-I$(CURDIR)/$(BUILD) \
					-I$(LIBOGC_INC)

#---------------------------------------------------------------------------------
# build a list of library paths
#---------------------------------------------------------------------------------
export LIBPATHS	:=	$(foreach dir,$(LIBDIRS),-L$(dir)/lib) \
					-L$(LIBOGC_LIB)

export OUTPUT	:=	$(CURDIR)/$(TARGET)
.PHONY: $(BUILD) clean wiiupdate-lib wiiupdate-clean
$(BUILD): wiiupdate-lib
clean: wiiupdate-clean
wiiupdate-lib:
	@[ -f $(UPDATE_DIR)/Makefile ] || { echo "libwiiupdate is missing: run  git submodule update --init"; exit 1; }
	@$(MAKE) --no-print-directory -C $(UPDATE_DIR)
wiiupdate-clean:
	@[ ! -f $(UPDATE_DIR)/Makefile ] || rm -rf $(UPDATE_DIR)/build $(UPDATE_DIR)/lib

#---------------------------------------------------------------------------------
$(BUILD): wiiinput-lib
	@[ -d $@ ] || mkdir -p $@
	@make --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile
#---------------------------------------------------------------------------------
# libwiiinput, against the libogc this build links (the one wii_rules names)
#---------------------------------------------------------------------------------
.PHONY: wiiinput-lib
wiiinput-lib:
	@[ -f $(WIIINPUT_DIR)/Makefile ] || { echo "libwiiinput is missing: run  git submodule update --init"; exit 1; }
	@$(MAKE) --no-print-directory -C $(WIIINPUT_DIR) LIBOGC=$(patsubst %/include,%,$(LIBOGC_INC)) $(WIIINPUT_OPTS)

#---------------------------------------------------------------------------------
clean:
	@echo clean ...
	@rm -fr $(BUILD) $(OUTPUT).elf $(OUTPUT).dol
	@[ ! -f $(WIIINPUT_DIR)/Makefile ] || $(MAKE) --no-print-directory -C $(WIIINPUT_DIR) clean

#---------------------------------------------------------------------------------
run:
	wiiload $(TARGET).dol


#---------------------------------------------------------------------------------
else

DEPENDS	:=	$(OFILES:.o=.d)

#---------------------------------------------------------------------------------
# main targets
#---------------------------------------------------------------------------------
$(OUTPUT).dol: $(OUTPUT).elf
$(OUTPUT).elf: $(OFILES)

#---------------------------------------------------------------------------------
# This rule links in binary data with the .png extension
#---------------------------------------------------------------------------------
%.png.o	:	%.png
#---------------------------------------------------------------------------------
	@echo $(notdir $<)
	$(bin2o)

-include $(DEPENDS)

#---------------------------------------------------------------------------------
# Screen borders (tools/borders/pack.py)
#---------------------------------------------------------------------------------
%.shl.o	:	%.shl
#---------------------------------------------------------------------------------
	@echo $(notdir $<)
	$(bin2o)

-include $(DEPENDS)

#---------------------------------------------------------------------------------
# This rule links in binary data with the .ttf extension
#---------------------------------------------------------------------------------
%.ttf.o	:	%.ttf
#---------------------------------------------------------------------------------
	@echo $(notdir $<)
	$(bin2o)

-include $(DEPENDS)

#---------------------------------------------------------------------------------
# This rule links in binary data with the .mp3 extension
#---------------------------------------------------------------------------------
%.mp3.o	:	%.mp3
#---------------------------------------------------------------------------------
	@echo $(notdir $<)
	$(bin2o)

-include $(DEPENDS)

#---------------------------------------------------------------------------------
endif
#---------------------------------------------------------------------------------

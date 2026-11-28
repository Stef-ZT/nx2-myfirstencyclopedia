#---------------------------------------------------------------------------------
# myfirstencyclopedia.nro: My First Encyclopedia / LexiKIDS (Knowledge Adventure, 1996) for the Switch 2 (libounce, OunceVK).
# The program (ACER.EXE) and all data are read from the user's disc image at run time: the nro holds only our code
# (lk_cpu32.c interprets the 32-bit program, lk_cpu16.c the 16-bit Paint). Inputs: ../src, host_switch2.cpp.
# Build in the lk-switch2 image (docker/switch2.Dockerfile):
#   docker run --rm --user $(id -u):$(id -g) -v "$PWD":/work/port -w /work/port/switch2 lk-switch2 \
#     bash -c 'export DEVKITPRO=/opt/devkitpro PATH=/opt/devkitpro/devkitA64/bin:$PATH; make -j8'
# SD card: any folder, e.g. sdmc:/switch/myfirstencyclopedia/, holding the nro and the disc image (.iso, or .cue + .bin).
#---------------------------------------------------------------------------------
.SUFFIXES:
ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment. export DEVKITPRO=<path to>/devkitpro")
endif
TOPDIR ?= $(CURDIR)
include $(DEVKITPRO)/libounce/switch2_rules

APP_TITLE	:=	My First Encyclopedia
APP_AUTHOR	:=	STEF-ZT
APP_VERSION	:=	0.1.0
TARGET		:=	myfirstencyclopedia

REPO	:=	$(abspath $(TOPDIR)/..)
BUILD	:=	$(REPO)/out/switch2/build
SOURCES	:=	$(REPO)/src $(TOPDIR)
CFILES	:=	lk_rt.c lk_win16.c lk_snd.c lk_midi.c lk_kaload.c lk_cpu16.c lk_paint.c lk_cpu32.c lk_acer.c lk_vfs.c
CPPFILES	:=	host_switch2.cpp
SFILES	:=

OPT		?=	-O2
ARCH	:=	$(SWITCH2_CPU) -mtp=soft -fPIE
CFLAGS	:=	$(OPT) -g1 -ffunction-sections -fdata-sections $(ARCH) -w -fno-strict-aliasing -fwrapv \
			-fno-delete-null-pointer-checks $(INCLUDE) -D__SWITCH__ -D__SWITCH2__ -DLK_INTERP -I$(REPO)/src
CXXFLAGS	:=	$(CFLAGS) -std=gnu++17 -fno-exceptions -fno-rtti
ASFLAGS	:=	$(ARCH)
LDFLAGS	=	-specs=$(LIBNX)/switch.specs $(ARCH) -Wl,--gc-sections -Wl,-Map,$(notdir $*.map) -Wl,--wrap=pthread_detach -pthread
LIBS	:=	$(DEVKITPRO)/portlibs/switch2/lib/libouncevk.a -lnx -lstdc++ -lm
LIBDIRS	:=	$(PORTLIBS) $(LIBNX)

ifneq ($(notdir $(BUILD)),$(notdir $(CURDIR)))
export OUTPUT	:=	$(REPO)/out/switch2/$(TARGET)
export TOPDIR	:=	$(CURDIR)
export VPATH	:=	$(SOURCES)
export DEPSDIR	:=	$(BUILD)
export LD	:=	$(CXX)
export OFILES	:=	$(CFILES:.c=.o) $(CPPFILES:.cpp=.o) $(SFILES:.S=.o)
export INCLUDE	:=	$(foreach dir,$(LIBDIRS),-I$(dir)/include) -I$(BUILD)
export LIBPATHS	:=	$(foreach dir,$(LIBDIRS),-L$(dir)/lib)
export APP_ICON	:=	$(TOPDIR)/icon.jpg
export NROFLAGS	+=	$(if $(wildcard $(APP_ICON)),--icon=$(APP_ICON)) --nacp=$(OUTPUT).nacp

.PHONY: $(BUILD) clean all
all: $(BUILD)
$(BUILD):
	@mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile
clean:
	@rm -fr $(BUILD) $(OUTPUT).nro $(OUTPUT).nacp $(OUTPUT).elf
else
DEPENDS	:=	$(OFILES:.o=.d)
all	:	$(OUTPUT).nro
$(OUTPUT).nro	:	$(OUTPUT).elf $(OUTPUT).nacp
$(OUTPUT).elf	:	$(OFILES)
# the interpreter loop: keep one indirect jump per handler (threaded dispatch), GCC would merge them otherwise
lk_cpu32.o: CFLAGS += -fno-gcse -fno-crossjumping
-include $(DEPENDS)
endif

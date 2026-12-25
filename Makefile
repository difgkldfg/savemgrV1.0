# ============================================================
#  SAVEMGR.ELF v1.0 - PS2 memory card <-> USB save manager
#  Full 5-stage build: GS UI + libmc + libpad + BDM USB mass0:
#  Build with the ps2dev/ps2dev Docker image (see README.md)
# ============================================================

EE_BIN = SAVEMGR.ELF

# --- IRX modules embedded into the ELF ----------------------
# Loaded from the ps2sdk install at build time via bin2c.
IRX_MODULES = iomanX fileXio sio2man mcman mcserv padman \
              bdm bdmfs_fatfs usbd usbmass_bd
IRX_C       = $(addsuffix _irx.c,$(IRX_MODULES))
IRX_O       = $(addsuffix _irx.o,$(IRX_MODULES))

EE_OBJS = main.o gfx.o mc_ops.o usb_ops.o $(IRX_O)
EE_LIBS = -ldraw -lgraph -ldma -lmc -lpad -lfileXio -lpatches

# Include paths (harmless if already installed into ee/include)
EE_INCS += -I$(PS2SDK)/ee/rpc/memorycard/include \
           -I$(PS2SDK)/ee/rpc/pad/include \
           -I$(PS2SDK)/ee/rpc/filexio/include

EE_CFLAGS += -O2 -Wall -DNEWLIB_PORT_AWARE

BIN2C ?= bin2c

all: $(EE_BIN)

# Embed an IRX module: foo.irx -> C array  unsigned char foo_irx[]
# plus  unsigned int size_foo_irx
%_irx.c: $(PS2SDK)/iop/irx/%.irx
	$(BIN2C) $< $@ $(subst .irx,,$(notdir $<))_irx

clean:
	rm -f $(EE_BIN) $(EE_OBJS) $(IRX_C)

.PHONY: all clean
.SECONDARY: $(IRX_C)

include $(PS2SDK)/samples/Makefile.pref
include $(PS2SDK)/samples/Makefile.eeglobal

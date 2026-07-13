# Makefile for GifCam (BlocksDS)
#
# Requires BlocksDS to be installed and $BLOCKSDS (and $BLOCKSDSEXT, if you
# used the default installer) to be set in your environment.
# Setup instructions: https://blocksds.skylyrac.net/docs/setup/

ifeq ($(strip $(BLOCKSDS)),)
$(error "BLOCKSDS is not set. Install BlocksDS and set the env var. See https://blocksds.skylyrac.net/docs/setup/")
endif

# Name of the resulting NDS file
NAME := gifcam

GAME_TITLE    := GifCam
GAME_SUBTITLE :=
GAME_AUTHOR   := Homebrew
# Icon shown in TWiLight Menu++, Unlaunch's file browser, etc. Resized to
# 32x32 (the standard NDS/DSi icon size) from the original upload -- ndstool
# handles the color-depth conversion (classic NDS icons are 16-color) on
# its own, so the source PNG doesn't need to be pre-quantized.
GAME_ICON     := icon.png

# This app needs DSi-exclusive features (the camera), so target DSi mode.
TARGET := nds

SOURCEDIRS := source

# Note: earlier versions of this Makefile pointed ARM7ELF at a
# "arm7_dsi_maxmod.elf" file. That filename was never confirmed to actually
# exist in BlocksDS and has been removed. Per BlocksDS's own documentation,
# DSi camera access goes through the standard FIFO_CAMERA channel, which the
# *default* ARM7 core already handles -- no special ARM7 core should be
# needed just for the camera (unlike DSWiFi or LibXM7, which do need one).
# If you specifically need Maxmod for audio too, uncomment the line below
# (this is the default core BlocksDS ships for ARM9-only projects):
# ARM7ELF := $(BLOCKSDS)/sys/arm7/main_core/arm7_dswifi_maxmod.elf

include $(BLOCKSDS)/sys/default_makefiles/rom_arm9/Makefile

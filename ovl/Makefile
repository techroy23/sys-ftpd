#---------------------------------------------------------------------------------
# sys-ftpd status overlay
# Built with ppkantorski/libultrahand (see lib/libultrahand)
#---------------------------------------------------------------------------------
.SUFFIXES:

ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment. export DEVKITPRO=<path to>/devkitpro")
endif

TOPDIR ?= $(CURDIR)
include ${TOPDIR}/lib/libultrahand/ultrahand_rules.mk

#---------------------------------------------------------------------------------
APP_TITLE	:= sys-ftpd status
APP_AUTHOR	:= techroy23
APP_VERSION	:= 1.1.1
TARGET		:= sys-ftpd
BUILD		:= build
SOURCES		:= source
INCLUDES	:= source
NO_ICON		:= 1

include ${TOPDIR}/lib/libultrahand/ultrahand.mk

#---------------------------------------------------------------------------------
ARCH	:=	-march=armv8-a+simd+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE

CFLAGS	:=	-g -Wall -O2 -ffunction-sections -fdata-sections \
			-fomit-frame-pointer -fno-strict-aliasing -falign-functions=16 \
			$(ARCH) $(DEFINES)

CFLAGS	+=	$(INCLUDE) -D__SWITCH__ -D_FORTIFY_SOURCE=2

CXXFLAGS	:=	$(CFLAGS) -std=c++23 -Wno-dangling-else -ffast-math -fno-rtti -fno-exceptions

ASFLAGS	:=	$(ARCH)
LDFLAGS	=	-specs=$(DEVKITPRO)/libnx/switch.specs $(ARCH) -Wl,-Map,$(notdir $*.map)

LIBS	:=	-lcurl -lz -lminizip -lmbedtls -lmbedx509 -lmbedcrypto -lnx

#---------------------------------------------------------------------------------
LIBDIRS	:=	$(PORTLIBS) $(LIBNX)

#---------------------------------------------------------------------------------
include $(TOPDIR)/lib/libultrahand/ultrahand_overlay.mk

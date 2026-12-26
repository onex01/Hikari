TARGET := hikari_net_test
SOURCE_ROOT := ../../src
CERTIFICATE := ../../assets/certs/isrg-root-x1.pem
OBJS := net_test.o log.o psp_net.o ark_rng_stub.o https.o api_ca.o http_response.o api.o osk.o catalog_ui.o ui_font.o ui_font_data.o artwork.o settings.o diagnostics.o playback.o playback_url.o tilefinch_media.o

vpath %.c $(SOURCE_ROOT) $(SOURCE_ROOT)/net
vpath %.S $(SOURCE_ROOT) $(SOURCE_ROOT)/net
INCDIR := $(SOURCE_ROOT) $(SOURCE_ROOT)/net

BUILD_PRX := 1
PSP_LARGE_MEMORY := 0
CFLAGS := -std=gnu11 -O2 -Wall -Wextra -MMD -MP -DHIKARI_WIFI_PROFILE=$(WIFI_PROFILE)
ASFLAGS := -DHIKARI_API_CA_PEM='"$(CERTIFICATE)"'
# mbedTLS 2.28 calls time() to check X.509 validity. Supply Hikari's UTC clock.
LDFLAGS := -Wl,--wrap=time,-u,sceUtilityGetSystemParamInt
LIBS := -lcjson -lmbedtls -lmbedx509 -lmbedcrypto -lpspnet_inet -lpspnet_resolver \
        -lpspwlan -lpsputility -lpsprtc -lpspgu -lfreetype -lpng -lz -lbz2 -lturbojpeg -lpsppower

EXTRA_TARGETS := EBOOT.PBP
PSP_EBOOT_TITLE := Hikari 0.3.0
PSP_EBOOT_ICON := ../../assets/branding/ICON0.PNG
EXTRA_CLEAN := $(OBJS:.o=.d)

ifneq ($(strip $(PSPDEV)),)
export PATH := $(PSPDEV)/bin:$(PATH)
endif
PSP_CONFIG := $(if $(strip $(PSPDEV)),$(PSPDEV)/bin/psp-config,psp-config)
PSPDEV ?= $(shell "$(PSP_CONFIG)" --pspdev-path 2>/dev/null)
PSPSDK := $(shell "$(PSP_CONFIG)" --pspsdk-path 2>/dev/null)
ifeq ($(strip $(PSPSDK)),)
$(error PSPSDK not found; set PSPDEV or add its bin directory to PATH)
endif
INCDIR += $(PSPDEV)/psp/include/freetype2
include $(PSPSDK)/lib/build.mak

$(OBJS) $(PSP_EBOOT_SFO): ../../mk/psp.mk
api_ca.o: $(CERTIFICATE)
ui_font_data.o: ../../assets/fonts/DejaVuSans.ttf ../../assets/fonts/Symbola-ui.ttf ../../assets/fonts/Droid-ui.ttf
$(PSP_EBOOT): $(PSP_EBOOT_ICON)
-include $(OBJS:.o=.d)

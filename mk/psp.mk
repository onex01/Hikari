TARGET := hikari_net_test
SOURCE_ROOT := ../../src
CERTIFICATE := ../../assets/certs/isrg-root-x1.pem
OBJS := net_test.o log.o psp_net.o ark_rng_stub.o https.o api_ca.o http_response.o api.o osk.o catalog_ui.o ui_font.o ui_font_data.o artwork.o settings.o diagnostics.o playback.o playback_url.o native_hls.o native_ts.o native_imports.o native_codec.o native_avc.o native_player.o native_software.o
OBJS += home_hubs.o power_state.o catalog_disk.o history_queue.o storage_sync.o catalog_shutdown.o

vpath %.c $(SOURCE_ROOT) $(SOURCE_ROOT)/net
vpath %.S $(SOURCE_ROOT) $(SOURCE_ROOT)/net
FFMPEG := ../../build/ffmpeg/ffmpeg-6.1.2
INCDIR := $(FFMPEG) $(SOURCE_ROOT) $(SOURCE_ROOT)/net

BUILD_PRX := 1
# Follow the SDK mode for expanded user RAM on supported CFW hardware.
# Mode 2 keeps the firmware policy for PSP-1000 instead of requiring extra RAM.
PSP_LARGE_MEMORY := 2
HIKARI_VERSION := $(strip $(file < ../../VERSION))
CFLAGS := -std=gnu11 -O2 -Wall -Wextra -MMD -MP -DHIKARI_VERSION='"$(HIKARI_VERSION)"'
MEDIA_CERTS := ../../assets/certs/gts-root-r4.pem ../../assets/certs/globalsign-root-ca.pem
ASFLAGS := -DHIKARI_GTS_CA_PEM='"$(word 1,$(MEDIA_CERTS))"' -DHIKARI_GLOBALSIGN_CA_PEM='"$(word 2,$(MEDIA_CERTS))"'  -DHIKARI_API_CA_PEM='"$(CERTIFICATE)"'
# mbedTLS 2.28 calls time() to check X.509 validity. Supply Hikari's UTC clock.
LDFLAGS := -Wl,--wrap=time,-u,sceUtilityGetSystemParamInt
LIBS := $(FFMPEG)/libavformat/libavformat.a $(FFMPEG)/libavcodec/libavcodec.a $(FFMPEG)/libavutil/libavutil.a -lm -lcjson -lmbedtls -lmbedx509 -lmbedcrypto -lpspnet_resolver \
        -lpspwlan -lpsprtc -lpspgu -lfreetype -lpng -lz -lbz2 -lturbojpeg -lpsppower -lpspaudio -lpspaudiocodec -Wl,--whole-archive -lpsputility -lpspnet_inet -Wl,--no-whole-archive

EXTRA_TARGETS := EBOOT.PBP
PSP_EBOOT_TITLE := Hikari $(HIKARI_VERSION)
PSP_EBOOT_ICON := ../../assets/branding/ICON0.PNG
EXTRA_CLEAN := $(OBJS:.o=.d) .wifi-profile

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

$(TARGET).elf: $(FFMPEG)/libavformat/libavformat.a $(FFMPEG)/libavcodec/libavcodec.a $(FFMPEG)/libavutil/libavutil.a
$(OBJS) $(PSP_EBOOT_SFO): ../../mk/psp.mk ../../VERSION
net_test.o: CFLAGS += -DHIKARI_WIFI_PROFILE=$(WIFI_PROFILE)
net_test.o: .wifi-profile
# A custom BUILD_DIR can be reused for a different profile, including back
# and forth. Update the single stamp only when its content actually changes.
.PHONY: force_wifi_profile
.wifi-profile: force_wifi_profile
	@printf '%s\n' '$(WIFI_PROFILE)' | cmp -s - $@ || printf '%s\n' '$(WIFI_PROFILE)' > $@
api_ca.o: $(CERTIFICATE) $(MEDIA_CERTS)
ui_font_data.o: ../../assets/fonts/DejaVuSans.ttf ../../assets/fonts/Symbola-ui.ttf ../../assets/fonts/Droid-ui.ttf
$(PSP_EBOOT): $(PSP_EBOOT_ICON)
-include $(OBJS:.o=.d)

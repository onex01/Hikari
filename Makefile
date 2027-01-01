.DEFAULT_GOAL := all

WIFI_PROFILE ?= 1
VALID_PROFILES := 1 2 3 4 5 6 7 8 9
ifeq ($(and $(filter 1,$(words $(WIFI_PROFILE))),$(filter $(VALID_PROFILES),$(WIFI_PROFILE))),)
$(error WIFI_PROFILE must be an integer from 1 to 9)
endif

BUILD_DIR := build/profile-$(WIFI_PROFILE)
PSP_MAKE = $(MAKE) --no-print-directory -C "$(BUILD_DIR)" -f ../../mk/psp.mk WIFI_PROFILE=$(WIFI_PROFILE)
FFMPEG_DIR := build/ffmpeg/ffmpeg-6.1.2
FFMPEG_LIBS := $(FFMPEG_DIR)/libavformat/libavformat.a $(FFMPEG_DIR)/libavcodec/libavcodec.a \
               $(FFMPEG_DIR)/libavutil/libavutil.a

.PHONY: all clean rebuild test help

all: $(FFMPEG_LIBS) | $(BUILD_DIR)
	+$(PSP_MAKE) all

$(FFMPEG_LIBS) &: tools/build-ffmpeg.sh
	PSPDEV="$(or $(PSPDEV),$(shell psp-config --pspdev-path))" sh tools/build-ffmpeg.sh

$(BUILD_DIR):
	mkdir -p "$@"

clean:
ifneq ($(wildcard $(BUILD_DIR)),)
	+$(PSP_MAKE) clean
endif

rebuild:
	+$(MAKE) clean
	+$(MAKE) all

test:
	sh tests/run.sh

help:
	@echo 'make [WIFI_PROFILE=1]         Build build/profile-1/EBOOT.PBP (default)'
	@echo 'make clean [WIFI_PROFILE=1]   Clean the selected profile'
	@echo 'make rebuild [WIFI_PROFILE=1] Clean and rebuild the selected profile'
	@echo 'make test                    Run host-side C tests with sanitizers'

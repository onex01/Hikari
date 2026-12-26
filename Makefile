.DEFAULT_GOAL := all

WIFI_PROFILE ?= 1
VALID_PROFILES := 1 2 3 4 5 6 7 8 9
ifeq ($(and $(filter 1,$(words $(WIFI_PROFILE))),$(filter $(VALID_PROFILES),$(WIFI_PROFILE))),)
$(error WIFI_PROFILE must be an integer from 1 to 9)
endif

BUILD_DIR := build/profile-$(WIFI_PROFILE)
PSP_MAKE = $(MAKE) --no-print-directory -C "$(BUILD_DIR)" -f ../../mk/psp.mk WIFI_PROFILE=$(WIFI_PROFILE)

.PHONY: all clean rebuild help

all: | $(BUILD_DIR)
	+$(PSP_MAKE) all

$(BUILD_DIR):
	mkdir -p "$@"

clean:
ifneq ($(wildcard $(BUILD_DIR)),)
	+$(PSP_MAKE) clean
endif

rebuild:
	+$(MAKE) clean
	+$(MAKE) all

help:
	@echo 'make [WIFI_PROFILE=1]         Build build/profile-1/EBOOT.PBP (default)'
	@echo 'make clean [WIFI_PROFILE=1]   Clean the selected profile'
	@echo 'make rebuild [WIFI_PROFILE=1] Clean and rebuild the selected profile'

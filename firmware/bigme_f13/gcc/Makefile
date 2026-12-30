#
# Hokku Bigme F13 firmware build
#
# Build from this directory with:
#   make [XR872_SDK=/path/to/xr872_sdk] [HOKKU_TRIAL=1]
#
# The application is shared by the XR872 screens (firmware/common/xr872);
# this directory supplies the F13 hardware (board.h, epd.c, led.c, board.c).
# HOKKU_TRIAL=1 builds the serial-only trial image (hokku_app.c "Trial image"):
# from slot 1 only, it points the boot cfg at slot 0, reads that back or enters
# the ROM download mode, and then offers only `status` and `upgrade`.
# The objects do not record it, so switching needs a clean build
# (ci-build.sh always cleans).
#
PROJECT := hokku_bigme_f13

HOKKU_TRIAL ?= 0
HOKKU_TRIAL_MODE ?= serial
ifeq ($(HOKKU_TRIAL),1)
PRJ_EXTRA_SYMBOLS += -DHOKKU_BIGME_F13=1 -DHOKKU_TRIAL=1
ifeq ($(HOKKU_TRIAL_MODE),watchdog)
PRJ_EXTRA_SYMBOLS += -DHOKKU_TRIAL_WATCHDOG=1
else ifeq ($(HOKKU_TRIAL_MODE),panel)
PRJ_EXTRA_SYMBOLS += -DHOKKU_TRIAL_PANEL=1
else ifeq ($(HOKKU_TRIAL_MODE),network)
PRJ_EXTRA_SYMBOLS += -DHOKKU_TRIAL_NETWORK=1
else ifeq ($(HOKKU_TRIAL_MODE),guarded)
PRJ_EXTRA_SYMBOLS += -DHOKKU_TRIAL_NETWORK=1 -DHOKKU_GUARDED=1
else ifneq ($(HOKKU_TRIAL_MODE),serial)
$(error Unknown HOKKU_TRIAL_MODE)
endif
else ifeq ($(HOKKU_TRIAL),0)
ifneq ($(HOKKU_TRIAL_MODE),serial)
$(error Diagnostic modes require HOKKU_TRIAL=1)
endif
PRJ_EXTRA_SYMBOLS += -DHOKKU_BIGME_F13=1 -DHOKKU_TRIAL=0
else
$(error HOKKU_TRIAL must be 0 or 1, got '$(HOKKU_TRIAL)')
endif

include ../../common/xr872/hokku_xr872.mk

ifeq ($(HOKKU_TRIAL),0)
# platform_init_level1 otherwise starts WLAN before the application can
# recover a torn station record. Trials deliberately have RAM-only sysinfo.
LD_FLAGS += -Wl,--wrap,sysinfo_init
endif

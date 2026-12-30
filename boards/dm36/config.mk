# SPDX-License-Identifier: MIT
# Copyright (c) 2026 The RadioFoundry Authors
include boards/dm32/config.mk
# No GPS leaves room for French, which the shared settings leave out
MAXIMAL_SKIP := $(filter-out LANG_FR LANG_DEFAULT_FR,$(MAXIMAL_SKIP))
MAXIMAL_SKIP += BT # the Bluetooth module is optional on the bench
BOARD_DEFAULT_OFF += BT01 # the framed control session is opt-in
CONFIG_BT01 ?= n
# Hands-free audio with the control link: only its command set opens the audio link
CONFIG_BT_AUDIO ?= $(CONFIG_BT01)
BOARD_NOT_WRITTEN := $(filter-out BT_AUDIO,$(BOARD_NOT_WRITTEN))
BOARD_DEFAULT_OFF += BT_AUDIO # opt-in with it
CONFIG_VIBRATE ?= n
BOARD_NOT_WRITTEN += VIBRATE # the motor is held off at boot
CONFIG_GPS ?= n
BOARD_UNSUPPORTED += GPS # no GPS module in the photos or manual
BOARD_UNSUPPORTED += GPS_SKY # no GPS receiver
CONFIG_DMR_CONTROL_STATION ?= n
BOARD_UNSUPPORTED += DMR_CONTROL_STATION # control station mode is the USB network adapter's; no USB data port
BOARD_UNSUPPORTED += NAND_STORAGE # 16 MiB SPI NOR data flash
BOARD_UNSUPPORTED += SPEAKER_SELECT	# one speaker, in the radio
BOARD_NOT_WRITTEN += VOX # the board has no microphone level hook
BOARD_NOT_WRITTEN += BT_HOSTLINK # no Bluetooth serial link is given as the host link's second port

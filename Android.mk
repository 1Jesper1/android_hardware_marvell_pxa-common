# SPDX-License-Identifier: GPL-3.0-or-later
ifndef PXA_COMMON_MK_INCLUDED
PXA_COMMON_MK_INCLUDED := true

LOCAL_PATH := $(call my-dir)

ifeq ($(TARGET_BOARD_PLATFORM),pxa988)
PXA_COMMON_SUBDIRS := $(sort $(dir $(wildcard $(LOCAL_PATH)/*/Android.mk)))
ifneq ($(PXA_COMMON_HAS_CAMERA),true)
PXA_COMMON_SUBDIRS := $(filter-out $(LOCAL_PATH)/camera/,$(PXA_COMMON_SUBDIRS))
endif
include $(addsuffix Android.mk,$(PXA_COMMON_SUBDIRS))
endif

endif

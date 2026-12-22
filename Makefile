THEOS_PACKAGE_SCHEME ?= rootless
THEOS_PACKAGE_ARCH = iphoneos-arm64
THEOS_PACKAGE_COMPRESSION_TYPE ?= gzip
TARGET := iphone:clang:latest:15.0
ARCHS = arm64 arm64e

include $(THEOS)/makefiles/common.mk

TOOL_NAME = lte-watchdogd

lte-watchdogd_FILES = daemon/main.m daemon/CTRadioBridge.m core/lte_watchdog_fsm.c
lte-watchdogd_CFLAGS = -fobjc-arc -Wall -Wextra -Icore -Idaemon
lte-watchdogd_FRAMEWORKS = Foundation CoreTelephony
lte-watchdogd_CODESIGN_FLAGS = -Sentitlements.plist
lte-watchdogd_INSTALL_PATH = /usr/libexec

include $(THEOS_MAKE_PATH)/tool.mk

after-stage::
	mkdir -p "$(THEOS_STAGING_DIR)$(THEOS_PACKAGE_INSTALL_PREFIX)/usr/bin"
	ln -sf ../libexec/lte-watchdogd "$(THEOS_STAGING_DIR)$(THEOS_PACKAGE_INSTALL_PREFIX)/usr/bin/lte-watchdog-ctl"
	mkdir -p "$(THEOS_STAGING_DIR)$(THEOS_PACKAGE_INSTALL_PREFIX)/var/db/lte-watchdog"
	mkdir -p "$(THEOS_STAGING_DIR)$(THEOS_PACKAGE_INSTALL_PREFIX)/var/log"
	mkdir -p "$(THEOS_STAGING_DIR)$(THEOS_PACKAGE_INSTALL_PREFIX)/Library/LaunchDaemons"
	chmod 0644 "$(THEOS_STAGING_DIR)$(THEOS_PACKAGE_INSTALL_PREFIX)/Library/LaunchDaemons/com.hoan.ltewatchdog.plist"
	chmod 0755 "$(THEOS_STAGING_DIR)/DEBIAN/postinst" "$(THEOS_STAGING_DIR)/DEBIAN/prerm" "$(THEOS_STAGING_DIR)/DEBIAN/postrm"

################################################################################
#
# asl3-app-rpt
#
################################################################################

# Keep in step with the Asterisk version of Buildroot's asterisk package: ASL3
# packages app_rpt 3.10.9 for Asterisk 22.10.1 (asl3-asterisk 22.10.1+asl3-3.10.9).
ASL3_APP_RPT_VERSION = 3.10.9
ASL3_APP_RPT_SITE = $(call github,AllStarLink,app_rpt,$(ASL3_APP_RPT_VERSION))
ASL3_APP_RPT_LICENSE = GPL-2.0
ASL3_APP_RPT_LICENSE_FILES = LICENSE.md
ASL3_APP_RPT_DEPENDENCIES = alsa-lib asterisk libcurl libusb openssl portaudio zlib

# app_rpt still includes <dahdi/user.h> for ioctl numbers that only DAHDI
# channels use. Take that header (LGPL-2.1) from the dahdi-linux release; the
# kernel modules are neither built nor needed.
ASL3_APP_RPT_DAHDI = dahdi-linux-3.4.0
ASL3_APP_RPT_EXTRA_DOWNLOADS = \
	https://downloads.asterisk.org/pub/telephony/dahdi-linux/releases/$(ASL3_APP_RPT_DAHDI).tar.gz

define ASL3_APP_RPT_EXTRACT_DAHDI_HEADERS
	mkdir -p $(@D)/dahdi-include
	tar -xzf $(ASL3_APP_RPT_DL_DIR)/$(ASL3_APP_RPT_DAHDI).tar.gz -C $(@D)/dahdi-include \
		--strip-components=2 $(ASL3_APP_RPT_DAHDI)/include/dahdi
endef
ASL3_APP_RPT_POST_EXTRACT_HOOKS += ASL3_APP_RPT_EXTRACT_DAHDI_HEADERS

ASL3_APP_RPT_MAKE_OPTS = \
	-f $(ASL3_APP_RPT_PKGDIR)/Makefile.modules \
	CC="$(TARGET_CC)" \
	CFLAGS="$(TARGET_CFLAGS)" \
	LDFLAGS="$(TARGET_LDFLAGS)" \
	AST_SRC="$(ASTERISK_DIR)"

define ASL3_APP_RPT_BUILD_CMDS
	$(TARGET_MAKE_ENV) $(MAKE) -C $(@D) $(ASL3_APP_RPT_MAKE_OPTS)
endef

define ASL3_APP_RPT_INSTALL_TARGET_CMDS
	$(TARGET_MAKE_ENV) $(MAKE) -C $(@D) $(ASL3_APP_RPT_MAKE_OPTS) \
		DESTDIR="$(TARGET_DIR)" install
endef

# app_rpt has no DAHDI timing any more and wants res_timing_timerfd, which
# Buildroot's asterisk package configures out. This file is read after that
# package's, and configure options are expanded when the recipe runs, so the
# later option wins.
ifeq ($(BR2_PACKAGE_ASL3_APP_RPT),y)
ASTERISK_CONF_OPTS += --with-timerfd

# ASL3 ships Asterisk with fixes to its configuration reader, and its stock
# configuration relies on them: without the first one a setting in a node
# stanza does not override the same setting in the template it inherits, so
# every node keeps the template's rxchannel. Taken unchanged from
# AllStarLink/asl3-asterisk, tag 22.10.1+asl3-3.10.9-1, debian/patches
# (the config_c_* entries of series.v22.8).
define ASL3_APP_RPT_PATCH_ASTERISK
	$(APPLY_PATCHES) $(@D) $(ASL3_APP_RPT_PKGDIR)/asterisk-patches \*.patch
endef
ASTERISK_POST_PATCH_HOOKS += ASL3_APP_RPT_PATCH_ASTERISK

# The root filesystem lives in RAM and /boot is small: build only the Asterisk
# modules a node loads (modules.keep). Every module category is switched off
# with Asterisk's menuselect, then the kept modules are switched back on.
# Hooks are expanded when the recipe runs too, so this one is added to the
# asterisk package from here.
# MOH is 17 MB of music-on-hold files that a node never plays.
ASL3_APP_RPT_MENUSELECT_CATEGORIES = ADDONS APPS BRIDGES CDR CEL CHANNELS \
	CODECS FORMATS FUNCS PBX RES TESTS MOH
ASL3_APP_RPT_KEEP_MODULES = $(shell grep -v '^\#' $(ASL3_APP_RPT_PKGDIR)/modules.keep)

define ASL3_APP_RPT_SELECT_ASTERISK_MODULES
	$(TARGET_MAKE_ENV) $(MAKE) -C $(@D) $(ASTERISK_MAKE_OPTS) menuselect.makeopts
	cd $(@D) && menuselect/menuselect \
		$(foreach c,$(ASL3_APP_RPT_MENUSELECT_CATEGORIES),--disable-category MENUSELECT_$(c)) \
		$(foreach m,$(ASL3_APP_RPT_KEEP_MODULES),--enable $(m)) \
		menuselect.makeopts
endef
ASTERISK_POST_CONFIGURE_HOOKS += ASL3_APP_RPT_SELECT_ASTERISK_MODULES
endif

$(eval $(generic-package))

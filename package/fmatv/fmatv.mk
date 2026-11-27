################################################################################
#
# fmatv
#
################################################################################

FMATV_VERSION = local
FMATV_SITE_METHOD = local
FMATV_SITE = $(BR2_EXTERNAL_PLUTOSDR_PATH)/app/fmatv
FMATV_LICENSE = GPL-3.0+
FMATV_LICENSE_FILES = COPYING
FMATV_DEPENDENCIES = libiio ffmpeg host-pkgconf

define FMATV_CLEAN_STALE_BUILD
	rm -rf $(@D)/build-target
endef
FMATV_POST_RSYNC_HOOKS += FMATV_CLEAN_STALE_BUILD

define FMATV_BUILD_CMDS
	$(TARGET_MAKE_ENV) $(MAKE) -C $(@D) \
		CC="$(TARGET_CC)" \
		PKG_CONFIG="$(PKG_CONFIG_HOST_BINARY)" \
		CFLAGS="$(TARGET_CFLAGS) -O3" \
		LDFLAGS="$(TARGET_LDFLAGS)" \
		B=build-target IIO=1
endef

define FMATV_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/build-target/fmatv $(TARGET_DIR)/usr/bin/fmatv
endef

$(eval $(generic-package))

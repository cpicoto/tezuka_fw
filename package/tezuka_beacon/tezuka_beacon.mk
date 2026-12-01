################################################################################
#
# tezuka_beacon
#
################################################################################

TEZUKA_BEACON_VERSION = local
TEZUKA_BEACON_SITE_METHOD = local
TEZUKA_BEACON_SITE = $(BR2_EXTERNAL_PLUTOSDR_PATH)/app/tezuka_beacon
TEZUKA_BEACON_LICENSE = GPL-3.0+, MIT (ft8_lib), Public Domain (font8x8)
TEZUKA_BEACON_LICENSE_FILES = third_party/ft8/LICENSE
TEZUKA_BEACON_DEPENDENCIES = libiio

# The local site is rsynced as-is, including objects from a host build.
define TEZUKA_BEACON_CLEAN_STALE_BUILDS
	$(MAKE) -C $(@D) clean
endef
TEZUKA_BEACON_POST_RSYNC_HOOKS += TEZUKA_BEACON_CLEAN_STALE_BUILDS

define TEZUKA_BEACON_BUILD_CMDS
	$(TARGET_MAKE_ENV) $(MAKE) $(TARGET_CONFIGURE_OPTS) -C $(@D)
endef

define TEZUKA_BEACON_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/tezuka_beacon $(TARGET_DIR)/usr/bin/tezuka_beacon
endef

$(eval $(generic-package))

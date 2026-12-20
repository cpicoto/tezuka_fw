################################################################################
#
# fmatv
#
################################################################################

FMATV_VERSION = local
FMATV_SITE_METHOD = local
FMATV_SITE = $(BR2_EXTERNAL_PLUTOSDR_PATH)/app/fmatv
FMATV_LICENSE = GPL-3.0+
FMATV_DEPENDENCIES = libiio $(if $(BR2_PACKAGE_FMATV_TS),ffmpeg)

# Do not pass Buildroot's CFLAGS: the Makefile appends them after its own -O3
# -mcpu=cortex-a9 -mfpu=neon, and Buildroot's -O2 would then win. The
# toolchain wrapper still adds the sysroot.
define FMATV_BUILD_CMDS
	$(TARGET_MAKE_ENV) $(MAKE) -C $(@D) \
		CC="$(TARGET_CC)" \
		LDFLAGS="$(TARGET_LDFLAGS)"
endef

define FMATV_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/fmatv $(TARGET_DIR)/usr/bin/fmatv
	$(if $(BR2_PACKAGE_FMATV_TS),$(INSTALL) -D -m 0755 $(@D)/scripts/fmatv-ts $(TARGET_DIR)/usr/bin/fmatv-ts)
endef

$(eval $(generic-package))

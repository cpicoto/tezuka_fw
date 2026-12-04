################################################################################
#
# dvbt
#
################################################################################

DVBT_VERSION = local
DVBT_SITE_METHOD = local
DVBT_SITE = $(BR2_EXTERNAL_PLUTOSDR_PATH)/app/dvbt
DVBT_LICENSE = GPL-3.0+
DVBT_DEPENDENCIES = ffmpeg

# The DVB-T receiver page plays the stream with mpegts.js. The tree carries one
# vendored copy, in the DATV overlay (see package/DATV/DATV.mk), and this
# package installs that copy: the *_dvbt images do not select DATV.
DVBT_MPEGTS_JS = $(BR2_EXTERNAL_PLUTOSDR_PATH)/board/tezuka/common/overlay_datv/root/vendor/mpegts/mpegts.js

# The local site is rsynced as-is: drop binaries from a manual build in app/dvbt.
define DVBT_CLEAN_STALE_BUILDS
	rm -f $(@D)/dvbt_rx_daemon $(@D)/dvbt_tx_daemon $(@D)/dvbt_ssdpd
endef
DVBT_POST_RSYNC_HOOKS += DVBT_CLEAN_STALE_BUILDS

define DVBT_BUILD_CMDS
	$(TARGET_MAKE_ENV) $(MAKE) -C $(@D) \
		CC="$(TARGET_CC)" \
		CFLAGS="$(TARGET_CFLAGS) -O3" \
		LDFLAGS="$(TARGET_LDFLAGS)"
endef

# The daemons look for their pages in /root/dvbt-web and /root/DVB-T, and run
# /usr/bin/ffmpeg_remux for RTMP ingest and TS remuxing.
define DVBT_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/dvbt_rx_daemon $(TARGET_DIR)/usr/bin/dvbt_rx_daemon
	$(INSTALL) -D -m 0755 $(@D)/dvbt_tx_daemon $(TARGET_DIR)/usr/bin/dvbt_tx_daemon
	$(INSTALL) -D -m 0755 $(@D)/dvbt_ssdpd $(TARGET_DIR)/usr/bin/dvbt_ssdpd
	ln -sf ffmpeg $(TARGET_DIR)/usr/bin/ffmpeg_remux
	$(INSTALL) -d -m 0755 $(TARGET_DIR)/root/dvbt-web
	$(INSTALL) -m 0644 $(@D)/web/index.html $(@D)/web/tx_standalone.html \
		$(@D)/web/webcam_browser.html $(@D)/web/h264_1slice.js \
		$(@D)/web/h264_1slice_worker.js $(@D)/web/h264_1slice.wasm \
		$(TARGET_DIR)/root/dvbt-web/
	test -s $(DVBT_MPEGTS_JS) || { echo "dvbt: $(DVBT_MPEGTS_JS) is missing (vendored by package/DATV)"; exit 1; }
	$(INSTALL) -m 0644 $(DVBT_MPEGTS_JS) $(TARGET_DIR)/root/dvbt-web/mpegts.js
	ln -sf tx_standalone.html $(TARGET_DIR)/root/dvbt-web/tx.html
	ln -sf webcam_browser.html $(TARGET_DIR)/root/dvbt-web/webcam.html
	ln -sfn dvbt-web $(TARGET_DIR)/root/DVB-T
	$(INSTALL) -D -m 0755 $(DVBT_PKGDIR)/S99dvbt $(TARGET_DIR)/etc/init.d/S99dvbt
endef

$(eval $(generic-package))

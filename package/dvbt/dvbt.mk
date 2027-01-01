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
	rm -f $(@D)/dvbt_rx_daemon $(@D)/dvbt_tx_daemon $(@D)/dvbt_ssdpd $(@D)/dvbt2_bench $(@D)/dvbt_spectrum $(@D)/dvbt_c2enc $(@D)/*.o
endef
DVBT_POST_RSYNC_HOOKS += DVBT_CLEAN_STALE_BUILDS

# Codec 2 voice (doc/dvbt_codec2_voice.md), not in the images unless it is chosen.
ifeq ($(BR2_PACKAGE_DVBT_CODEC2),y)
DVBT_DEPENDENCIES += libcodec2
DVBT_TARGETS = all dvbt_c2enc
define DVBT_INSTALL_C2ENC
	$(INSTALL) -D -m 0755 $(@D)/dvbt_c2enc $(TARGET_DIR)/usr/bin/dvbt_c2enc
endef
else
DVBT_TARGETS = all
define DVBT_INSTALL_C2ENC
	rm -f $(TARGET_DIR)/usr/bin/dvbt_c2enc
endef
endif

# The transmit daemon's DVB-T2 chain is C++ and compiles the T2 coding library
# straight from app/zynqrx (sources only: the zynqrx package itself is not needed).
define DVBT_BUILD_CMDS
	$(TARGET_MAKE_ENV) $(MAKE) -C $(@D) \
		CC="$(TARGET_CC)" \
		CXX="$(TARGET_CXX)" \
		CFLAGS="$(TARGET_CFLAGS) -O3" \
		CXXFLAGS="$(TARGET_CXXFLAGS) -O3" \
		LDFLAGS="$(TARGET_LDFLAGS)" \
		ZYNQRX="$(BR2_EXTERNAL_PLUTOSDR_PATH)/app/zynqrx" \
		$(DVBT_TARGETS)
endef

# The daemons look for their pages in /root/dvbt-web and /root/DVB-T, and run
# /usr/bin/ffmpeg_remux for RTMP ingest and TS remuxing.
define DVBT_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/dvbt_rx_daemon $(TARGET_DIR)/usr/bin/dvbt_rx_daemon
	$(INSTALL) -D -m 0755 $(@D)/dvbt_tx_daemon $(TARGET_DIR)/usr/bin/dvbt_tx_daemon
	$(INSTALL) -D -m 0755 $(@D)/dvbt_ssdpd $(TARGET_DIR)/usr/bin/dvbt_ssdpd
	$(INSTALL) -D -m 0755 $(@D)/dvbt2_bench $(TARGET_DIR)/usr/bin/dvbt2_bench
	$(INSTALL) -D -m 0755 $(@D)/dvbt_spectrum $(TARGET_DIR)/usr/bin/dvbt_spectrum
	$(DVBT_INSTALL_C2ENC)
	ln -sf ffmpeg $(TARGET_DIR)/usr/bin/ffmpeg_remux
	$(INSTALL) -d -m 0755 $(TARGET_DIR)/root/dvbt-web
	$(INSTALL) -m 0644 $(@D)/web/index.html $(@D)/web/tx_standalone.html \
		$(@D)/web/webcam_browser.html $(@D)/web/repeater.html $(@D)/web/h264_1slice.js \
		$(@D)/web/h264_1slice_worker.js $(@D)/web/h264_1slice.wasm \
		$(TARGET_DIR)/root/dvbt-web/
	test -s $(DVBT_MPEGTS_JS) || { echo "dvbt: $(DVBT_MPEGTS_JS) is missing (vendored by package/DATV)"; exit 1; }
	$(INSTALL) -m 0644 $(DVBT_MPEGTS_JS) $(TARGET_DIR)/root/dvbt-web/mpegts.js
	ln -sf tx_standalone.html $(TARGET_DIR)/root/dvbt-web/tx.html
	ln -sf webcam_browser.html $(TARGET_DIR)/root/dvbt-web/webcam.html
	ln -sfn dvbt-web $(TARGET_DIR)/root/DVB-T
	# Repeater test card (colour bars, looped as the aux stream; doc/dvbt_repeater_dev.md), H.264 and H.265
	$(INSTALL) -D -m 0644 $(@D)/assets/aux_testcard.ts $(TARGET_DIR)/usr/share/dvbt/aux_testcard.ts
	$(INSTALL) -D -m 0644 $(@D)/assets/aux_testcard_hevc.ts $(TARGET_DIR)/usr/share/dvbt/aux_testcard_hevc.ts
	$(INSTALL) -D -m 0755 $(DVBT_PKGDIR)/S99dvbt $(TARGET_DIR)/etc/init.d/S99dvbt
	$(DVBT_INSTALL_FWUPDATE)
	$(DVBT_INSTALL_T2FPGA)
endef

# Automatic firmware updates (doc/dvbt_fwupdate.md). The board id is the
# defconfig name (plutoskyr2_dvbt, libre_dvbt, ...); it picks this board's
# entry in the signed manifest. Without both public keys (ed25519 and
# ML-DSA-87) the updater stays idle.
DVBT_BOARD_ID = $(patsubst %_defconfig,%,$(notdir $(call qstrip,$(BR2_DEFCONFIG))))

# The FPGA file with the DVB-T2 hardware decoder, for the boards that have one
# (doc/dvbt2/hardware_decoder.md). It is part of the root file system, so it
# always matches the daemons, and the updater has no extra file to handle.
# The AllStarLink variants (<board>_dvbt_asl) use their board's file too.
DVBT_T2FPGA_BIT = $(BR2_EXTERNAL_PLUTOSDR_PATH)/board/tezuka/$(patsubst %_dvbt,%,$(patsubst %_asl,%,$(DVBT_BOARD_ID)))/dvbt2/dvbt2_rx_top.bin.xz
define DVBT_INSTALL_T2FPGA
	$(INSTALL) -D -m 0755 $(@D)/t2fpga/dvbt_t2fpga $(TARGET_DIR)/usr/sbin/dvbt_t2fpga
	$(INSTALL) -D -m 0755 $(DVBT_PKGDIR)/S49dvbt_t2fpga $(TARGET_DIR)/etc/init.d/S49dvbt_t2fpga
	rm -f $(TARGET_DIR)/usr/share/dvbt/dvbt2_rx_top.bin.xz
	if [ -f $(DVBT_T2FPGA_BIT) ]; then \
		$(INSTALL) -D -m 0644 $(DVBT_T2FPGA_BIT) $(TARGET_DIR)/usr/share/dvbt/dvbt2_rx_top.bin.xz; \
	fi
endef
define DVBT_INSTALL_FWUPDATE
	$(INSTALL) -D -m 0755 $(@D)/fwupdate/dvbt_fwupdate $(TARGET_DIR)/usr/sbin/dvbt_fwupdate
	$(INSTALL) -D -m 0755 $(@D)/rootpw/dvbt_rootpw $(TARGET_DIR)/usr/sbin/dvbt_rootpw
	$(INSTALL) -D -m 0755 $(DVBT_PKGDIR)/S99zfwupdate $(TARGET_DIR)/etc/init.d/S99zfwupdate
	$(INSTALL) -D -m 0644 $(@D)/fwupdate/fwupdate.conf.example $(TARGET_DIR)/etc/dvbt_fwupdate/fwupdate.conf.example
	$(INSTALL) -d -m 0755 $(TARGET_DIR)/etc/dvbt_fwupdate
	echo "$(DVBT_BOARD_ID)" > $(TARGET_DIR)/etc/dvbt_fwupdate/board
	for k in pubkey.pem pubkey_mldsa87.pem; do \
		if [ -s $(@D)/fwupdate/$$k ]; then \
			$(INSTALL) -m 0644 $(@D)/fwupdate/$$k $(TARGET_DIR)/etc/dvbt_fwupdate/$$k; \
		else \
			rm -f $(TARGET_DIR)/etc/dvbt_fwupdate/$$k; \
		fi; \
	done
endef

$(eval $(generic-package))

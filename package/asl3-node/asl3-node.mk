################################################################################
#
# asl3-node
#
################################################################################

# The rpt announcement sounds come from ASL3's Asterisk packaging repository,
# at the tag that goes with asl3-app-rpt. Everything else is in this directory.
ASL3_NODE_VERSION = 22.10.1+asl3-3.10.9-1
ASL3_NODE_SITE = $(call github,AllStarLink,asl3-asterisk,$(ASL3_NODE_VERSION))
ASL3_NODE_LICENSE = GPL-2.0
ASL3_NODE_LICENSE_FILES = LICENSE
ASL3_NODE_DEPENDENCIES = asl3-app-rpt ffmpeg

# The programs that take the node's audio to the DVB-T transmitter, and received
# DVB-T audio of allowed stations to the node; the one that paired programs talk
# through; and the one that makes the radio
# chip an FM voice radio in place of DVB-T
define ASL3_NODE_BUILD_CMDS
	$(TARGET_CC) $(TARGET_CFLAGS) -O2 -Wall -Wextra $(TARGET_LDFLAGS) \
		-o $(@D)/asl_dvbt_bridge $(ASL3_NODE_PKGDIR)/src/asl_dvbt_bridge.c -lavcodec -lavutil -lm
	$(TARGET_CC) $(TARGET_CFLAGS) -O2 -Wall -Wextra $(TARGET_LDFLAGS) \
		-o $(@D)/asl_dvbt_rx $(ASL3_NODE_PKGDIR)/src/asl_dvbt_rx.c -lavcodec -lswresample -lavutil -lm
	$(TARGET_CC) $(TARGET_CFLAGS) -D_GNU_SOURCE -O2 -Wall -Wextra $(TARGET_LDFLAGS) \
		-o $(@D)/asl_voice $(ASL3_NODE_PKGDIR)/src/asl_voice.c
	$(TARGET_CC) $(TARGET_CFLAGS) -D_GNU_SOURCE -O3 -ffast-math -Wall -Wextra $(TARGET_LDFLAGS) \
		-I$(BR2_EXTERNAL_PLUTOSDR_PATH)/app/dvbt/src \
		-o $(@D)/asl_fm $(ASL3_NODE_PKGDIR)/src/asl_fm.c -lpthread -lm
endef

define ASL3_NODE_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/asl_dvbt_bridge $(TARGET_DIR)/usr/sbin/asl_dvbt_bridge
	$(INSTALL) -D -m 0755 $(@D)/asl_dvbt_rx $(TARGET_DIR)/usr/sbin/asl_dvbt_rx
	$(INSTALL) -D -m 0755 $(@D)/asl_voice $(TARGET_DIR)/usr/sbin/asl_voice
	$(INSTALL) -D -m 0755 $(@D)/asl_fm $(TARGET_DIR)/usr/sbin/asl_fm
	$(INSTALL) -D -m 0755 $(ASL3_NODE_PKGDIR)/asl_node $(TARGET_DIR)/usr/sbin/asl_node
	$(INSTALL) -D -m 0755 $(ASL3_NODE_PKGDIR)/S98allstar $(TARGET_DIR)/etc/init.d/S98allstar
	$(INSTALL) -d -m 0755 $(TARGET_DIR)/usr/share/asl3-node
	$(INSTALL) -m 0644 $(ASL3_NODE_PKGDIR)/node.conf.example \
		$(ASL3_NODE_PKGDIR)/templates/*.conf $(TARGET_DIR)/usr/share/asl3-node/
	$(INSTALL) -d -m 0755 $(TARGET_DIR)/usr/lib/asterisk/sounds/en/rpt
	$(INSTALL) -m 0644 $(@D)/rpt-sounds/* $(TARGET_DIR)/usr/lib/asterisk/sounds/en/rpt/
endef

# Asterisk is reachable from the Internet on the IAX2 port: it does not run as root.
define ASL3_NODE_USERS
	asterisk -1 asterisk -1 * - - audio AllStarLink node
endef

$(eval $(generic-package))

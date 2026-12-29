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
ASL3_NODE_DEPENDENCIES = asl3-app-rpt

define ASL3_NODE_INSTALL_TARGET_CMDS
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
	asterisk -1 asterisk -1 * - - - AllStarLink node
endef

$(eval $(generic-package))

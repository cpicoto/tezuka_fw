# Build options for Buildroot's own packages (included from external.mk after
# every package .mk, so += lands behind the package's own options).

# libwebsockets: no HTTP/2. Mosquitto's websocket listeners and iio_ws_proxy
# only speak HTTP/1.1 upgrade, and the HPACK decoder is network-facing parser
# code nobody here uses (CVE-2026-19773; doc/security_audit_2026-12.md, V3).
LIBWEBSOCKETS_CONF_OPTS += -DLWS_WITH_HTTP2=OFF

# Linux: the ADI fork is pinned at a commit based on 6.12.77. For the DVB-T
# images, bring it to the newest 6.12.y stable release before the patches in
# patches/linux/adi-6.12.y are applied (doc/security_audit_2026-12.md, V2).
# The first delta is git diff v6.12.77..v6.12.121 of the stable tree without the
# files listed in patches/linux-stable/excluded-files.txt: the ADI fork has
# changed or renamed those, so they stay at the ADI version as a whole.
# git apply, not patch: the delta creates empty files. The ceiling keeps git
# from treating the build directory as part of the surrounding checkout.
# A later stable release is added as one more step (issue 80): the steps are
# applied in order, each one checked against the sublevel it starts from.
LINUX_STABLE_DIR = $(BR2_EXTERNAL_PLUTOSDR_PATH)/board/tezuka/common/patches/linux-stable
LINUX_STABLE_STEPS = 77-121 121-123
define LINUX_APPLY_STABLE_STEP
	grep -q '^SUBLEVEL = $(word 1,$(subst -, ,$(1)))$$' $(@D)/Makefile
	cd $(@D) && xzcat $(LINUX_STABLE_DIR)/stable-6.12.$(word 1,$(subst -, ,$(1)))-to-6.12.$(word 2,$(subst -, ,$(1))).patch.xz | \
		GIT_CEILING_DIRECTORIES=$(BUILD_DIR) git apply --whitespace=nowarn -
	grep -q '^SUBLEVEL = $(word 2,$(subst -, ,$(1)))$$' $(@D)/Makefile

endef
define LINUX_APPLY_STABLE_DELTA
	$(foreach s,$(LINUX_STABLE_STEPS),$(call LINUX_APPLY_STABLE_STEP,$(s)))
endef
ifeq ($(BR2_PACKAGE_DVBT),y)
LINUX_PRE_PATCH_HOOKS += LINUX_APPLY_STABLE_DELTA
endif

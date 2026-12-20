# OpenWrt package. Use from a buildroot/SDK:
#   ln -s /path/to/sfprog/openwrt/sfprog package/sfprog
#   make package/sfprog/compile
include $(TOPDIR)/rules.mk

PKG_NAME:=sfprog
PKG_VERSION:=0.1.0
PKG_RELEASE:=1
PKG_LICENSE:=MIT
PKG_LICENSE_FILES:=LICENSE

include $(INCLUDE_DIR)/package.mk

define Package/sfprog
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=Read, decode and program SFP/SFP+ module EEPROMs
  DEPENDS:=+kmod-i2c-core
endef

define Package/sfprog/description
  sfprog reads, decodes, backs up and programs SFF-8472 SFP/SFP+ module
  EEPROMs through i2c-dev, with a read-only ethtool fallback.
endef

# CURDIR is the physical path, so ../.. is the repo root even through a symlink
define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) $(CURDIR)/../../sfprog.c $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_LDFLAGS) -std=gnu99 -Wall \
		-o $(PKG_BUILD_DIR)/sfprog $(PKG_BUILD_DIR)/sfprog.c -lm
endef

define Package/sfprog/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/sfprog $(1)/usr/sbin/
endef

$(eval $(call BuildPackage,sfprog))

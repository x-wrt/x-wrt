define Build/an7581-emmc-bl2-bl31-uboot
  head -c $$((0x800)) /dev/zero > $@
  cat $(STAGING_DIR_IMAGE)/an7581_$1-bl2.fip >> $@
  dd if=$(STAGING_DIR_IMAGE)/an7581_$1-bl31-u-boot.fip of=$@ bs=1 seek=$$((0x20000)) conv=notrunc
endef

define Build/an7581-preloader
  $(STAGING_DIR_HOST)/bin/fiptool create \
		--tb-fw $(STAGING_DIR_IMAGE)/an7581-bl2.bin \
		$(STAGING_DIR_IMAGE)/an7581_$1-bl2.fip
  cat $(STAGING_DIR_IMAGE)/an7581_$1-bl2.fip >> $@
endef

define Build/an7581-bl31-uboot
  @if [ -f "$(STAGING_DIR_IMAGE)/an7581_$1-u-boot.lzma" ]; then \
    UBOOT_BIN="$(STAGING_DIR_IMAGE)/an7581_$1-u-boot.lzma"; \
  elif [ -f "$(STAGING_DIR_IMAGE)/an7581_$1-u-boot.bin.lzma" ]; then \
    UBOOT_BIN="$(STAGING_DIR_IMAGE)/an7581_$1-u-boot.bin.lzma"; \
  else \
    UBOOT_BIN="$(STAGING_DIR_IMAGE)/an7581_$1-u-boot.bin"; \
  fi; \
  $(STAGING_DIR_HOST)/bin/fiptool create \
		--soc-fw $(STAGING_DIR_IMAGE)/an7581-bl31.lzma \
		--nt-fw "$$UBOOT_BIN" \
		$(STAGING_DIR_IMAGE)/an7581_$1-bl31-u-boot.fip
  cat $(STAGING_DIR_IMAGE)/an7581_$1-bl31-u-boot.fip >> $@
endef

define Build/an7581-chainloader
  $(INSTALL_DIR) $(KDIR)/chainload-fit-$(notdir $@)
  @if [ -f "$(STAGING_DIR_IMAGE)/an7581_$1-u-boot.lzma" ]; then \
    KERNEL="$(STAGING_DIR_IMAGE)/an7581_$1-u-boot.lzma"; \
    COMP="lzma"; \
  elif [ -f "$(STAGING_DIR_IMAGE)/an7581_$1-u-boot.bin.lzma" ]; then \
    KERNEL="$(STAGING_DIR_IMAGE)/an7581_$1-u-boot.bin.lzma"; \
    COMP="lzma"; \
  else \
    KERNEL="$(STAGING_DIR_IMAGE)/an7581_$1-u-boot.bin"; \
    COMP="none"; \
  fi; \
  $(TOPDIR)/scripts/mkits.sh \
    -D $(DEVICE_NAME) \
    -o $(KDIR)/chainload-fit-$(notdir $@)/u-boot.its \
    -k $$KERNEL \
    -C $$COMP \
    -a 0x80200000 -e 0x80200000 \
    -c conf-uboot \
    -A arm64 -v u-boot \
    -d $(STAGING_DIR_IMAGE)/an7581_$1-u-boot.dtb \
    -s 0x82000000
  PATH=$(LINUX_DIR)/scripts/dtc:$(PATH) \
    $(STAGING_DIR_HOST)/bin/mkimage \
    -D "-i $(KDIR)/chainload-fit-$(notdir $@)" \
    -f $(KDIR)/chainload-fit-$(notdir $@)/u-boot.its \
    $(STAGING_DIR_IMAGE)/an7581_$1-chainload-u-boot.itb
  cat $(STAGING_DIR_IMAGE)/an7581_$1-chainload-u-boot.itb >> $@
endef

define Device/FitImageLzma
	KERNEL_SUFFIX := -uImage.itb
	KERNEL = kernel-bin | lzma | fit lzma $$(KDIR)/image-$$(DEVICE_DTS).dtb
	KERNEL_NAME := Image
endef

define Device/airoha_an7581-evb-multievb
  $(call Device/FitImageLzma)
  DEVICE_VENDOR := Airoha
  DEVICE_MODEL := AN7581 Evaluation Board (Multi-evb)
  DEVICE_PACKAGES := kmod-leds-pwm kmod-pwm-airoha kmod-input-gpio-keys-polled airoha-en7581-npu-firmware \
    kmod-mt7992-firmware airoha-en7581-mt7996-npu-firmware kmod-mt7996-firmware wpad-basic-mbedtls \
    kmod-sound-soc-an7581-wm8960
  DEVICE_DTS := an7581-evb-multievb
  DEVICE_DTS_OVERLAY := an7581-evb an7581-evb-emmc-eagle an7581-evb-emmc-kite
  IMAGE/sysupgrade.bin := append-kernel | pad-to 128k | append-rootfs | pad-rootfs | append-metadata
  ARTIFACT/preloader.bin := an7581-preloader rfb
  ARTIFACT/bl31-uboot.fip := an7581-bl31-uboot rfb
  ARTIFACTS := preloader.bin bl31-uboot.fip
endef
TARGET_DEVICES += airoha_an7581-evb-multievb

define Device/gemtek_w1700k-ubi
  DEVICE_VENDOR := Gemtek
  DEVICE_MODEL := W1700K
  DEVICE_VARIANT := UBI
  DEVICE_ALT0_VENDOR := CenturyLink
  DEVICE_ALT0_MODEL := W1700K
  DEVICE_ALT0_VARIANT := UBI
  DEVICE_ALT1_VENDOR := Lumen
  DEVICE_ALT1_MODEL := W1700K
  DEVICE_ALT1_VARIANT := UBI
  DEVICE_ALT2_VENDOR := Quantum Fiber
  DEVICE_ALT2_MODEL := W1700K
  DEVICE_ALT2_VARIANT := UBI
  DEVICE_DTS := an7581-w1700k-ubi
  DEVICE_COMPAT_VERSION := 2.0
  DEVICE_COMPAT_MESSAGE := Partition table has been changed to cooperate \
       with the vendor bootloader with regard to the BMT/BBT partition at \
       the end of flash. A reinstall including corrected chainloader is needed.
  DEVICE_PACKAGES := airoha-en7581-mt7996-npu-firmware fitblk \
		    kmod-hwmon-nct7802 kmod-mt7996-firmware wpad-basic-mbedtls \
		    rtl826x-firmware rtl8261c-firmware
  UBINIZE_OPTS := -E 5
  BLOCKSIZE := 128k
  PAGESIZE := 2048
  UBOOTENV_IN_UBI := 1
  KERNEL_IN_UBI := 1
  KERNEL := kernel-bin | libdeflate-gzip
  KERNEL_INITRAMFS := kernel-bin | lzma | \
	fit lzma $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb with-initrd | pad-to 128k
  KERNEL_INITRAMFS_SUFFIX := -recovery.itb
  IMAGES := sysupgrade.itb
  IMAGE/sysupgrade.itb := append-kernel | fit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb external-static-with-rootfs | append-metadata
  ARTIFACTS := chainload-uboot.itb
  ARTIFACT/chainload-uboot.itb := an7581-chainloader gemtek_w1700k
  SOC := an7581
endef
TARGET_DEVICES += gemtek_w1700k-ubi

define Device/gemtek_xr1710g-ubi
  DEVICE_VENDOR := Gemtek
  DEVICE_MODEL := XR1710G
  DEVICE_VARIANT := (UBI)
  DEVICE_ALT0_VENDOR := Brightspeed
  DEVICE_ALT0_MODEL := XR1710G
  DEVICE_ALT0_VARIANT := (UBI)
  DEVICE_DTS := an7581-gemtek_xr1710g-ubi
  DEVICE_PACKAGES := airoha-en7581-mt7996-npu-firmware fitblk \
		    kmod-hwmon-nct7802 kmod-mt7996-firmware wpad-basic-mbedtls \
		    rtl826x-firmware
  UBINIZE_OPTS := -E 5
  BLOCKSIZE := 128k
  PAGESIZE := 2048
  UBOOTENV_IN_UBI := 1
  KERNEL_IN_UBI := 1
  KERNEL := kernel-bin | libdeflate-gzip
  KERNEL_INITRAMFS := kernel-bin | lzma | \
	fit lzma $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb with-initrd | pad-to 128k
  KERNEL_INITRAMFS_SUFFIX := -recovery.itb
  IMAGES := sysupgrade.itb
  IMAGE/sysupgrade.itb := append-kernel | \
	fit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb external-static-with-rootfs | append-metadata
  ARTIFACTS := chainload-uboot.itb
  ARTIFACT/chainload-uboot.itb := an7581-chainloader gemtek_xr1710g
  SOC := an7581
endef
TARGET_DEVICES += gemtek_xr1710g-ubi

define Device/nokia_valyrian
  DEVICE_VENDOR := Nokia
  DEVICE_MODEL := Valyrian
  DEVICE_DTS := an7581-nokia-valyrian
  DEVICE_PACKAGES := kmod-spi-gpio kmod-gpio-nxp-74hc164 kmod-leds-gpio \
    kmod-i2c-gpio kmod-iio-richtek-rtq6056 \
    kmod-sfp aeonsemi-as21xxx-firmware \
    kmod-mt7996-firmware airoha-en7581-mt7996-npu-firmware \
    kmod-usb3
  ARTIFACT/preloader.bin := an7581-preloader nokia_valyrian
  ARTIFACT/bl31-uboot.fip := an7581-bl31-uboot nokia_valyrian
  ARTIFACTS := preloader.bin bl31-uboot.fip
endef
TARGET_DEVICES += nokia_valyrian

define Device/nokia_xg-040g-md-common
  $(call Device/FitImageLzma)
  DEVICE_VENDOR := Nokia
  DEVICE_MODEL := XG-040G-MD
  BLOCKSIZE := 128k
  PAGESIZE := 2048
  UBINIZE_OPTS := -E 5
  DEVICE_PACKAGES := kmod-gpio-button-hotplug kmod-leds-gpio \
	kmod-phy-airoha-en8811h kmod-regulator-userspace-consumer \
	kmod-usb-ledtrig-usbport kmod-usb3
  DEVICE_PACKAGES += kmod-airoha-en7572 kmod-airoha-xpon \
	airoha-ponctl airoha-pond airoha-pon-board-data kmod-crypto-ecb
endef

define Device/nokia_xg-040g-md
  $(call Device/nokia_xg-040g-md-common)
  DEVICE_DTS := an7581-nokia_xg-040g-md
  DEVICE_DTS_CONFIG := config@1
  IMAGE_SIZE := 131968k
  KERNEL_SIZE := 8192k
  IMAGES += factory-kernel.bin factory-rootfs.bin
  IMAGE/factory-kernel.bin := append-kernel
  IMAGE/factory-rootfs.bin := append-ubi | check-size
  IMAGE/sysupgrade.bin := sysupgrade-tar | append-metadata
endef
TARGET_DEVICES += nokia_xg-040g-md

define Device/nokia_xg-040g-md-ubi
  $(call Device/nokia_xg-040g-md-common)
  DEVICE_VARIANT := (UBI)
  DEVICE_DTS := an7581-nokia_xg-040g-md-ubi
  UBOOTENV_IN_UBI := 1
  KERNEL_IN_UBI := 1
  KERNEL := kernel-bin | libdeflate-gzip
  KERNEL_INITRAMFS := kernel-bin | lzma | \
	fit lzma $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb with-initrd | pad-to 128k
  KERNEL_INITRAMFS_SUFFIX := -recovery.itb
  IMAGES := sysupgrade.itb
  IMAGE/sysupgrade.itb := append-kernel | \
	fit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb external-static-with-rootfs | \
	append-metadata
  DEVICE_PACKAGES += fitblk
  ARTIFACT/bl31-uboot.fip := an7581-bl31-uboot nokia_xg-040g-md
  ARTIFACT/preloader.bin := an7581-preloader nokia_xg-040g-md
  ARTIFACTS := bl31-uboot.fip preloader.bin
endef
TARGET_DEVICES += nokia_xg-040g-md-ubi

define Device/quantum_q1000k-ubi
  DEVICE_VENDOR := Quantum Fiber
  DEVICE_MODEL := Q1000K
  DEVICE_VARIANT := UBI
  DEVICE_ALT0_VENDOR := CenturyLink
  DEVICE_ALT0_MODEL := Q1000K
  DEVICE_ALT0_VARIANT := UBI
  DEVICE_ALT1_VENDOR := Lumen
  DEVICE_ALT1_MODEL := Q1000K
  DEVICE_ALT1_VARIANT := UBI
  DEVICE_DTS := an7581-q1000k
  DEVICE_PACKAGES := fitblk nand-utils rtl826x-firmware
  UBINIZE_OPTS := -E 5
  BLOCKSIZE := 128k
  PAGESIZE := 2048
  UBOOTENV_IN_UBI := 1
  KERNEL_IN_UBI := 1
  KERNEL := kernel-bin | libdeflate-gzip
  KERNEL_INITRAMFS := kernel-bin | lzma | \
	fit lzma $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb with-initrd | pad-to 128k
  KERNEL_INITRAMFS_SUFFIX := -recovery.itb
  IMAGES := sysupgrade.itb
  # Match the Q1000K HTTP recovery upload buffer (256 MiB).
  IMAGE_SIZE := 262144k
  IMAGE/sysupgrade.itb := append-kernel | \
	fit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb external-static-with-rootfs | \
	append-metadata | check-size
  SOC := an7581
endef
TARGET_DEVICES += quantum_q1000k-ubi


define Device/gemtek_xg2010g
  DEVICE_VENDOR := Gemtek
  DEVICE_MODEL := XG2010G
  DEVICE_DTS := an7581-gemtek-xg2010g
  KERNEL_LOADADDR := 0x8a000000
  BLOCKSIZE := 128k
  PAGESIZE := 2048
  UBOOTENV_IN_UBI := 1
  KERNEL_IN_UBI := 1
  UBINIZE_OPTS := -E 5
  KERNEL := kernel-bin | libdeflate-gzip
  KERNEL_INITRAMFS := kernel-bin | lzma | \
	fit lzma $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb with-initrd | pad-to 128k
  KERNEL_INITRAMFS_SUFFIX := -recovery.itb
  IMAGES := sysupgrade.itb
  IMAGE/sysupgrade.itb := append-kernel | \
	fit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb external-static-with-rootfs | \
	append-metadata
  DEVICE_PACKAGES := kmod-gpio-button-hotplug kmod-leds-gpio \
	kmod-phy-airoha-en8811h kmod-phy-realtek rtl826x-firmware \
	kmod-airoha-en7572 kmod-airoha-xpon airoha-ponctl airoha-pond \
	fitblk nand-utils ubi-utils
  DEVICE_PACKAGES += airoha-pon-board-data kmod-crypto-ecb
endef
TARGET_DEVICES += gemtek_xg2010g


define Device/fiberhome_hg5382a
  $(call Device/FitImageLzma)
  DEVICE_VENDOR := FiberHome
  DEVICE_MODEL := HG5382A
  DEVICE_DTS := an7581-fiberhome-hg5382a
  KERNEL_LOADADDR := 0x8c000000
  BLOCKSIZE := 128k
  PAGESIZE := 2048
  UBOOTENV_IN_UBI := 1
  KERNEL_IN_UBI := 1
  KERNEL := kernel-bin | libdeflate-gzip
  KERNEL_INITRAMFS := kernel-bin | lzma | \
	fit lzma $$(KDIR)/image-$$(DEVICE_DTS).dtb with-initrd | pad-to 128k
  KERNEL_INITRAMFS_SUFFIX := -recovery.itb
  IMAGES := sysupgrade.itb
  IMAGE/sysupgrade.itb := append-kernel | \
	fit gzip $$(KDIR)/image-$$(DEVICE_DTS).dtb external-static-with-rootfs | \
	append-metadata
  # The external 2.5G copper port uses MaxLinear GPY211.
  DEVICE_PACKAGES := kmod-gpio-button-hotplug kmod-leds-gpio kmod-phy-maxlinear \
    kmod-airoha-paged-bosa kmod-airoha-xpon airoha-ponctl airoha-pond \
    fitblk nand-utils ubi-utils
  DEVICE_PACKAGES += airoha-pon-board-data kmod-crypto-ecb
endef
TARGET_DEVICES += fiberhome_hg5382a


define Device/fiberhome_hg5585f-common
  $(call Device/FitImageLzma)
  DEVICE_VENDOR := FiberHome
  KERNEL_LOADADDR := 0x8a000000
  BLOCKSIZE := 128k
  PAGESIZE := 2048
  UBOOTENV_IN_UBI := 1
  KERNEL_IN_UBI := 1
  KERNEL := kernel-bin | libdeflate-gzip
  KERNEL_INITRAMFS_SUFFIX := -recovery.itb
  IMAGES := sysupgrade.itb
  # PON and MT7916D read per-device calibration from factory UBI NVMEM cells.
  DEVICE_PACKAGES := kmod-gpio-button-hotplug kmod-leds-gpio kmod-usb3 \
    kmod-usb-ledtrig-usbport \
    kmod-airoha-paged-bosa kmod-airoha-xpon airoha-ponctl airoha-pond \
	 kmod-mt7915e kmod-mt7916-firmware \
	 fitblk nand-utils ubi-utils $(AIROHA_USB_STORAGE_PACKAGES)
  DEVICE_PACKAGES += airoha-pon-board-data kmod-crypto-ecb
endef


define Device/fiberhome_hg5585f-images
  KERNEL_INITRAMFS := kernel-bin | lzma | \
	fit lzma $$(KDIR)/image-$$(DEVICE_DTS).dtb with-initrd | pad-to 128k
  IMAGE/sysupgrade.itb := append-kernel | \
	fit gzip $$(KDIR)/image-$$(DEVICE_DTS).dtb external-static-with-rootfs | \
	append-metadata
endef


define Device/fiberhome_hg5585f-ct
  $(call Device/fiberhome_hg5585f-common)
  DEVICE_MODEL := HG5585F
  DEVICE_VARIANT := CT
  DEVICE_DTS := an7581-fiberhome-hg5585f-ct
  DEVICE_PACKAGES += kmod-phy-maxlinear
  SUPPORTED_DEVICES += fiberhome,hg5585f-ct-usb-sfp
  $(call Device/fiberhome_hg5585f-images)
endef
TARGET_DEVICES += fiberhome_hg5585f-ct


define Device/fiberhome_hg5585f-cu
  $(call Device/fiberhome_hg5585f-common)
  DEVICE_MODEL := HG5585F
  DEVICE_VARIANT := CU
  DEVICE_DTS := an7581-fiberhome-hg5585f-cu
  SUPPORTED_DEVICES += fiberhome,hg5585f-cu-usb-sfp
  $(call Device/fiberhome_hg5585f-images)
endef
TARGET_DEVICES += fiberhome_hg5585f-cu


define Device/znxt_zn50xg-d-common
  DEVICE_VENDOR := ZNXT
  DEVICE_VARIANT := (UBI)
  # 0x8a000000 follows NPU/QDMA reserved memory and holds recovery decompression.
  KERNEL_LOADADDR := 0x8a000000
  BLOCKSIZE := 128k
  PAGESIZE := 2048
  UBOOTENV_IN_UBI := 1
  KERNEL_IN_UBI := 1
  KERNEL := kernel-bin | libdeflate-gzip
  KERNEL_INITRAMFS = kernel-bin | lzma | \
	fit lzma $$(KDIR)/image-$$(DEVICE_DTS).dtb with-initrd | pad-to 128k
  KERNEL_INITRAMFS_SUFFIX := -recovery.itb
  IMAGES := sysupgrade.itb
  IMAGE/sysupgrade.itb = append-kernel | \
	fit gzip $$(KDIR)/image-$$(DEVICE_DTS).dtb external-static-with-rootfs | \
	append-metadata
endef


define Device/znxt_zn515xg-d
  $(call Device/znxt_zn50xg-d-common)
  DEVICE_MODEL := ZN515XG-D
  DEVICE_DTS := an7581-znxt-zn515xg-d
  DEVICE_PACKAGES := kmod-gpio-button-hotplug kmod-leds-gpio \
    kmod-usb3 kmod-usb-ledtrig-usbport kmod-phy-airoha-en8811h \
    kmod-airoha-en7572 kmod-airoha-xpon airoha-ponctl airoha-pond \
    kmod-mt7915e kmod-mt7916-firmware znxt-zn515-mt7916-eeprom \
    nand-utils ubi-utils $(AIROHA_USB_STORAGE_PACKAGES)
  DEVICE_PACKAGES += fitblk
  DEVICE_PACKAGES += airoha-pon-board-data kmod-crypto-ecb
endef
TARGET_DEVICES += znxt_zn515xg-d


define Device/znxt_zn504xg-d
  $(call Device/znxt_zn50xg-d-common)
  DEVICE_MODEL := ZN504XG-D
  DEVICE_DTS := an7581-znxt-zn504xg-d
  DEVICE_PACKAGES := kmod-gpio-button-hotplug kmod-leds-gpio \
    kmod-phy-airoha-en8811h kmod-airoha-en7572 kmod-airoha-xpon \
    airoha-ponctl airoha-pond nand-utils ubi-utils
  DEVICE_PACKAGES += fitblk
  DEVICE_PACKAGES += airoha-pon-board-data kmod-crypto-ecb
endef
TARGET_DEVICES += znxt_zn504xg-d


define Device/unionman_ung00a
  $(call Device/FitImageLzma)
  DEVICE_VENDOR := Unionman
  DEVICE_MODEL := UNG00A
  DEVICE_DTS := an7581-unionman-ung00a
  KERNEL_LOADADDR := 0x8a000000
  BLOCKSIZE := 128k
  PAGESIZE := 2048
  UBOOTENV_IN_UBI := 1
  KERNEL_IN_UBI := 1
  KERNEL := kernel-bin | libdeflate-gzip
  KERNEL_INITRAMFS = kernel-bin | lzma | \
	fit lzma $$(KDIR)/image-$$(DEVICE_DTS).dtb with-initrd | pad-to 128k
  KERNEL_INITRAMFS_SUFFIX := -recovery.itb
  IMAGES := sysupgrade.itb
  IMAGE/sysupgrade.itb = append-kernel | \
	fit gzip $$(KDIR)/image-$$(DEVICE_DTS).dtb external-static-with-rootfs | \
	append-metadata
  DEVICE_PACKAGES := kmod-gpio-button-hotplug kmod-leds-gpio \
	 kmod-phy-airoha-en8811h kmod-airoha-en7572 kmod-airoha-xpon \
	 airoha-ponctl airoha-pond fitblk nand-utils ubi-utils
  DEVICE_PACKAGES += airoha-pon-board-data kmod-crypto-ecb
endef
TARGET_DEVICES += unionman_ung00a


define Device/h3c_hm2004-du
  $(call Device/FitImageLzma)
  DEVICE_VENDOR := H3C
  DEVICE_MODEL := HM2004-DU
  DEVICE_DTS := an7581-h3c-hm2004-du
  KERNEL_LOADADDR := 0x8a000000
  BLOCKSIZE := 128k
  PAGESIZE := 2048
  UBOOTENV_IN_UBI := 1
  KERNEL_IN_UBI := 1
  KERNEL := kernel-bin | libdeflate-gzip
  KERNEL_INITRAMFS = kernel-bin | lzma | \
	fit lzma $$(KDIR)/image-$$(DEVICE_DTS).dtb with-initrd | pad-to 128k
  KERNEL_INITRAMFS_SUFFIX := -recovery.itb
  IMAGES := sysupgrade.itb
  IMAGE/sysupgrade.itb = append-kernel | \
	fit gzip $$(KDIR)/image-$$(DEVICE_DTS).dtb external-static-with-rootfs | \
	append-metadata
  DEVICE_PACKAGES := kmod-gpio-button-hotplug kmod-leds-gpio \
	 kmod-usb3 kmod-usb-ledtrig-usbport \
	 kmod-phy-airoha-en8811h kmod-airoha-en7572 kmod-airoha-xpon \
	 airoha-ponctl airoha-pond \
	 kmod-mt7915e kmod-mt7916-firmware \
	 fitblk nand-utils ubi-utils $(AIROHA_USB_STORAGE_PACKAGES)
  DEVICE_PACKAGES += airoha-pon-board-data kmod-crypto-ecb
endef
TARGET_DEVICES += h3c_hm2004-du


define Device/nokia_xg-040g-tf-common
  $(call Device/nokia_xg-040g-md-common)
  DEVICE_MODEL := XG-040G-TF
  DEVICE_PACKAGES += -kmod-regulator-userspace-consumer \
    -kmod-usb-ledtrig-usbport -kmod-usb3 \
    $(addprefix -,$(AIROHA_USB_STORAGE_PACKAGES))
endef


define Device/nokia_xg-040g-md-ubi-images
  UBOOTENV_IN_UBI := 1
  KERNEL_IN_UBI := 1
  KERNEL := kernel-bin | libdeflate-gzip
  KERNEL_INITRAMFS := kernel-bin | lzma | \
	fit lzma $$(KDIR)/image-$$(DEVICE_DTS).dtb with-initrd | pad-to 128k
  KERNEL_INITRAMFS_SUFFIX := -recovery.itb
  IMAGES := sysupgrade.itb
  IMAGE/sysupgrade.itb := append-kernel | \
	fit gzip $$(KDIR)/image-$$(DEVICE_DTS).dtb external-static-with-rootfs | \
	append-metadata
  DEVICE_PACKAGES += fitblk
endef


define Device/nokia_xg-040g-tf-ubi
  $(call Device/nokia_xg-040g-tf-common)
  DEVICE_VARIANT := (UBI)
  DEVICE_DTS := an7581-nokia_xg-040g-tf-ubi
  UBOOTENV_IN_UBI := 1
  KERNEL_IN_UBI := 1
  KERNEL := kernel-bin | libdeflate-gzip
  KERNEL_INITRAMFS := kernel-bin | lzma | \
	fit lzma $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb with-initrd | pad-to 128k
  KERNEL_INITRAMFS_SUFFIX := -recovery.itb
  IMAGES := sysupgrade.itb
  IMAGE/sysupgrade.itb := append-kernel | \
	fit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb external-static-with-rootfs | \
	append-metadata
  DEVICE_PACKAGES += fitblk
endef
TARGET_DEVICES += nokia_xg-040g-tf-ubi

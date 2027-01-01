QEMU ?= qemu-system-x86_64
.DEFAULT_GOAL := all
MEMORY ?= 256
EXT4_DISK ?= avalanche/build/ext4.img
comma := ,
EXT4_DRIVE = $(if $(EXT4_DISK),-drive file=$(EXT4_DISK)$(comma)format=raw$(comma)if=ide)
.PHONY: all run ext4-image ext4-check test packages package sdk netsurf test-netsurf classicube test-classicube test-performance test-calculator test-network-core test-rge test-wifi test-wifi-qemu test-bluetooth-qemu test-xhci test-bluetooth
netsurf: all
	python3 ports/netsurf/build.py
classicube: all
	python3 ports/classicube/build.py
test-classicube: classicube
	QEMU=$(QEMU) python3 ports/classicube/test.py
	QEMU=$(QEMU) python3 ports/classicube/test.py --singleplayer
test-netsurf:
	QEMU=$(QEMU) python3 ports/netsurf/test.py
	QEMU=$(QEMU) python3 ports/netsurf/test.py --tls-only --untrusted
	QEMU=$(QEMU) python3 ports/netsurf/test.py --welcome
sdk:
	$(MAKE) -C sdk
all:
	$(MAKE) -C magenta
	@if [ -n "$(EXT4_DISK)" ] && [ ! -f "$(EXT4_DISK)" ]; then sh avalanche/tools/ext4-image.sh create "$(EXT4_DISK)" magenta/files; fi
run: all
	$(QEMU) -m $(MEMORY) -boot d -cdrom avalanche/build/magenta.iso -drive file=avalanche/build/magenta-data.img,format=raw,if=ide $(EXT4_DRIVE) -nic user,model=e1000 -device virtio-rng-pci,disable-modern=on
ext4-image:
	sh avalanche/tools/ext4-image.sh create avalanche/build/ext4.img magenta/files
ext4-check:
	sh avalanche/tools/ext4-image.sh check avalanche/build/ext4.img
packages:
	$(MAKE) -C magenta
	python3 avalanche/tools/package-repository.py
package:
	$(MAKE) -C magenta package
	$(MAKE) -C avalanche package
	$(MAKE) -C sdk
	$(MAKE) classicube
	sha256sum Images/avalanche.iso Images/magenta.iso Images/avalanche-data.img Images/magenta-data.img Images/magenta-sdk.tar.gz Images/netsurf-data.img.gz Images/classicube-data.img.gz > Images/SHA256SUMS
test-network-core:
	mkdir -p avalanche/build
	$(CC) -O2 -Wall -Wextra -Werror -ffunction-sections -fdata-sections -Wl,--gc-sections -Iavalanche/include avalanche/tools/test-tcp.c -o avalanche/build/test-tcp
	avalanche/build/test-tcp
	$(CC) -O2 -Wall -Wextra -Werror -Iavalanche/include avalanche/tools/test-ip-fragments.c -o avalanche/build/test-ip-fragments
	avalanche/build/test-ip-fragments
	$(CC) -O2 -Wall -Wextra -Werror -ffunction-sections -fdata-sections -Wl,--gc-sections -Iavalanche/include avalanche/tools/test-ip-stack.c avalanche/src/route.c avalanche/src/ip_fragment.c -o avalanche/build/test-ip-stack
	avalanche/build/test-ip-stack
test-xhci:
	mkdir -p avalanche/build
	$(CC) -O2 -Wall -Wextra -Werror -ffunction-sections -fdata-sections -Wl,--gc-sections -Iavalanche/include avalanche/tools/test-xhci.c -o avalanche/build/test-xhci
	avalanche/build/test-xhci
test-wifi:
	$(MAKE) -C avalanche build/brcm_firmware.o build/bearssl.a
	$(CC) -O2 -Wall -Wextra -Werror -Iavalanche/include avalanche/tools/test-brcm-usb.c avalanche/src/brcm_usb.c avalanche/build/brcm_firmware.o -o avalanche/build/test-brcm-usb
	avalanche/build/test-brcm-usb
	$(CC) -O2 -Wall -Wextra -Werror -Iavalanche/include avalanche/tools/test-brcm-wifi.c avalanche/src/brcm_wifi.c avalanche/src/wpa2.c avalanche/build/bearssl.a -ffunction-sections -Wl,--gc-sections -no-pie -o avalanche/build/test-brcm-wifi
	avalanche/build/test-brcm-wifi
	$(CC) -O2 -Wall -Wextra -Werror -Iavalanche/include avalanche/tools/test-rndis-wlan.c avalanche/src/rndis_wlan.c avalanche/src/wpa2.c avalanche/build/bearssl.a -no-pie -o avalanche/build/test-rndis-wlan
	avalanche/build/test-rndis-wlan
test-wifi-qemu:
	$(MAKE) -C avalanche iso
	QEMU=$(QEMU) python3 avalanche/tools/test-wifi-qemu.py
test-bluetooth-qemu:
	$(MAKE) -C avalanche magenta
	QEMU=$(QEMU) python3 avalanche/tools/test-gui.py --bluetooth
	QEMU=$(QEMU) python3 avalanche/tools/test-gui.py --bluetooth --mediatek
test-bluetooth:
	mkdir -p avalanche/build
	$(CC) -O2 -Wall -Wextra -Werror -Iavalanche/include avalanche/tools/test-bluetooth-discovery.c avalanche/src/bluetooth_discovery.c -o avalanche/build/test-bluetooth-discovery
	avalanche/build/test-bluetooth-discovery
	$(MAKE) -C avalanche build/rtl_bluetooth_firmware.o build/mtk_bluetooth_firmware.o
	$(CC) -O2 -Wall -Wextra -Werror -Iavalanche/include avalanche/tools/test-bluetooth-hid.c avalanche/src/bluetooth_hid.c avalanche/src/bluetooth_l2cap.c avalanche/src/bluetooth_audio.c -o avalanche/build/test-bluetooth-hid
	avalanche/build/test-bluetooth-hid
	$(CC) -O2 -Wall -Wextra -Werror -Iavalanche/include avalanche/tools/test-mtk-bluetooth.c avalanche/build/mtk_bluetooth_firmware.o -o avalanche/build/test-mtk-bluetooth
	avalanche/build/test-mtk-bluetooth
	$(CC) -O2 -Wall -Wextra -Werror -Iavalanche/include avalanche/tools/test-bluetooth-usb.c avalanche/src/bluetooth_usb.c avalanche/build/rtl_bluetooth_firmware.o -o avalanche/build/test-bluetooth-usb
	avalanche/build/test-bluetooth-usb
test-calculator:
	mkdir -p avalanche/build
	$(CC) -O2 -Wall -Wextra -Werror -ffunction-sections -fdata-sections -Wl,--gc-sections -Iavalanche/include avalanche/src/calculator.c avalanche/vendor/printf/printf.c avalanche/tools/test-calculator.c -o avalanche/build/test-calculator
	avalanche/build/test-calculator
test-performance:
	mkdir -p avalanche/build
	$(CC) -O2 -Wall -Wextra -Werror -Iavalanche/include avalanche/tools/test-client.c -o avalanche/build/test-client
	avalanche/build/test-client
	$(CC) -O2 -Wall -Wextra -Werror -Iavalanche/include avalanche/tools/test-block-cache.c -o avalanche/build/test-block-cache
	avalanche/build/test-block-cache
	$(CC) -O2 -ffunction-sections -fdata-sections -Wl,--gc-sections -Iavalanche/include avalanche/tools/test-canvas-present.c -o avalanche/build/test-canvas-present
	avalanche/build/test-canvas-present
test:
	$(MAKE) test-rge
	$(MAKE) test-network-core
	$(MAKE) test-xhci
	$(MAKE) test-wifi
	$(MAKE) test-bluetooth
	$(MAKE) test-calculator
	$(MAKE) test-performance
	$(MAKE) package
	$(CC) -Iavalanche/include avalanche/src/sha256.c avalanche/tools/test-sha256.c -o avalanche/build/test-sha256
	avalanche/build/test-sha256
	$(CC) -O2 -Wall -Wextra -Werror -Iavalanche/include avalanche/src/games.c avalanche/tools/test-games.c -o avalanche/build/test-games
	avalanche/build/test-games
	$(CC) -O2 -ffunction-sections -fdata-sections -Wl,--gc-sections -Iavalanche/include avalanche/tools/test-web.c avalanche/src/sha256.c avalanche/src/platform.c avalanche/vendor/elk/elk.c avalanche/vendor/printf/printf.c -lm -o avalanche/build/test-web
	@web_test_dir=$$(mktemp -d); trap 'rm -rf "$$web_test_dir"' EXIT; cd "$$web_test_dir" && "$(CURDIR)/avalanche/build/test-web" "$(CURDIR)/magenta/files/webnotes.html"
	$(CC) -O2 -ffunction-sections -fdata-sections -Wl,--gc-sections -Iavalanche/include avalanche/src/devices.c avalanche/tools/test-pci-bars.c -o avalanche/build/test-pci-bars
	avalanche/build/test-pci-bars
	$(CC) -O2 -Wall -Wextra -Werror -Iavalanche/include avalanche/tools/test-usb-storage.c -o avalanche/build/test-usb-storage
	avalanche/build/test-usb-storage
	$(CC) -O2 -Wall -Wextra -Werror -Iavalanche/include avalanche/tools/test-partitions.c -o avalanche/build/test-partitions
	avalanche/build/test-partitions
	python3 avalanche/tools/test-package-security.py
	QEMU=$(QEMU) python3 avalanche/tools/test-sdk.py
	python3 avalanche/tools/test-images.py
	QEMU=$(QEMU) python3 avalanche/tools/test-memory-protection.py
	QEMU=$(QEMU) python3 avalanche/tools/test-linux64.py
	QEMU=$(QEMU) python3 avalanche/tools/test-large-memory.py
	QEMU=$(QEMU) python3 avalanche/tools/test-modern-pc.py
	QEMU=$(QEMU) python3 avalanche/tools/test-entropy.py
	QEMU=$(QEMU) python3 avalanche/tools/test-hardware.py
	QEMU=$(QEMU) python3 avalanche/tools/test-usb-input.py
	QEMU=$(QEMU) python3 avalanche/tools/test-usb-input.py --xhci
	QEMU=$(QEMU) python3 avalanche/tools/test-audio.py
	QEMU=$(QEMU) python3 avalanche/tools/test-audio.py --gui
	QEMU=$(QEMU) python3 avalanche/tools/test-storage.py
	QEMU=$(QEMU) python3 avalanche/tools/test-gui.py
	QEMU=$(QEMU) python3 avalanche/tools/test-image-gui.py
	QEMU=$(QEMU) python3 avalanche/tools/test-image-gui.py --ext4
	$(MAKE) test-netsurf
	$(MAKE) test-classicube

# Exercise the native Realtek DMA path without requiring a physical adapter.
test-rge:
	mkdir -p avalanche/build
	$(CC) -O2 -Wall -Wextra -Werror -ffunction-sections -fdata-sections -Wl,--gc-sections -Iavalanche/include avalanche/tools/test-rge.c -o avalanche/build/test-rge
	avalanche/build/test-rge

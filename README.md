# Magenta

[Website](https://bobdahacker-official.github.io/poverty/) · [Documentation](https://bobdahacker-official.github.io/poverty/docs/) · [Developer SDK](https://bobdahacker-official.github.io/poverty/docs/sdk.html)

The SDK builds native `.mgnta` executables and signs their manifests with RSA/SHA-256. Download [magenta-sdk.tar.gz](Images/magenta-sdk.tar.gz), add its `bin` directory to PATH, then use `mgnta init`, `mgnta build`, `mgnta keygen`, and `sign`. The [SDK documentation](docs/sdk.html) covers the API, signing keys, verification, and package installation.

In the browser desktop, Upload app opens the signed-bundle uploader. It verifies the executable hash and signature. Packages can trust the uploaded developer certificate and install the app, repeating verification inside Avalanche. The upload bridge address is editable in Packages. The private signing key stays on the development machine.

To install directly from disk, open an SDK-produced `.mgnta.zip` or `.mgnta.manifest` in Files and confirm in Packages. Pin the developer's DER certificate separately with `pkg trust` before installing. Magenta verifies the manifest signature and executable hash with that pinned certificate. Installed applications appear in the launcher and Packages. Package details show the signed version and capabilities, plus the verified signer's certificate fingerprint for new installations.

System Monitor has an Applications view for built-in desktop windows and a Processes view for ring-3 programs. Applications can be focused or closed from the live window list. The compositor copies changed framebuffer regions, and extended keyboard events use a queue so fast game input is retained.

Terminal includes `ps`, `uname`, `pwd`, `clear`, `date`, `free`, `uptime`, `mkdir`, `cp`, `mv`, `wc`, `head`, and `grep`, alongside the existing shell commands. The desktop Terminal can pass up to 64 KiB of text between supported commands, such as `ps | grep worker` or `grep error /log | head`. Use `>` to replace a file with the output or `>>` to append to it. Pipelines support the built-in `ps`, `echo`, `cat`, `head`, `grep`, and `wc` commands.
*This OS and kernel is not made for experimenting, learning, educational purpouses, and is not a hobby project. It is an indie OS designed to be run in both VMs and real hardware, though advanced hardware support is in the works!*
Magenta is an x86-64 operating system written in C and assembly, built on [Avalanche Kernel](avalanche/). It has a desktop, a shell, files and folders, networking, and a package manager.

![Magenta desktop with the Mountains wallpaper](Images/desktop.png)

## Download

Get [the latest Magenta release](https://github.com/Bobdahacker-official/poverty/releases/latest). The release includes boot ISOs, writable disks, source, and checksums.

- [Magenta ISO](https://github.com/Bobdahacker-official/poverty/releases/latest/download/magenta.iso)
- [Magenta data disk](https://github.com/Bobdahacker-official/poverty/releases/latest/download/magenta-data.img)
- [Avalanche ISO](https://github.com/Bobdahacker-official/poverty/releases/latest/download/avalanche.iso)

For the latest build, use the files in [Images](Images/). Releases mark version updates; ordinary commits don't create a release.

## Run it in VirtualBox

Magenta's boot menu defaults to **Compact window** in VirtualBox. This guest
mode requests a 640×480 framebuffer so the dock stays visible in a maximized
window at 200% host scaling. Choose **Widescreen** in the boot menu when the
window has enough room for a larger guest display. Compact desktop windows
allow scrolling to reach controls below the fold.

Create a 64-bit Other/Unknown VM with 256 MiB of RAM. Attach `magenta.iso` as an IDE optical drive and `magenta-data.img` as a hard disk. For networking, choose Intel PRO/1000 MT Desktop (`82540EM`) with NAT.

You can also create the VM with:

```sh
./copy.sh --virtualbox Magenta
VBoxManage startvm Magenta
```

Keep the VM's data disk when replacing the ISO. `./copy.sh /path/to/Magenta` copies the release files to a directory.

## Desktop

The dock opens Terminal, Files, Text editor, Tasks, Network, Packages, Settings, Browser, Images, Music, and Games. The launcher has search and app categories. Windows move, resize, minimize, maximize, and close. Text, controls, and the dock scale with the boot framebuffer.

Images opens PNG, JPEG, and BMP pictures from Files or a typed path. Ctrl-U opens the viewer. Images retain their aspect ratio and fit the available window space. The decoder uses runtime-sized memory buffers, accepts files up to 16 MiB, and keeps the current picture open if another file fails to decode. Ext4 reads can span larger files through the offset-based file API.

Music opens PCM16 WAV files from Files or a typed path. Ctrl-D opens the player. Play, Pause, Resume, and Stop control the HDA stream. Use the progress slider to seek within the track. Other windows and processes keep running during playback. `run aplay /PATH.wav` plays a file from the console, and `aplay /PATH.wav` works in Terminal. Native programs have `av_audio_play`, `av_audio_status`, and `av_audio_stop` SDK calls.

![Music player](Images/music.png)

Browser supports editable text fields and text areas, JavaScript `value` properties, and inline `oninput` and `onchange` handlers. `localStorage.getItem`, `setItem`, and `removeItem` save strings on disk, with separate storage for each web origin. Values hold up to 4095 bytes; editable fields hold up to 2047 bytes. HTTP and HTTPS storage are separate, default ports are normalized, and local documents keep separate storage by URL.

Open Browser and choose Notes to use the bundled web app. Save note keeps the text across reloads and restarts; Delete note removes it. The packaged Magenta data disk includes this page as `/webnotes`. The boot image also carries a copy so Notes opens on existing data disks. A saved `/webnotes` document takes precedence over the bundled copy.

![Browser Notes](Images/browser-notes.png)

![Application launcher](Images/launcher.png)

Right-click the desktop for file creation, Files, Terminal, appearance settings, desktop icon visibility, System Monitor, and refresh. New files and folders are created in Home through Files. Right-click an app icon to manage its desktop shortcut.

Files has back/forward navigation, a location field, name search with an optional Subfolders search, folder icons, readable sizes, and selected-item details. Double-click an item or select it and press Enter to open it. Copy, cut, and paste work for files and folders; ext4 file copies stream in blocks and are not limited to the editor's 64 KiB document size. Moving an ext4 folder updates its parent in one filesystem transaction. Pasting a copy beside an existing item chooses an unused `-copy-N` name; moving never overwrites an existing item. Right-click the list for file actions. Use Ctrl+L for the location, Ctrl+F for search, Ctrl+C/X/V for file operations when not editing text, F2 to rename, and Delete to request deletion. Search scans up to 32,768 entries and 16 nested levels and reports when that limit is reached.

On ext4, Delete moves the selection to Trash on the same volume, including nonempty folders. Open Trash in Files to restore an item, choose another name when the original is occupied, or confirm permanent removal with Empty Trash.

Open **Drives** in Files to browse a second clean ext4 volume without replacing the system volume. Volumes open read-only unless you choose **Enable writes**. Eject unmounts the volume and flushes writable storage. Close files or stop playback if the drive is busy. Magenta detects xHCI USB insertion and removal while the desktop is running, including through xHCI hubs. Use Eject before unplugging a writable drive.

The editor supports Save As, Find Next, and Go to Line. It periodically saves a recovery draft for unsaved edits and offers to recover it after reopening the desktop. The original file is written when you choose Save.

In **Settings → Workspaces**, enable **Restore desktop after reboot** to keep built-in window positions, the current Files location, and browser tab addresses. The separate document option reopens the last saved text document. Unsaved text is handled by draft recovery. Native apps and playback are left closed after reboot.

**Files → Downloads** accepts page saves from Browser and file transfers from the Magenta NetSurf frontend. Choose a destination, cancel a queued transfer, or open the containing folder after saving. NetSurf transfers show progress. Downloads are staged in memory, with up to four entries and 1 MiB per entry. A failed disk write can leave a `.part` file. Completed filenames are assigned only after the full payload is written.

![Files](Images/files.png)

Right-click an app in the launcher or dock to add a desktop shortcut. Right-click its desktop icon to remove the shortcut.

Settings changes the theme, accent, wallpaper, transparency, blur, and pointer speed. **Mountains** is the default wallpaper. Settings → Registry changes desktop shortcuts, bar visibility, and positions. You can edit the same values in Terminal:

```text
reg list
reg desktop.dock
reg desktop.dock 0
reg desktop.dock 1
```

`desktop.top_bar`, `desktop.dock`, and `desktop.icons` use `0` for hidden and `1` for visible. `desktop.icons_x`, `desktop.icons_y`, and `desktop.dock_bottom` set positions in pixels. `desktop.shortcuts` stores the shortcut bitmask. Changes are saved to disk.

Ctrl-T opens Terminal; Ctrl-F opens Files; Ctrl-E opens the editor. Ctrl-K, Ctrl-N, Ctrl-P, and Ctrl-O open System Monitor, Network, Packages, and Settings. Inside Files, Ctrl-F focuses search. Inside Browser, Ctrl-T opens a tab. Ctrl-S saves a document. Ctrl-M maximizes or restores the active window. Escape dismisses menus and pending file actions before returning to the text interface after checking for unsaved edits.

System Monitor has live process and performance views, per-process CPU samples, memory usage, a name/PID filter, pause/resume, priority controls, and process termination. Its kernel entry represents the built-in desktop apps, which share the kernel rather than appearing as separate userspace processes. The CPU graph measures actual userspace timer ticks; the remaining CPU time includes both kernel work and idle time. History keeps the last 60 samples.

## Networking

Avalanche drives these USB FullMAC Wi-Fi families through xHCI. The kernel
selects firmware using the chip and revision reported by the boot ROM.

| Wi-Fi chip | USB vendor and product IDs |
| --- | --- |
| BCM43143 | `0a5c:bd1e` |
| BCM43235, BCM43236, BCM43238 (revision 3) | `0a5c:bd17`, Linksys AE2500 `13b1:0039` |
| BCM43242 | `0a5c:bd1f`, LG `043e:3101` |
| BCM43566, BCM43569 | `0a5c:bd27` |
| Cypress CYW4373 | `04b4:bd29` |

A device that already has firmware running can appear as `0a5c:0bdc` or
`04b4:0bdc`. The driver checks its chip and revision before using it.

The second driver handles 2.4 GHz [BCM4320 RNDIS WLAN adapters](https://wireless.docs.kernel.org/en/latest/en/users/drivers/rndis_wlan.html).
It checks that the device reports a wireless medium before powering up the radio.

| Adapter | USB vendor and product IDs |
| --- | --- |
| Buffalo WLI-U2-KG125S, WLI-USB-G54 | `0411:00bc`, `0411:004b` |
| USRobotics USR5421, USR5420 | `0baf:011b`, `0baf:0111` |
| Belkin F5D7051 | `050d:011b`, `1799:011b` |
| Linksys WUSB54GS v1, v2, WUSB54GSC v1 | `13b1:000e`, `13b1:0014`, `13b1:0026` |
| ASUS WL169gE | `0b05:1717` |
| Eminent EM4045 | `0a5c:d11b` |
| BT Voyager 1055 | `1690:0715` |

Run these commands in the Magenta terminal or Avalanche console. With
both driver families attached, use `wifi rndis scan`, `wifi rndis list`
and `wifi rndis join 1` to select the BCM4320 adapter explicitly.

```text
wifi scan
wifi list
wifi join 1
wifi status
wifi disconnect
```

Use the row number from `wifi list`. For an open network, run `wifi join 1`.
For WPA2-Personal with CCMP, use `wifi join 1 /wifi-key.txt`. The file holds
the passphrase or a 64-digit hexadecimal PSK. Keep the file private. FullMAC
firmware handles authentication on the first group of adapters. The BCM4320
driver runs the four-way handshake in the kernel and programs the radio's
pairwise and group keys. WPA2 requires CCMP-capable firmware. The host
handshake also needs a secure random source such as RDRAND.

On Broadcom and Cypress FullMAC adapters, use `wifi scan My Network` to look
for a specific SSID, including a hidden one. After connecting, `wifi save`
records one autojoin profile on the mounted writable disk. The profile stores
the key file's path, so keep the file in place. An open network is pinned
to the original access point. A protected profile requires the same SSID and
security and can select a stronger access point.

Autojoin runs at startup, after hot-plug and after link loss. It backs off from
one second to one minute between attempts. A manual scan while disconnected,
`wifi disconnect` or `wifi off` pauses it until `wifi reconnect` or the next
boot. `wifi forget` removes the saved profile and leaves the key file alone.

Avalanche starts DHCP when the link is ready. If both radios associate, the
current adapter keeps its lease until the link drops. Avalanche then switches
to the other associated radio or restores the previous Ethernet adapter and
starts a fresh lease. Run `netdiag` to check the active adapter and address.
[FullMAC driver and firmware sources](avalanche/vendor/brcmfmac/UPSTREAM.md).

`wifi rtl status`, `wifi rtl init`, and `wifi rtl off` manage the separate
RTL8811CU/RTL8821CU hardware bootstrap. That driver provides USB enumeration,
power control, factory calibration reads, and firmware upload. [Realtek driver sources](avalanche/vendor/rtw88/UPSTREAM.md).

Network can switch to a compatible USB CDC-ECM Ethernet adapter or tethering device connected through xHCI. Switching adapters starts a fresh IPv4 DHCP lease. USB tethering supplies Ethernet frames to Magenta and does not configure the tethering device's Wi-Fi.

Bluetooth uses a USB HCI interface with interrupt IN, bulk IN and bulk OUT
endpoints. The driver can use a dedicated adapter or a Bluetooth interface
on a supported Wi-Fi combo device. It loads
[Realtek firmware](avalanche/vendor/rtl_bt/NOTICE) for these USB controllers
when their HCI and ROM versions match.

| Family | Controller models |
| --- | --- |
| RTL8723 and RTL8761 | RTL8723AU, RTL8723BU, RTL8723DU, RTL8761AU, RTL8761BU |
| RTL8821 and RTL8822 | RTL8821AU, RTL8821CU, RTL8822BU, RTL8822CU |
| RTL8851 and RTL8852 | RTL8851BU, RTL8852AU, RTL8852BU, RTL8852CU, RTL8852BTU |
| RTL8922 | RTL8922AU |

The [MediaTek USB Bluetooth driver](avalanche/vendor/mtk_bt/NOTICE) selects
patches for MT7902, MT7920/MT7921 (MT7961 variants), MT7922 and MT7925 by
reading the chip ID, ROM version and firmware variant. This covers the USB
Bluetooth function on laptop and desktop combo cards. The Wi-Fi tables above
list the separate WLAN hardware.

Put a keyboard, mouse or audio device in pairing mode. Open **Network →
Bluetooth → Find Classic devices**, then choose **Pair** beside its address.
For a keyboard, type the displayed six digits on the Bluetooth keyboard and
press Enter. For numeric comparison, confirm matching numbers. Discovery
identifies Classic HID keyboards and mice that support Boot Protocol.
Input starts after link encryption and negotiation of the control and interrupt
channels. Manual Classic address entry remains available for other devices.

One Classic peer can be connected at a time. Pairing keys last for the current
boot. **Scan LE** lists BLE advertisements. **Music → Bluetooth Audio**
streams pre-encoded, constant-format SBC files to a paired A2DP sink.

**Wireless tests**

- `make test-wifi test-bluetooth test-xhci test-network-core` covers firmware
  selection, WPA2 key exchange and rekeying, profile recovery, HID input,
  A2DP, DMA boundaries, DHCP and adapter handoff.
- `make test-wifi-qemu` boots six USB-redirection fixtures through xHCI. They
  exercise radio setup, scan results, association, saved-profile reconnect,
  DHCP, ARP, ICMP echo and disconnect.
- `make test-bluetooth-qemu` exercises the Magenta desktop with RTL8761BU and
  MT7922 fixtures. Each checks the firmware transfer, LE and Classic discovery,
  numeric comparison, passkey entry, encrypted HID input and disconnect.
  The keyboard opens Terminal by sending Ctrl+T over Bluetooth ACL packets.

Connections start with DHCP or a saved static profile. DHCP runs in the background and handles lease renewal, rebinding, expiry, and negative acknowledgements. Addresses and DNS servers come from the selected profile or DHCP server. `netdiag` shows the adapter, PCI IDs, link state, lease details, and live TCP connections.

TCP supports 64 sockets, passive opens with bounded listen backlogs, simultaneous connections, selective acknowledgements, out-of-order receive, negotiated window scaling, retransmission, half-close, and TIME_WAIT. Native SDK sockets and Linux32/Linux64 socket calls share the transport. IPv4 reassembles fragmented datagrams and fragments outgoing large datagrams; overlap rejection and expiry bound reassembly state.

`netprofile` manages saved DHCP/static connections. `route` manages longest-prefix IPv4 routes, metrics, and persistent route tables. Both commands list their syntax when given an invalid operation. `make test-network-core` runs the focused packet and state-machine checks.

## Browser and registry

Browser reads HTTPS and HTTP pages and local documents through Magenta's network and file APIs. Press Ctrl-B to open it and Ctrl-L to edit the address. It follows links, keeps a session history, reloads pages, and saves their source to `/download.html`. Addresses can include a port, such as `http://10.0.2.2:8080/`. Use `file:/path` to read a file. It checks TLS certificates and runs embedded JavaScript through Elk. It renders basic CSS colors, type sizes, spacing, classes, IDs, and inline styles, and loads linked CSS and scripts. Its HTML and CSS coverage is still small.

Browser supports up to eight tabs. Each tab retains an independent DOM, JavaScript heap, page source, back/forward history, and scroll position. Use + or Ctrl+T to open a tab, x or Ctrl+W to close it, and Ctrl+Tab / Ctrl+Shift+Tab to switch tabs. The last tab closes to a fresh start page. Reload and Save Page apply to the active tab. The address field accepts bare host names using HTTPS by default.

![Magenta Browser](Images/browser.png)

Press Ctrl-G to open the Registry editor. In Settings → Registry, click a row to load its current value, change it, then save. The table reads the same values as `reg` commands in Terminal. A failed disk write is reported and leaves the previous value in place.

![Registry editor showing a value changed in Terminal](Images/registry.png)

## Build

Install GCC, binutils, Make, Python 3, GRUB's BIOS and x86-64 EFI modules, xorriso, mtools, and e2fsprogs. The build also uses GCC's i386 support for the compatibility examples.

```sh
make -C magenta
make -C magenta package
make run
```

The build writes to `avalanche/build/`. `make package` copies both boot ISOs and fresh data disks into `Images/`, then updates their SHA-256 checksums. `make run` creates and attaches a 9 GiB ext4 disk when needed. `make test` runs the host and QEMU checks. `make packages` builds the sample packages.

The UEFI tests use OVMF firmware. Install `ovmf`, or set `OVMF_DIR` to a directory containing `OVMF_CODE_4M.fd` and `OVMF_VARS_4M.fd`.

## Desktop PC hardware

The hardware checks include a UEFI desktop with 32 GiB of RAM and a 1 TB NVMe disk, using both 512-byte and 4 KiB native sectors. Ext4 partitions are found on GPT disks and primary Linux MBR partitions. GPT header and table checksums are verified, backup GPT headers are supported, and overlapping partitions are rejected. Filesystem reads, journal replay, and writes stay within the partition's bounds. Windows data partitions are left alone.

GeForce RTX 4060-class cards use the UEFI GOP framebuffer supplied by the card's firmware. GRUB selects an available graphics mode and passes it to the kernel. Magenta renders the desktop on the CPU; this path provides display output without NVIDIA 3D or CUDA acceleration. Boot the ISO in UEFI mode with Secure Boot disabled. `display` reports the boot firmware, framebuffer dimensions and pixel layout, renderer, and actual PCI display-adapter IDs.

## Kernel

Avalanche runs native programs in x86-64 long mode. It has a 256-slot process table, priority scheduling, separate address spaces, copy-on-write fork, and demand paging. Its ext4 driver supports 4 KiB blocks, extents, 64-bit descriptors, sparse files, and journal replay. Storage drivers include ATA, AHCI, NVMe, USB mass storage, and transitional VirtIO; network drivers include AMD PCnet, RTL8139, Realtek RTL8169/8168 and RTL8125/8126/8127, E1000, and transitional VirtIO. USB 1.1 UHCI controllers handle boot-protocol keyboards and mice, including devices behind a hub. PCI devices are discovered through ACPI MCFG on PCI Express machines and configuration ports on older systems. The device inventory holds up to 1,024 PCI functions and 64 disks.

The Realtek PCIe driver includes OpenBSD's `rge` MAC and PHY initialization sequences and Realtek firmware for RTL8125 A/B/D, RTL8126 revisions 1/2, and RTL8127/8127ATF. It uses separate DMA layouts for the older 32-byte descriptors and newer 16-byte descriptors, negotiates the link speed with the switch, and handles packets through Avalanche's TCP/IP stack. Firmware is built into the kernel, so Ethernet initialization does not depend on a mounted disk. `netdiag` reports the detected MAC revision, link state, packet counts, errors, and transmit stalls.

USB disks connected at boot use SCSI commands over Bulk-Only Transport on UHCI or xHCI controllers. xHCI handles USB 2 and USB 3 devices, command and transfer rings, controller ownership, root-port reset, endpoint configuration, hubs, and interrupt HID reports. Keyboards, mice, and storage can share a controller. The storage driver reads, writes, and flushes disks with 512-byte, 1 KiB, 2 KiB, or 4 KiB logical sectors. Writes to part of a larger sector preserve the other bytes. USB disks use the same block cache and ext4 filesystem as internal drives. Malformed command-status replies trigger transport reset and endpoint recovery. The checks cover directly attached disks, hubs with disks and keyboards, producer-ring wraparound, and disks with 4 KiB sectors.

Keyboard and mouse reports continue to be processed during bulk disk transfers. A separate check disables PS/2 and types commands through a USB keyboard while writes are in progress on a disk attached to the same hub.

Intel HD Audio supplies analogue PCM playback. Codec discovery follows pin, selector, mixer, and DAC connections; it configures power, amplifiers, stream format, and the output stream. A DMA ring buffers playback while polling refills it from storage. Mono and stereo PCM16 WAV playback supports 8, 16, 22.05, 24, 32, 44.1, 48, and 96 kHz when the codec accepts the rate. Tests capture the emulated audio output and check the actual stereo samples, including playback from a ring-3 app and a responsive Music window.

Music lists output paths discovered across PCI HDA controllers and offers volume and mute where an analogue codec exposes adjustable gain. HDMI and DisplayPort playback use a firmware-configured display link and require the sink to advertise support for stereo PCM16 in its ELD. Compatible xHCI USB Audio Class 1 devices can play 48 kHz stereo PCM16 over a one-millisecond synchronous or adaptive endpoint. This path does not handle asynchronous feedback or USB Audio Class 2.

**Music → Recorder** records from an analogue HDA microphone at 48 kHz PCM16. Choose an input, start and stop recording explicitly, then save to a new WAV path. A clip can hold up to 1 MiB of PCM. Capture and HDA/USB playback share the Music audio engine and are used separately.

The kernel maps physical addresses through 64 GiB. Allocated pages use a separate, supervisor-only memory mapping, so RAM above 4 GiB stays accessible while applications run. Native programs have a 64 MiB address window and up to 64 MiB of mapped pages, with 64 KiB reserved for the stack. Disk-backed ELF files can be up to 32 MiB. `mem` reports managed RAM, free pages, and allocations above 4 GiB. The memory checks boot with 256 MiB, 8 GiB, and 32 GiB and run an ext4 executable with 16 MiB of writable data.

Device registers use sparse mappings beyond the RAM window, bounded by the CPU's physical address width. E1000 and NVMe accept 64-bit PCI memory BARs. NVMe doorbell addresses follow the controller's advertised stride. The hardware checks cover ATA, AHCI, VirtIO block, and NVMe storage with PCnet, RTL8139, VirtIO net, and E1000 networking on the PC and Q35 chipsets.

The package manager installs, removes, upgrades, lists, queries, and searches packages. Downloads default to HTTPS and verify manifest signatures against a locally pinned RSA certificate, then check the executable's SHA-256. Explicit `http://` repositories also require signatures. `pkg trust LOCAL-DER-CERTIFICATE` saves the signing certificate and prints its fingerprint. `pkg fetch HOST /MANIFEST` verifies the manifest's `.sig` companion before installing anything.

Updates and removals save an on-disk recovery record plus the previous executable and package record. Startup restores an interrupted transaction; corrupt backups block package changes rather than overwriting the live package. Version checks reject downgrades. The repository builder accepts `--signing-key` and `--certificate`; private keys stay outside the repository and distribution images.

On CPUs with NX support, user stacks and data pages are non-executable. ELF execute flags determine code-page permissions; Linux compatibility mappings apply their requested execute permissions. Copy-on-write and demand paging retain these protections. CPUs without NX use the existing paging path.

Hardware randomness comes from CPU RDRAND or a transitional VirtIO RNG device. TLS uses that source for session entropy, and native programs can request random bytes through `av_random`. If neither source is available, the random API reports an error and TLS refuses the connection. Linux process startup supplies `AT_RANDOM` only when hardware entropy is available.

The shell and native programs run in ring 3. Avalanche also loads static Linux x86-64 executables at their standard addresses and retains the Linux i386 ABI used by `linuxhello` and `linuxfork`. The 64-bit path supports SYSCALL, TLS through FS, file operations, directory reads, memory mappings, clocks, entropy, fork, exec, and wait. A standard statically linked glibc program exercises these operations in QEMU. Dynamic linking, Linux threads, and the complete Linux syscall interface are separate work.

Games includes Minesweeper with three difficulties, safe first clicks, flags and number chording, plus 2048 with keyboard and on-screen controls, scoring and undo. Best scores and completion times are saved on disk. Open Games from the launcher or press Ctrl+Y. In 2048, use arrow keys or W A S D, U to undo, and R for a new game.

![Native Games](Images/games.png)

See [kernel details](avalanche/images/NOTICE) and [distribution details](magenta/images/NOTICE) for more.

## Source and credits

`avalanche/` contains the kernel, drivers, programs, and build tools. `magenta/` contains the distribution configuration. `Images/` holds boot images, data disks, and screenshots. `index.html` is drawing Inc, a separate drawing game.

The desktop uses [Nuklear](https://github.com/Immediate-Mode-UI/Nuklear), [Catppuccin](https://github.com/catppuccin/palette), [Lucide](https://lucide.dev/), and DejaVu fonts. Its layout takes ideas from elementary, COSMIC, Linux Mint, and macOS.

Avalanche source uses the [MIT license](avalanche/LICENSE). The linked Elk engine is licensed under [AGPL-3.0](avalanche/vendor/elk/AGPL-3.0.txt); its source is included in this repository. BearSSL, printf, and the stb image decoder carry their own MIT licenses. GRUB, Nuklear, Catppuccin, Lucide, DejaVu, and v86 keep their own licenses. Their notices are included with the source and in the ISO's `/licenses` directory. GRUB source and Debian patches are in [grub-source](avalanche/images/grub-source/).

### NetSurf and graphical apps

[NetSurf](https://bobdahacker-official.github.io/poverty/docs/browser.html) runs in a userspace window with HTML, CSS, JavaScript, TrueType text and HTTPS. Download its writable app disk from [Images/netsurf-data.img.gz](Images/netsurf-data.img.gz), or build it with `make netsurf`. The [port source](ports/netsurf) includes the build recipe and integration checks.

[ClassiCube](https://www.classicube.net/) 1.3.9 runs as a native Magenta graphical application with its upstream C software renderer, local world generator, launcher and input handling. Download its writable app disk from [Images/classicube-data.img.gz](Images/classicube-data.img.gz), or build and boot-check it with `make classicube` and `make test-classicube`. The [port source](ports/classicube) pins the BSD-3-Clause upstream source and packages its license and credits with the app disk.

The [graphical SDK example](sdk/examples/window) opens a native window, draws a pixel surface and responds to pointer input. See the [window API](https://bobdahacker-official.github.io/poverty/docs/windows.html) for the drawing and event interfaces.

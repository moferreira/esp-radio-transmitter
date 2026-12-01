# ESP Radio Transmitter

An ESP32 Wi-Fi to Bluetooth Classic A2DP audio bridge. The experimental SBC mode encodes audio on the host, not on the ESP32.

## Phase 4 - Encoded SBC bridge

This version implements Wi-Fi provisioning, Bluetooth Classic pairing and RTP/UDP reception of externally encoded SBC. The tested PCM version is preserved on branch stable-pcm (fedd1ad).

- Original dual-core ESP32, 4 MB flash, 240 MHz, ESP-IDF 5.5.x.
- Native C, no Arduino, no external libraries, no PSRAM dependency.
- HTTP port 80; DHCP or static IPv4; scan for nearby Wi-Fi networks or enter an SSID manually.
- Network configuration stored in NVS; no Wi-Fi credentials in source files.
- Setup mode on first boot or after an unsuccessful 30-second station connection attempt.
- One factory application partition; OTA is not implemented.

## Build and flash

```sh
source ~/esp/esp-idf/export.sh
idf.py set-target esp32
idf.py build
idf.py -p /dev/ttyUSB0 flash monitor
```

For the first installation only, erase old firmware and NVS if needed:

```sh
idf.py -p /dev/ttyUSB0 erase-flash
```

Do not erase flash for ordinary firmware updates; that would erase saved settings.

## Configure

1. On a clean boot, connect to the open access point `ESP-Radio-Setup` (no password).
2. Stay connected even if your device reports no Internet access.
3. Open `http://192.168.4.1/` in a browser.
4. Scan or enter the Wi-Fi SSID and password. Choose DHCP or Static and enter IPv4 address, mask, gateway and DNS if static.
5. Select **Save & Reboot**. Connect your computer back to the regular network.
6. Find the ESP's IP in the DHCP lease table (or use its configured static IP). Open it for Bluetooth Settings and Stream Status. To change network settings, use Set Factory Defaults and configure the open setup AP again.

If the saved network is unavailable, the ESP returns to setup mode. Setup mode remains active until configuration is saved or the device is restarted.

HTTP is deliberately unencrypted and the LAN settings page is not authenticated. Use a trusted local network only; never expose port 80 to the Internet. The setup AP is open, without a password; anyone within range can access it, change settings, or observe unencrypted provisioning traffic, including the Wi-Fi password entered during setup. Wi-Fi credentials are stored in unencrypted NVS on the device. Set Factory Defaults erases the entire default NVS partition, including local Bluetooth bonds and Wi-Fi settings, on the next boot. It preserves the firmware. A speaker may still remember its old bond; use its pairing mode again.

## Bluetooth pairing

1. Open the ESP's IP address in a browser and put the speaker into pairing mode.
2. Select **Scan devices**, wait for the scan to finish, select the device, and choose **Connect**.
3. The last successful A2DP connection is saved in NVS and reconnected automatically at boot or after an unexpected disconnect. **Disconnect** pauses reconnection until Connect or reboot; **Forget device** removes the saved association and requests removal of the local Bluetooth bond. To switch speakers, disconnect first and scan again.

The scan lists discoverable Classic Bluetooth devices, which may include devices without A2DP. Pairing uses Just Works or legacy PIN 0000; arbitrary PIN entry is not implemented. Bluetooth starts after Wi-Fi is connected. Network provisioning is unchanged.

### Updating from phase 1

Delete the generated local sdkconfig so the new Bluetooth defaults are applied; do not erase flash or NVS:

```sh
git pull
rm -f sdkconfig sdkconfig.old
idf.py build
idf.py -p /dev/ttyUSB0 flash monitor
```

## Send audio from Ubuntu

Install FFmpeg if needed:

```sh
sudo apt install ffmpeg
```

Run the supplied sender (Python 3 standard library only):

```sh
python3 send_sbc.py "https://stream-icy.bauermedia.pt/comercial.aac" 192.168.1.104
# Or a local audio file:
python3 send_sbc.py "/path/to/music.mp3" 192.168.1.104
```

The sender encodes fixed SBC frames using FFmpeg: 44.1 kHz, stereo, 16 blocks,
8 subbands, loudness allocation, bitpool 52 (116 bytes per frame, about
320 kbit/s). It checks the generated frame format and paces RTP/UDP PT 96
packets with the SBC media payload header. Port 5004 is unchanged. The old
VLC L16 command is not compatible with this firmware.

The ESP advertises this SBC format and checks the negotiated codec and MTU
before starting A2DP. It sends already-encoded frames via the ESP-IDF 5.5
external-codec API, with sample timestamps and nominal sample-rate pacing.
The SBC ring targets 24 KiB rounded down to whole frames (about 612 ms),
with 16 and 8 KiB fallbacks. At startup only recent buffered frames are kept;
missing frames are replaced with a pre-encoded SBC silence frame. There is
no PCM conversion, local SBC encoding or adaptive PCM clock correction.
Long-running clock drift and speaker interoperability need hardware testing.
Only one sender IP/port/SSRC is accepted until two seconds of inactivity.

The UDP mailbox remains 16; RTP task priority remains 16. Logs and automatic
web polling remain off. ENABLE_DIAGNOSTICS in main/stream.h controls optional
counters and on-demand heap/Wi-Fi status. Manual web status includes actual
SBC buffer capacity and codec compatibility.

## Updating from PCM

The external codec is an ESP-IDF build-time option, so regenerate sdkconfig:

```sh
git pull
rm -f sdkconfig sdkconfig.old
idf.py build
grep '^CONFIG_BT_A2DP_USE_EXTERNAL_CODEC=' sdkconfig
idf.py -p /dev/ttyUSB0 flash
```

Expected setting: CONFIG_BT_A2DP_USE_EXTERNAL_CODEC=y. Do not erase flash.
The NVS partition, Wi-Fi settings, Bluetooth pairing format and factory reset
behavior are unchanged. Existing custom sdkconfig settings may need reapplying.

To return to the tested PCM firmware:

```sh
git fetch origin
git switch --detach origin/stable-pcm
rm -f sdkconfig sdkconfig.old
idf.py build
idf.py -p /dev/ttyUSB0 flash
```

Return to the experimental SBC branch with git switch main and regenerate
sdkconfig again. Both versions use the same persistent configuration.

RTP and HTTP are unauthenticated; use a trusted LAN. SBC remains lossy;
the host now performs the single SBC encode previously done by the ESP.

# ESP Radio Transmitter

An ESP32 Wi-Fi to Bluetooth Classic A2DP audio bridge for audio streams from a local server such as VLC.

## Phase 1 - network provisioning

This version implements Wi-Fi configuration only. Bluetooth pairing and audio streaming will be added in later phases.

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
6. Find the ESP's IP in the serial monitor or DHCP lease table, and open it to change network settings. Re-enter the Wi-Fi password when saving.

If the saved network is unavailable, the ESP returns to setup mode. Setup mode remains active until configuration is saved or the device is restarted.

HTTP is deliberately unencrypted and the LAN settings page is not authenticated. Use a trusted local network only; never expose port 80 to the Internet. The setup AP is open, without a password; anyone within range can access it, change settings, or observe unencrypted provisioning traffic, including the Wi-Fi password entered during setup. Wi-Fi credentials are stored in unencrypted NVS on the device. A physical flash erase resets the network configuration.

## Planned phases

- Bluetooth discovery, pairing, disconnection, and persistent reconnection via a local web page.
- A2DP audio test while connected to Wi-Fi.
- RTP/UDP PCM audio receiver and buffer, with VLC as the source.
- Long-running coexistence and audio stability tests.

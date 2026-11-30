# ESP Radio Transmitter

An ESP32 Wi-Fi to Bluetooth Classic A2DP audio bridge for audio streams from a local server such as VLC.

## Phase 2 - network provisioning and Bluetooth

This version implements Wi-Fi provisioning, Bluetooth Classic pairing and a short local A2DP test tone. Network audio streaming is not implemented yet.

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
6. Find the ESP's IP in the serial monitor or DHCP lease table. Open it for Bluetooth Settings or visit /network to change network settings. Re-enter the Wi-Fi password when saving.

If the saved network is unavailable, the ESP returns to setup mode. Setup mode remains active until configuration is saved or the device is restarted.

HTTP is deliberately unencrypted and the LAN settings page is not authenticated. Use a trusted local network only; never expose port 80 to the Internet. The setup AP is open, without a password; anyone within range can access it, change settings, or observe unencrypted provisioning traffic, including the Wi-Fi password entered during setup. Wi-Fi credentials are stored in unencrypted NVS on the device. A physical flash erase resets the network configuration.

## Bluetooth pairing

1. Open the ESP's IP address in a browser and put the speaker into pairing mode.
2. Select **Scan devices**, wait for the scan to finish, select the device, and choose **Connect**.
3. The last successful A2DP connection is saved in NVS and reconnected automatically at boot or after an unexpected disconnect. **Disconnect** pauses reconnection until Connect or reboot; **Forget device** removes the saved association and requests removal of the local Bluetooth bond. To switch speakers, disconnect first and scan again.
4. **Test Audio** plays a quiet tone for five seconds. Keep the speaker volume low. The test uses the internal SBC codec and does not receive network audio.

The scan lists discoverable Classic Bluetooth devices, which may include devices without A2DP. Pairing uses Just Works or legacy PIN 0000; arbitrary PIN entry is not implemented. Bluetooth starts after Wi-Fi is connected. Network provisioning is unchanged.

### Updating from phase 1

Delete the generated local sdkconfig so the new Bluetooth defaults are applied; do not erase flash or NVS:

```sh
git pull
rm -f sdkconfig sdkconfig.old
idf.py build
idf.py -p /dev/ttyUSB0 flash monitor
```

## Planned phases
- RTP/UDP PCM audio receiver and buffer, with VLC as the source.
- Long-running coexistence and audio stability tests.

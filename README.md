# ESP Radio Transmitter

An ESP32 Wi-Fi to Bluetooth Classic A2DP audio bridge for audio streams from a local server such as VLC.

## Phase 3 - RTP audio bridge

This version implements Wi-Fi provisioning, Bluetooth Classic pairing, RTP/UDP L16 reception and a local A2DP test tone.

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
4. **Test Audio** plays a quiet tone for five seconds. Keep the speaker volume low. The test uses the internal SBC codec and is available when no RTP stream is active.

The scan lists discoverable Classic Bluetooth devices, which may include devices without A2DP. Pairing uses Just Works or legacy PIN 0000; arbitrary PIN entry is not implemented. Bluetooth starts after Wi-Fi is connected. Network provisioning is unchanged.

### Updating from phase 1

Delete the generated local sdkconfig so the new Bluetooth defaults are applied; do not erase flash or NVS:

```sh
git pull
rm -f sdkconfig sdkconfig.old
idf.py build
idf.py -p /dev/ttyUSB0 flash monitor
```

## Send audio from VLC on Ubuntu

The ESP32 listens for unicast RTP/UDP on port 5004. Use signed 16-bit big-endian stereo PCM (RTP L16 static payload type 10), 44100 Hz. Do not select MPEG-TS encapsulation. The ESP32 converts samples to little-endian PCM for the Bluetooth SBC encoder.

Replace the destination address and file name with your own:

```sh
cvlc --no-video "/path/to/music.mp3" \
  --sout '#transcode{acodec=s16b,samplerate=44100,channels=2}:rtp{dst=192.168.1.104,port=5004}' \
  vlc://quit
```

For an independent sender test (FFmpeg, if installed):

```sh
ffmpeg -re -i "/path/to/music.mp3" -vn -ac 2 -ar 44100 -c:a pcm_s16be -f rtp -payload_type 10 rtp://192.168.1.104:5004
```

The source can also be a radio URL. Keep the speaker paired and connected. The receiver wakes the Bluetooth task on the first valid RTP packet and requests A2DP START directly, without a buffer prefill or a separate source-readiness query and suspends media after two seconds without valid RTP from the active source. Only one sender (IP, UDP source port and SSRC) is accepted at a time. Stop it and wait two seconds before switching senders.

The PCM ring buffer targets 32 KiB (24 KiB and 16 KiB fallbacks), without prefill in this experiment. The 32 KiB ring holds approximately 186 ms of stereo PCM, with a half-full steady-state target of about 93 ms. This experimental increase uses 8 KiB more RAM than the previous 24 KiB ring; monitor minimum free heap and the largest free block. On connection or reconnection, Wi-Fi scans all channels and prefers the strongest eligible AP advertising the configured SSID. This is not continuous roaming. The diagnostics section shows current Wi-Fi SSID, BSSID, channel, RSSI, free internal byte-addressable heap, minimum free heap since boot, largest contiguous free block, ring capacity and prefill status. The status page displays received and missing packets, discarded late packets, overflow frames, underruns and simple clock corrections. RTP timestamps are ignored: no silence insertion or buffer flush is triggered by timestamp gaps. Sequence numbers are still checked for loss and late/duplicate packets. During underruns, available PCM is played and only the missing portion is zero-filled, with no rebuffering delay. Clock drift correction uses smoothed buffer occupancy (about 0.6–1 second of history), a half-full steady-state target, and a frame-based correction budget capped at 2500 ppm. Positive correction drops frames, negative correction repeats them. This is not a resampler. The UI shows average buffer occupancy, correction rate and separate drop/repeat counts, startup overflow, and missing audio frames. Underruns count consecutive shortage episodes, not each callback. RTP has no authentication; use a trusted LAN.

The UDP receive mailbox is configured for 16 datagrams and the RTP receiver task runs at FreeRTOS priority 16. The PCM buffer capacity targets 32 KiB, subject to the memory fallback; prefill is disabled for this experiment. For the temporary quiet-playback experiment, the status page loads a snapshot on opening and after user actions; there is no periodic polling. Use Refresh Status to obtain another snapshot. After a Bluetooth scan, refresh manually when discovery has finished. Monitor the free heap during playback because queued datagrams consume RAM.

## Updating an existing installation

```sh
git pull
# Regenerate sdkconfig to apply the new UDP mailbox default.
rm -f sdkconfig sdkconfig.old
idf.py build
grep '^CONFIG_LWIP_UDP_RECVMBOX_SIZE=' sdkconfig
idf.py -p /dev/ttyUSB0 flash monitor
```

The expected mailbox setting is 16. Removing sdkconfig also resets any other local build customizations to the project defaults. Do not erase flash. The existing network and Bluetooth configuration are preserved unless you select Set Factory Defaults.

## Temporary quiet-playback experiment

Application and second-stage bootloader logs are disabled in sdkconfig.defaults, and the UART console is disabled. The ESP32 ROM can still emit startup messages before the firmware takes control. The quiet-playback experiment keeps serial logging and periodic polling disabled. The PCM ring remains at 32 KiB and the current experimental playback bypasses prefill, handles shortages without rebuffering, and ignores RTP timestamp discontinuities. The UDP mailbox, task priorities, clock correction algorithm and stream format remain unchanged. Rebuild with regenerated sdkconfig to apply these defaults. Close previously opened status pages before testing, as older copies can still poll the ESP. To minimize HTTP activity, do not refresh during playback; take a final manual snapshot after stopping the stream. Restore the previous logging defaults and polling by reverting the quiet-playback commit bcbcb3d if needed.

## Planned validation

- VLC interoperability and packet format.
- Long-running Wi-Fi/Bluetooth coexistence, memory use and audio stability.


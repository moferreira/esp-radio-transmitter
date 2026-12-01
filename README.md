# ESP Radio Transmitter

Dedicated ESP32 Wi-Fi to Bluetooth Classic A2DP audio bridge.
ESP32, 4 MB flash, 240 MHz, ESP-IDF 5.5.x; no PSRAM dependency.

## Operating modes

- **Setup Mode:** On first boot or after factory reset, connect to the open
  `ESP-Radio-Setup` AP and open `http://192.168.4.1/`. Configure Wi-Fi
  (DHCP or static IPv4) and reboot. Find the ESP's address on the LAN.
  If no Bluetooth peer is saved, the Bluetooth Setup page allows scanning,
  connecting, forgetting and manually refreshing pairing status. After the
  speaker is connected and saved, select **Finish Setup & Reboot**.
  No RTP audio receiver is allocated while configuring.
- **Normal Mode:** If Wi-Fi and a Bluetooth peer are already saved, the ESP
  enters this mode automatically (unless Debug Mode was selected).
  Reconnection to the saved speaker is automatic. The web page has only
  **Debug Mode** and **Factory Defaults** buttons. It has no periodic
  polling, JSON status API or stream statistics.
- **Debug Mode:** Select Debug Mode on the normal page; the ESP saves a mode
  flag in NVS and reboots. Audio works as in Normal Mode, with optional
  counters allocated in RAM and a serial diagnostics task. Use
  `idf.py -p /dev/ttyUSB0 monitor` (115200 baud). Every five seconds the UART
  reports RTP packets/loss/late packets, underruns, discarded/missing
  frames, clock correction, buffer occupancy/capacity, free/minimum/largest
  internal heap, Wi-Fi signal and Bluetooth state, including stack
  high-water marks for the receiver and Bluetooth tasks. Standard
  application/IDF logs up to INFO are enabled. The web page offers
  **Normal Mode** and **Factory Defaults** only. Reopen the root page after
  a mode-change reboot.

Factory Defaults schedules a full NVS erase on reboot before Wi-Fi and
Bluetooth initialize. Firmware is preserved. Mode changes preserve Wi-Fi,
the saved Bluetooth peer and bonds. To change the speaker or network, use
Factory Defaults. A speaker may remember an old bond after factory reset.

The HTTP server remains available on port 80. Setup uses the larger
configuration server; operational modes use a 4 KiB server stack, two
client sockets, and only GET / and POST /api/mode. Forms carry a per-boot
CSRF token; the normal/debug page performs no requests after loading unless
the user clicks a button. HTTP and RTP are unauthenticated/unencrypted:
use a trusted LAN only. Never expose them to the Internet. Setup AP is
open by design; Wi-Fi credentials are stored in unencrypted NVS.

## Build and update

The tested previous PCM firmware remains available on branch `stable-pcm`
(commit `fedd1ad`).

```sh
git pull
rm -f sdkconfig sdkconfig.old
idf.py fullclean
idf.py build
idf.py -p /dev/ttyUSB0 flash
```

Regenerating sdkconfig applies the new project defaults and resets local
build customizations. For an existing installation **do not erase flash**.
The partition table and existing network and Bluetooth NVS data formats
are unchanged. For first installation only, erase old flash if necessary.

Check the final configuration and build size:

```sh
grep -E '^(CONFIG_BTDM_CTRL_BR_EDR_MAX_ACL_CONN|CONFIG_LOG_DEFAULT_LEVEL|CONFIG_LOG_MAXIMUM_LEVEL|CONFIG_LOG_MASTER_LEVEL|CONFIG_ESP_CONSOLE_UART_DEFAULT|CONFIG_LWIP_UDP_RECVMBOX_SIZE)=' sdkconfig
idf.py size
idf.py size-components
idf.py size-files
```

Expected: one ACL connection, default log level 0, maximum log level 3,
master logging control enabled, UART console enabled, UDP mailbox 16.
Use the reports to verify linked RAM/flash consumption, not just the list
of SDK components compiled.

## Send audio from VLC on Ubuntu

The original RTP/UDP stream is unchanged: port 5004, static payload type 10,
L16 signed 16-bit big-endian stereo PCM at 44100 Hz. The ESP's internal
SBC encoder forwards it via A2DP.

```sh
cvlc --no-video "https://stream-icy.bauermedia.pt/comercial.aac" \
  --sout '#transcode{acodec=s16b,samplerate=44100,channels=2}:rtp{dst=192.168.1.104,port=5004}'
```

Replace the source with a local file if desired. The first valid RTP
packet wakes the Bluetooth task; the sender is locked by IP, UDP source
port and SSRC until two seconds without packets. Timestamp gaps are
ignored, late/duplicate packets are discarded, and underruns play the
available audio with only the missing tail filled with silence.
No startup prefill or rebuffering. The existing smoothed clock correction
remains active, with a half-full target and up to 2500 ppm correction.

## Memory and processing changes

- ESP-IDF MINIMAL_BUILD selects only main, common components and transitive
  dependencies. No application GPIO/ADC/PWM/I2S/SPI peripheral services.
  Required low-level drivers may still be linked by the SDK.
- Classic A2DP only; BLE, SPP, HFP, HID, PBAP, cover art and optional
  classic L2CAP/SDP application APIs are disabled. Keep AVRCP coupled to
  A2DP, Wi-Fi security and coexistence. One BR/EDR ACL connection, no SCO.
- IPv4 only; PPP, Wi-Fi enterprise authentication, unused CSI/NAN and
  WebSocket support disabled. WPA2/WPA3 personal settings remain.
- Bootloader logging disabled; application master logging is off unless
  Debug Mode is selected. No per-tag log cache. UART remains configured for
  Debug Mode. ROM/panic output is separate from application logging.
- Bluetooth scan results are allocated only in pairing setup and freed
  after a successful saved connection. AP network interface is created only
  for Wi-Fi setup. On extended network loss, reboot releases audio/BT
  allocations; if Wi-Fi still fails, enter setup AP.
- PCM ring attempts 64, 56, 48, 40, 32, 24 and 16 KiB in order, depending
  on available internal heap and contiguous allocation. Retain a 48 KiB
  free-heap guard at allocation time, plus 4 KiB in Debug Mode. This is
  not a guarantee of later Bluetooth allocations. The actual buffer size
  is reported on the serial monitor in Debug Mode. 64 KiB holds about
  372 ms of PCM. If no suitable ring can be allocated, audio is unavailable.
- RTP receiver runs on core 1, priority 16. The tested Wi-Fi RX/TX and UDP
  mailbox settings and existing RTP/BT task stack sizes are retained.
  Avoid redundant per-packet lock/time checks, variable modulo in the
  ring and clearing PCM already overwritten by the audio callback.
- Counters are not allocated or incremented in Normal Mode; the null
  diagnostic pointer is checked when necessary. Only Debug Mode runs a
  periodic reporting task. Debug timing and RAM use differ from Normal Mode.

## Validation

Test Normal Mode first with the web page closed and the known VLC command.
Then enter Debug Mode, attach the serial monitor, and verify heap reserve,
actual ring size, stack margins, packet loss and audio continuity. Test
Normal Mode again, reboot persistence, Wi-Fi recovery, factory reset,
and fresh Wi-Fi/Bluetooth pairing. The ESP-IDF build and hardware behavior
must be validated on the target. Avoid using the Web interface during
audio quality tests.

Rollback to the tested PCM firmware:

```sh
git fetch origin
git switch --detach origin/stable-pcm
rm -f sdkconfig sdkconfig.old
idf.py fullclean
idf.py build
idf.py -p /dev/ttyUSB0 flash
```

Use `git switch main` to return to the optimized version, regenerate
sdkconfig and rebuild. Do not erase NVS.

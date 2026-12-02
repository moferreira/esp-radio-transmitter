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
  Bluetooth connects to the saved speaker only when valid RTP is arriving.
  The web page offers
  **Debug Mode**, **Factory Defaults** and **Firmware Update**. It has no periodic
  polling, JSON status API or stream statistics.
- **Debug Mode:** Select Debug Mode on the normal page; the ESP saves a mode
  flag in NVS and reboots. Audio works as in Normal Mode, with optional
  counters allocated in RAM and a serial diagnostics task. Use
  `idf.py -p /dev/ttyUSB0 monitor` (115200 baud). Every five seconds the UART
  reports RTP packets/loss/late packets, underruns, discarded/missing
  frames, clock correction, buffer occupancy/capacity, free/minimum/largest
  internal heap, Wi-Fi signal and Bluetooth state, including stack
  high-water marks for the receiver and Bluetooth tasks. The Bluetooth
  `BT_DIAG` lines record connection/disconnection requests and timeouts,
  A2DP connection-state events, and GAP ACL connection/disconnection
  completion events (peer MAC, ESP status, decoded HCI reason, link/media
  state and active RTP). The existing five-second report includes link
  state, automatic reconnection flag, suppressed source and remaining
  retry/connect/disconnect timeouts in milliseconds (-1 means not applicable). The HCI and A2DP reason
  namespaces are different: e.g. ESP status 0x115 corresponds to HCI
  0x15 (remote power off), whereas A2DP disc_rsn=0 only means normal
  disconnection. A speaker may not report a specific power-off reason.
  These event logs are enabled only in Debug Mode with a saved peer;
  no extra periodic task. Standard
  application/IDF logs up to INFO are enabled. The web page offers
  **Normal Mode**, **Factory Defaults** and **Firmware Update**. Reopen the root page after
  a mode-change reboot.

Factory Defaults schedules a full NVS erase on reboot before Wi-Fi and
Bluetooth initialize. Firmware is preserved. Mode changes preserve Wi-Fi,
the saved Bluetooth peer and bonds. To change the speaker or network, use
Factory Defaults. A speaker may remember an old bond after factory reset.

The HTTP server remains available on port 80. Setup uses the larger
configuration server; operational modes use a 4 KiB server stack, two
client sockets, GET /, POST /api/mode, POST /api/firmware and POST /api/stop. Forms carry a per-boot
CSRF token; the normal/debug page performs no requests after loading unless
the user clicks a button. HTTP and RTP are unauthenticated/unencrypted:
use a trusted LAN only. Never expose them to the Internet. Setup AP is
open by design; Wi-Fi credentials are stored in unencrypted NVS.

## Stream-driven Bluetooth control

No Play API, polling, permanent HTTP client or configured server address.
Valid RTP starts connection attempts; failed attempts are retried after
five seconds when RTP continues (an in-flight attempt can take up to 30
seconds). An abnormal A2DP loss is retried. An unexpected A2DP disconnect
from an established link is correlated with the ACL HCI reason (up to
1.5 seconds). Explicit HCI power-off or a normal A2DP disconnect with
HCI 0x00 (success/unspecified reason) or 0x13 (remote user terminated)
requests Stop; a link timeout, local host termination, other failure or
missing ACL reason is retried. Debug Mode
reports the decision in BT_DIAG LOSS_DECISION (HCI decimal, -1 if absent).
Stop suppresses playback and schedules one HTTP POST /api/receiver/stop
to the RTP sender's IPv4 address, port 80. HCI 0x00 by itself is not used
as proof of power-off. A failed initial connection never requests Stop.

The sender first terminates VLC on a user Stop, then POSTs /api/stop
to the ESP's port 80. Both requests are empty with X-Radio-Control: 1
and X-Radio-RTP-Port (the RTP source UDP port). The ESP accepts Stop
only from the most recent RTP source address and port; when the server
cannot identify the port, an unqualified Stop is accepted only if RTP
is already inactive. The server verifies the notification against the
current VLC socket. This limits stale requests from earlier playback,
but rare source-port reuse is still possible.
Locally requested disconnects (Stop, idle, connection timeout or OTA)
do not echo Stop. The stopped RTP source tuple (IP, port, SSRC) stays
suppressed, even through a temporary packet gap or a failed HTTP request.
A different tuple can start after two seconds of silence from the old
source. VLC generates a new SSRC/source port when Play starts a new
process; a custom sender reusing the exact tuple must change it or reset
the ESP to re-arm. A Bluetooth link with no RTP for
30 seconds is disconnected (RADIO_IDLE_DISCONNECT_SECONDS in bluetooth.c).
A normal A2DP disconnection can have causes other than the power button.

If the ACL disconnects without an A2DP callback, the firmware requests
disconnect after the 1.5-second correlation window. If DISCONNECTING
never completes, recovery restarts the ESP after 15 seconds, deferred
during an OTA or while packets of a deliberately suppressed stream
continue arriving. Recovery does not assume the BT stack is disconnected.
The short outbound HTTP exchange is bounded to 1.5 seconds and runs
outside callbacks/locks, on the existing Bluetooth task. An unacknowledged
Stop is not retried blindly; the local stream remains suppressed.
Trusted LAN only: the control header prevents ordinary browser form
requests but is not cryptographic authentication.

Deploy the matching web_radio update before the ESP firmware. The
existing RTP format, buffer algorithm and setup/pairing procedure remain.

## Build and update

The tested pre-OTA optimized firmware is on branch `stable-pcm-optimized`
(commit `a8708d6`). The earlier PCM version remains on `stable-pcm`.

```sh
git pull
rm -f sdkconfig sdkconfig.old
idf.py fullclean
idf.py build
idf.py -p /dev/ttyUSB0 flash
```

Regenerating sdkconfig applies the new project defaults and resets local
build customizations. For an existing installation **do not erase flash**.
The first OTA-capable installation **requires USB flashing with idf.py flash**,
not app-flash or an OTA upload: the partition table, bootloader and initial
OTA metadata must be installed together. NVS (0x9000, 0x6000 bytes) and
PHY (0xf000) are unchanged; do not erase flash if you want to keep settings.
Inspect build/flash_args or flasher_args.json before flashing: expect
bootloader at 0x1000, partition table at 0x8000, ota_data_initial.bin at
0x10000 and application at 0x20000. The two app slots are 1984 KiB each
(0x20000 and 0x210000). The IDF bootloader initializes blank OTA metadata
and boots OTA 0. No extra factory app is needed.

## Firmware Update (OTA)

After the one-time USB migration, open the ESP's root page in Normal or
Debug Mode. **Firmware Update** accepts only the application binary
`build/esp_radio_transmitter.bin` from an OTA-capable build, not a full
flash image, an unrelated project or the old single-slot version.
The compatibility descriptor `ESP_RADIO_OTA_LAYOUT_1` is checked in
the first image block. Only upload your trusted build artifacts.
The version shown is the ESP-IDF application project version.

Click Upload Firmware & Restart. The update task and its 4 KiB transfer
buffer are allocated only for the request; the existing PCM buffer is
released, RTP audio processing is disabled and the speaker is disconnected.
The UDP task can still drain incoming packets until reboot. Stop the sender
before updating if possible. No additional polling or permanent OTA task.
The inactive app slot is erased/written incrementally. The SDK validates
the image and exact image length (including its appended hash) before
changing the boot partition. A partial/invalid upload
restarts the previous firmware. Do not remove power during an update.

Rollback is enabled in the bootloader. After an OTA boot the firmware
checks saved network connection, HTTP server, Bluetooth profile initialization
and (if paired) UDP listener. It does not require the speaker to be powered
on or the sender to be playing. With no saved network, a working setup AP
is accepted. A failed check rejects the candidate; a reset before
confirmation also causes bootloader rollback. This is a startup health
check, not a guarantee of audio quality or protection from every later
failure. NVS is not modified by OTA, and Normal/Debug preference is preserved.
The root page shows the current version and slot so you can verify the reboot.

For Play Media distribution, build and generate a full installation image:
```sh
idf.py build
idf.py merge-bin -f raw --fill-flash-size 4MB -o esp-radio-full.bin
```
A full merged image is for a new ESP32 or deliberate clean installation
at flash address 0x0; it erases Wi-Fi/Bluetooth settings. Use the plain
application binary for OTA. No TLS or cryptographic publisher authentication
is configured; the compatibility marker is not a signature. Trusted LAN only.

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

Return to the pre-OTA optimized firmware over USB (restores the original
single-slot partition table; not an OTA operation):

```sh
git fetch origin
git switch --detach origin/stable-pcm-optimized
rm -f sdkconfig sdkconfig.old
idf.py fullclean
idf.py build
idf.py -p /dev/ttyUSB0 flash
```

Use `git switch main` to return to the OTA version, regenerate
sdkconfig and rebuild. Do not erase NVS.

#!/usr/bin/env python3
"""Encode on the host and send complete SBC frames over RTP/UDP."""
import argparse
import secrets
import socket
import struct
import subprocess
import time

FRAME_BYTES = 116
SAMPLES = 128
RATE = 44100
FRAMES_PER_PACKET = 8

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", help="Audio file or radio URL")
    parser.add_argument("destination", help="ESP IPv4 address")
    parser.add_argument("--port", type=int, default=5004)
    args = parser.parse_args()
    command = ["ffmpeg", "-nostdin", "-hide_banner", "-loglevel", "error",
               "-i", args.source, "-vn", "-ac", "2", "-ar", str(RATE),
               "-c:a", "sbc", "-b:a", "320k", "-sbc_delay", "0.013",
               "-f", "sbc", "pipe:1"]
    seq = secrets.randbits(16)
    stamp = secrets.randbits(32)
    ssrc = secrets.randbits(32)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        with subprocess.Popen(command, stdout=subprocess.PIPE) as proc:
            deadline = time.monotonic()
            try:
                while True:
                    data = proc.stdout.read(FRAME_BYTES * FRAMES_PER_PACKET)
                    if not data:
                        break
                    if len(data) % FRAME_BYTES:
                        raise ValueError("Incomplete SBC frame from FFmpeg")
                    for off in range(0, len(data), FRAME_BYTES):
                        if data[off:off+3] != bytes((0x9c, 0xb9, 52)):
                            raise ValueError("Unexpected SBC frame format; expected 44.1 kHz stereo, bitpool 52")
                    frames = len(data) // FRAME_BYTES
                    now = time.monotonic()
                    if deadline < now - 0.1:
                        deadline = now
                    if deadline > now:
                        time.sleep(deadline - now)
                    header = struct.pack("!BBHII", 0x80, 96, seq, stamp, ssrc)
                    sock.sendto(header + bytes((frames,)) + data, (args.destination, args.port))
                    seq = (seq + 1) & 0xffff
                    stamp = (stamp + frames * SAMPLES) & 0xffffffff
                    deadline += frames * SAMPLES / RATE
                if proc.wait():
                    raise SystemExit("FFmpeg failed")
            except KeyboardInterrupt:
                pass
            finally:
                if proc.poll() is None:
                    proc.terminate()
                    try:
                        proc.wait(timeout=3)
                    except subprocess.TimeoutExpired:
                        proc.kill()
                        proc.wait()

if __name__ == "__main__":
    main()

"""Shared SCPI-over-MIDI transport and FIR kernel helpers."""
import base64
import os
import select
import struct
import time

# (fs, src_ratio, max_eq_taps)
RATE_TABLE = [
    (44100,  8, 2048),
    (48000,  8, 2048),
    (88200,  4,  768),
    (96000,  4,  768),
    (176400, 2,  192),
    (192000, 2,  192),
    (352800, 1,  192),
    (384000, 1,  192),
]


class ScpiMidi:
    def __init__(self, dev="/dev/snd/midiC4D0"):
        self.fd = os.open(dev, os.O_RDWR | os.O_NONBLOCK)

    def query(self, cmd, timeout=1.0):
        while select.select([self.fd], [], [], 0.01)[0]:
            os.read(self.fd, 4096)
        os.write(self.fd, b"\xf0\x7e" + (cmd + "\n").encode() + b"\xf7")
        buf = bytearray()
        t0 = time.time()
        while time.time() - t0 < timeout:
            r, _, _ = select.select([self.fd], [], [], 0.05)
            if r:
                buf.extend(os.read(self.fd, 4096))
                if b"\xf7" in buf:
                    s = buf.find(b"\xf0\x7e")
                    e = buf.find(b"\xf7", s)
                    if s >= 0 and e > s:
                        return buf[s + 2 : e].decode(errors="replace").strip()
        return "<timeout>"

    def send(self, cmd):
        os.write(self.fd, b"\xf0\x7e" + (cmd + "\n").encode() + b"\xf7")
        time.sleep(0.05)

    def close(self):
        os.close(self.fd)


def upload_fir(scpi, taps, delay, gain_q30=0x40000000):
    """Upload a single-impulse FIR kernel of length `taps` via chunked EQ:KERnel:LOAD."""
    scpi.send("*CLS")
    words = [0] * taps
    words[delay] = gain_q30
    chunk = 256
    for off in range(0, taps, chunk):
        c = min(chunk, taps - off)
        b64 = base64.b64encode(struct.pack(f"<{c}i", *words[off : off + c])).decode()
        scpi.send(f'EQ:KERnel:LOAD {taps},{off},{c},"{b64}"')
    return scpi.query("SYST:ERR?")

#!/usr/bin/env python3
"""Read the game's RTON files (its binary JSON): saves, quests, layouts, event schedules.

    rton.py FILE              print it as JSON
    rton.py FILE | jq ...     for example '.objects[].objclass'

From Python: rton.load(path), or rton.Reader(data).decode() for a block inside a bigger file.

References to other objects come out as text: RTID(name@file), RTID() for an empty one, and RTIDW() for an empty weak one.
"""
import json
import struct
import sys


class Reader:
    def __init__(self, data, pos=0):
        self.d, self.p = data, pos
        self.latin, self.utf8 = [], []          # strings the file refers back to by number

    def take(self, n):
        x = self.d[self.p:self.p + n]
        if len(x) != n:
            raise ValueError(f"the data ends at {self.p}")
        self.p += n
        return x

    def u8(self):
        return self.take(1)[0]

    def fixed(self, n, signed=False):
        return int.from_bytes(self.take(n), "little", signed=signed)

    def uvar(self):
        res = shift = 0
        while True:
            x = self.u8()
            res |= (x & 0x7F) << shift
            if x < 0x80:
                return res
            shift += 7

    def svar(self):
        n = self.uvar()
        return -(n + 1) // 2 if n % 2 else n // 2

    def text8(self):
        return self.take(self.uvar()).decode("latin1")

    def text(self):
        self.uvar()                             # its length in characters; the bytes follow
        return self.take(self.uvar()).decode("utf-8", "replace")

    def reference(self):
        kind = self.u8()
        if kind == 0:
            return "RTID()"
        if kind == 2:
            where = self.text()
            second, first = self.uvar(), self.uvar()
            return f"RTID({first}.{second}.{self.take(4)[::-1].hex()}@{where})"
        if kind == 3:
            where = self.text()
            return f"RTID({self.text()}@{where})"
        raise ValueError(f"reference of kind {kind} at {self.p}")

    def value(self, tag):
        if tag in (0x00, 0x01):
            return tag == 0x01
        if tag in (0x09, 0x0B, 0x11, 0x13, 0x21, 0x27, 0x41, 0x47):
            return 0
        if tag in (0x23, 0x43):
            return 0.0
        if tag in (0x08, 0x10, 0x20, 0x40):
            return self.fixed({0x08: 1, 0x10: 2, 0x20: 4, 0x40: 8}[tag], signed=True)
        if tag in (0x0A, 0x12, 0x26, 0x46):
            return self.fixed({0x0A: 1, 0x12: 2, 0x26: 4, 0x46: 8}[tag])
        if tag == 0x22:
            return struct.unpack("<f", self.take(4))[0]
        if tag == 0x42:
            return struct.unpack("<d", self.take(8))[0]
        if tag in (0x24, 0x28, 0x44, 0x48):
            return self.uvar()
        if tag in (0x25, 0x29, 0x45, 0x49):
            return self.svar()
        if tag == 0x81:
            return self.text8()
        if tag == 0x82:
            return self.text()
        if tag == 0x90:
            self.latin.append(self.text8())
            return self.latin[-1]
        if tag == 0x91:
            return self.latin[self.uvar()]
        if tag == 0x92:
            self.utf8.append(self.text())
            return self.utf8[-1]
        if tag == 0x93:
            return self.utf8[self.uvar()]
        if tag == 0x83:
            return self.reference()
        if tag == 0x84:                         # nothing follows it; only saves have it
            return "RTIDW()"
        if tag == 0x85:
            return self.object()
        if tag == 0x86:
            if self.u8() != 0xFD:
                raise ValueError(f"no list start at {self.p - 1}")
            items = [self.value(self.u8()) for _ in range(self.uvar())]
            if self.u8() != 0xFE:
                raise ValueError(f"no list end at {self.p - 1}")
            return items
        raise ValueError(f"unknown tag {tag:#04x} at {self.p - 1}")

    def object(self):
        out = {}
        while (tag := self.u8()) != 0xFF:
            key = self.value(tag)
            out[key] = self.value(self.u8())
        return out

    def decode(self):
        if self.take(4) != b"RTON":
            raise ValueError("not an RTON file")
        self.fixed(4)                           # the format's version, always 1 so far
        out = self.object()
        if self.take(4) != b"DONE":
            raise ValueError(f"no DONE at {self.p - 4}")
        return out


def load(path):
    with open(path, "rb") as f:
        return Reader(f.read()).decode()


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    json.dump(load(sys.argv[1]), sys.stdout, indent=1, ensure_ascii=False)
    print()

"""PRS decompressor (Sonic Team LZ77 variant used by NiGHTS on Saturn).

Usage: python prs.py in.PRS out.bin
"""
import sys


def decompress(src: bytes) -> bytes:
    out = bytearray()
    pos = 0
    bits = 0
    nbits = 0

    def bit():
        nonlocal pos, bits, nbits
        if nbits == 0:
            bits = src[pos]
            pos += 1
            nbits = 8
        b = bits & 1
        bits >>= 1
        nbits -= 1
        return b

    while True:
        if bit():
            out.append(src[pos])
            pos += 1
            continue
        if bit():
            w = src[pos] | (src[pos + 1] << 8)
            pos += 2
            if w == 0:
                break
            size = w & 7
            off = (w >> 3) - 0x2000
            if size == 0:
                size = src[pos] + 1
                pos += 1
            else:
                size += 2
        else:
            size = ((bit() << 1) | bit()) + 2
            off = src[pos] - 0x100
            pos += 1
        start = len(out) + off
        if start < 0:
            raise ValueError("bad offset at %d" % pos)
        for i in range(size):
            out.append(out[start + i])
    return bytes(out)


if __name__ == "__main__":
    data = open(sys.argv[1], "rb").read()
    out = decompress(data)
    open(sys.argv[2], "wb").write(out)
    print(len(data), "->", len(out))

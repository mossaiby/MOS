#!/usr/bin/env python3
"""Reference LZNT1 compressor (greedy), used to test the driver's decompressor.
Usage: lznt1_compress.py IN OUT"""
import sys

def compress_chunk(data):
    out = bytearray()
    pos = 0
    n = len(data)
    while pos < n:
        flags = 0
        group = bytearray()
        for bit in range(8):
            if pos >= n:
                break
            # split for the current position
            lbits = 12
            q = pos - 1 if pos else 0
            while pos and q >= 0x10:
                lbits -= 1
                q >>= 1
            maxlen = (1 << lbits) - 1 + 3
            maxback = 1 << (16 - lbits)
            best_len, best_back = 0, 0
            for back in range(1, min(pos, maxback) + 1):
                l = 0
                while l < maxlen and pos + l < n and data[pos + l] == data[pos + l - back]:
                    l += 1
                if l > best_len:
                    best_len, best_back = l, back
            if best_len >= 3:
                flags |= 1 << bit
                t = ((best_back - 1) << lbits) | (best_len - 3)
                group += bytes((t & 0xFF, t >> 8))
                pos += best_len
            else:
                group.append(data[pos])
                pos += 1
        out.append(flags)
        out += group
    return out

def compress(data):
    out = bytearray()
    for i in range(0, len(data), 4096):
        chunk = data[i:i + 4096]
        c = compress_chunk(chunk)
        if len(c) < len(chunk):
            out += (0xB000 | (len(c) - 1)).to_bytes(2, 'little') + c
        else:
            out += (0x3000 | (len(chunk) - 1)).to_bytes(2, 'little') + chunk
    return out + b'\0\0'

if __name__ == '__main__':
    d = open(sys.argv[1], 'rb').read()
    open(sys.argv[2], 'wb').write(compress(d))

#!/usr/bin/env python3
"""bin2c NAME IN OUT: emit `static const unsigned char NAME[] = {...};` for embedding."""
import sys

name, src, out = sys.argv[1:4]
data = open(src, "rb").read()
with open(out, "w", newline="\n") as f:
    f.write("/* generated from %s by tools/bin2c.py */\n" % src)
    f.write("static const unsigned char %s[%d] = {\n" % (name, len(data)))
    for i in range(0, len(data), 16):
        f.write("    " + ", ".join("0x%02x" % b for b in data[i:i + 16]) + ",\n")
    f.write("};\n")

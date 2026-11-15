#!/usr/bin/env python3
"""Write an /etc/shadow for MOS: one line per account,

    name:$pbkdf2-sha256$ITERATIONS$SALT_HEX$HASH_HEX:

PBKDF2-HMAC-SHA256 (RFC 8018) with a random 16-byte salt and a 32-byte key; libc's
crypt() verifies the same format. Usage: mkshadow.py OUT name=password ..."""
import hashlib
import os
import sys

ITERATIONS = 10000


def hash_password(password):
    salt = os.urandom(16)
    dk = hashlib.pbkdf2_hmac("sha256", password.encode(), salt, ITERATIONS, 32)
    return "$pbkdf2-sha256$%d$%s$%s" % (ITERATIONS, salt.hex(), dk.hex())


def main():
    out, accounts = sys.argv[1], sys.argv[2:]
    with open(out, "w", newline="\n") as f:
        for a in accounts:
            name, _, password = a.partition("=")
            f.write("%s:%s:\n" % (name, hash_password(password)))


if __name__ == "__main__":
    main()

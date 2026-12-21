#!/usr/bin/env python3
"""Write AES-128-GCM test vectors for dpdk-test-crypto-perf decryption runs, which
need a real tag. crypto-perf rejects a plaintext longer than --buffer-sz, so each
size gets its own file, gcm_<size>.data, with one test named "gcm".
Usage: gcm_vectors.py [sizes...]
"""
import sys

from cryptography.hazmat.primitives.ciphers.aead import AESGCM

KEY, IV, AAD = bytes(range(16)), bytes(range(0x40, 0x4C)), bytes(range(0x80, 0x90))


def field(name: str, data: bytes) -> str:
    rows = [", ".join(f"0x{b:02x}" for b in data[i : i + 16]) for i in range(0, len(data), 16)]
    return f"{name} =\n" + ",\n".join(rows) + "\n"


for n in [int(s) for s in sys.argv[1:]] or [64, 1200, 16384]:
    plain = bytes((i * 7 + 3) & 0xFF for i in range(n))
    sealed = AESGCM(KEY).encrypt(IV, plain, AAD)
    text = "# Global section\n" + field("plaintext", plain) + field("ciphertext", sealed[:n])
    text += field("aead_key", KEY) + field("aead_iv", IV) + field("aad", AAD)
    text += "[gcm]\n" + field("digest", sealed[n:])
    open(f"gcm_{n}.data", "w").write(text)

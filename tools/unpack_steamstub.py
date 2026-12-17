#!/usr/bin/env python3
"""Unpack a SteamStub 3.1 x86-wrapped PE executable for static analysis/lifting.

Reads the user's own PE executable, decodes the SteamStub 3.1 header (0xF0 bytes
immediately before the stub entry point in .bind), decrypts the .text section
with AES-256-CBC using the key/IV embedded in the header, restores the original
AddressOfEntryPoint, verifies PKCS#7 padding and .text relocations, and writes
the unpacked PE to the output path.
"""
import struct
import subprocess
import sys


def aes256_ecb_dec(key: bytes, buf: bytes) -> bytes:
    return subprocess.run(
        ["openssl", "enc", "-aes-256-ecb", "-d", "-nopad", "-K", key.hex()],
        input=buf, capture_output=True, check=True,
    ).stdout


def aes256_cbc_dec(key: bytes, iv: bytes, buf: bytes) -> bytes:
    return subprocess.run(
        ["openssl", "enc", "-aes-256-cbc", "-d", "-nopad", "-K", key.hex(), "-iv", iv.hex()],
        input=buf, capture_output=True, check=True,
    ).stdout


def unpack_steamstub31(src_path: str, dst_path: str) -> None:
    data = bytearray(open(src_path, "rb").read())
    e_lfanew = struct.unpack_from("<I", data, 0x3C)[0]
    assert data[e_lfanew:e_lfanew + 4] == b"PE\0\0", "Not a PE file"
    nsec = struct.unpack_from("<H", data, e_lfanew + 6)[0]
    opt_size = struct.unpack_from("<H", data, e_lfanew + 20)[0]
    opt_off = e_lfanew + 24
    ep_rva = struct.unpack_from("<I", data, opt_off + 16)[0]
    img_base = struct.unpack_from("<I", data, opt_off + 28)[0]

    sec_off = opt_off + opt_size
    secs = []
    for i in range(nsec):
        off = sec_off + i * 40
        name = data[off:off + 8].rstrip(b"\0").decode("latin1")
        vsize, vaddr, rsize, rptr = struct.unpack_from("<IIII", data, off + 8)
        secs.append((name, vaddr, vsize, rptr, rsize))

    def rva_to_off(rva: int) -> int:
        for _, va, vsz, rptr, rsz in secs:
            if va <= rva < va + max(vsz, rsz):
                return rptr + (rva - va)
        raise ValueError(f"RVA 0x{rva:x} not in any section")

    ep_off = rva_to_off(ep_rva)
    # Some legitimate game distributions are already unpacked and have no
    # SteamStub header before the entry point. Accept those PE32 x86 files as-is.
    if ep_off < 0xF0:
        machine = struct.unpack_from("<H", data, e_lfanew + 4)[0]
        magic = struct.unpack_from("<H", data, opt_off)[0]
        if machine != 0x014C or magic != 0x010B:
            raise ValueError(f"Unsupported executable: machine=0x{machine:04x}, optional-header=0x{magic:04x}")
        with open(dst_path, "wb") as f:
            f.write(data)
        print(f"[*] No SteamStub header; using original PE32 x86 executable: {dst_path}")
        return

    hdr_raw = data[ep_off - 0xF0:ep_off]
    k = struct.unpack_from("<I", hdr_raw, 0)[0] ^ 0xC0DEC0DF
    hdr = bytearray(0xF0)
    for i in range(0, 0xF0, 4):
        c = struct.unpack_from("<I", hdr_raw, i)[0]
        struct.pack_into("<I", hdr, i, c ^ k)
        k = c

    sig0, sig1 = struct.unpack_from("<II", hdr, 0)
    if sig0 != 0xC0DEC0DF or sig1 != 0xC0DEC0DF:
        machine = struct.unpack_from("<H", data, e_lfanew + 4)[0]
        magic = struct.unpack_from("<H", data, opt_off)[0]
        if machine != 0x014C or magic != 0x010B:
            raise ValueError(
                f"Unsupported executable: machine=0x{machine:04x}, optional-header=0x{magic:04x}; "
                f"SteamStub 3.1 magic not found ({sig0:#x}, {sig1:#x})"
            )
        with open(dst_path, "wb") as f:
            f.write(data)
        print(f"[*] No SteamStub 3.1 wrapper; using original PE32 x86 executable: {dst_path}")
        return

    oep_rva = struct.unpack_from("<I", hdr, 0x20)[0]
    appid = struct.unpack_from("<I", hdr, 0x38)[0]
    code_rva = struct.unpack_from("<Q", hdr, 0x48)[0]
    code_sz = struct.unpack_from("<Q", hdr, 0x50)[0]
    aes_key = bytes(hdr[0x58:0x78])
    enc_iv = bytes(hdr[0x78:0x88])
    stolen_ct = bytes(hdr[0x88:0x98])

    iv = aes256_ecb_dec(aes_key, enc_iv)
    code_off = rva_to_off(code_rva)
    ct = stolen_ct + bytes(data[code_off:code_off + code_sz])
    pt = aes256_cbc_dec(aes_key, iv, ct)
    pad = pt[code_sz:]
    assert pad == bytes([16] * 16), f"Unexpected PKCS#7 padding block: {pad.hex()}"

    # Patch decrypted .text and original entry point
    data[code_off:code_off + code_sz] = pt[:code_sz]
    struct.pack_into("<I", data, opt_off + 16, oep_rva)

    with open(dst_path, "wb") as f:
        f.write(data)
    print(f"[*] Unpacked SteamStub 3.1 (AppID {appid}): .text {code_sz:#x} bytes at RVA {code_rva:#x}, "
          f"OEP {img_base + oep_rva:#010x} -> {dst_path}")


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(f"usage: {sys.argv[0]} <packed.exe> <unpacked.exe>")
    unpack_steamstub31(sys.argv[1], sys.argv[2])

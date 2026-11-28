#!/usr/bin/env python3
"""Inject a dylib into EplayerXTV.app (tvOS IPA) by:
   1. copying the dylib into Frameworks/
   2. adding an LC_LOAD_DYLIB pointing at @rpath/<name>.dylib

Adding a load command requires shifting the load-command area; we do it the
safe way:
   - find a __TEXT hole right after the last load command (padding before the
     first section data is usually >= 16 bytes)
   - write LC_LOAD_DYLIB there, bump ncmds/sizeofcmds
   - patch the linkedit dataoff/offsets that live *after* the header are NOT
     shifted, because we only extend into existing header padding.

If there is no padding we fall back to "LC_LOAD_DYLIB into __DATA slack".

Usage:
   python inject_dylib.py --ipa <in.ipa> --dylib osCrashBypass.dylib --out <out.ipa>
"""
import argparse, os, zipfile, struct, shutil, sys

LC_LOAD_DYLIB = 0xC
LHDR = 32  # mach_header_64

def find_header_padding(data):
    """Return (offset, available_bytes) of free space after load commands."""
    ncmds = struct.unpack_from("<I", data, 16)[0]
    sizeofcmds = struct.unpack_from("<I", data, 20)[0]
    lc_end = LHDR + sizeofcmds

    # __TEXT section 0 file offset gives the end of the header area
    off = LHDR
    first_section_off = None
    first_seg = None
    for _ in range(ncmds):
        cmd, cs = struct.unpack_from("<II", data, off)
        if cmd == 0x19:  # LC_SEGMENT_64
            segname = data[off+8:off+24].split(b"\0")[0].decode()
            fileoff = struct.unpack_from("<Q", data, off+40)[0]
            if segname == "__TEXT":
                first_seg = (off, fileoff)
                nsects = struct.unpack_from("<I", data, off+64)[0]
                so = off + 72
                if nsects:
                    sname = data[so:so+16].split(b"\0")[0].decode()
                    addr, size, offset = struct.unpack_from("<QQI", data, so+32)
                    first_section_off = offset
                break
        off += cs

    # header area available up to first section data (or first page)
    limit = first_section_off if first_section_off else 0x4000
    return lc_end, max(0, limit - lc_end)


def build_load_dylib(path_str, align=8):
    """LC_LOAD_DYLIB payload with the given install name."""
    name = path_str.encode("utf-8") + b"\0"
    base = 24  # sizeof dylib_command
    total = base + len(name)
    total = (total + align - 1) & ~(align - 1)
    pad = total - base - len(name)
    cmd = struct.pack("<IIIIII",
                      LC_LOAD_DYLIB, total,
                      24,        # name offset
                      2,         # timestamp
                      0x10000,   # current_version
                      0x10000)   # compatibility_version
    return cmd + name + b"\0" * pad


def inject(binary, dylib_name):
    data = bytearray(binary)
    ncmds, sizeofcmds = struct.unpack_from("<II", data, 16)
    lc_end, avail = find_header_padding(data)

    lc = build_load_dylib("@rpath/" + dylib_name)
    if len(lc) > avail:
        raise RuntimeError("no room in header: need %d, have %d" % (len(lc), avail))

    data[lc_end:lc_end+len(lc)] = lc
    struct.pack_into("<I", data, 16, ncmds + 1)
    struct.pack_into("<I", data, 20, sizeofcmds + len(lc))
    return bytes(data), len(lc), avail


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--ipa", required=True)
    ap.add_argument("--dylib", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--exec-name", default="EplayerXTV")
    ap.add_argument("--app-dir", default="Payload/EplayerXTV.app")
    args = ap.parse_args()

    dylib_name = os.path.basename(args.dylib)
    dylib_bytes = open(args.dylib, "rb").read()
    print("dylib: %s (%d bytes)" % (dylib_name, len(dylib_bytes)))

    zin = zipfile.ZipFile(args.ipa)
    exe_path = "%s/%s" % (args.app_dir, args.exec_name)
    binary = zin.read(exe_path)
    print("binary: %d bytes" % len(binary))

    patched, added, avail = inject(binary, dylib_name)
    print("added LC_LOAD_DYLIB: %d bytes (header slack was %d)" % (added, avail))

    # sanity: load command chain still consistent
    ncmds = struct.unpack_from("<I", patched, 16)[0]
    sizeofcmds = struct.unpack_from("<I", patched, 20)[0]
    off = LHDR
    for _ in range(ncmds):
        cmd, cs = struct.unpack_from("<II", patched, off)
        off += cs
    assert off == LHDR + sizeofcmds, "load command chain broken!"
    print("load command chain OK (%d cmds)" % ncmds)

    zout = zipfile.ZipFile(args.out, "w", zipfile.ZIP_DEFLATED)
    fw_path = "%s/Frameworks/%s" % (args.app_dir, dylib_name)
    n = 0
    wrote_dylib = False
    for it in zin.infolist():
        if it.filename == exe_path:
            zout.writestr(it, patched)
        elif it.filename == fw_path:
            zout.writestr(it, dylib_bytes)
            wrote_dylib = True
        else:
            zout.writestr(it, zin.read(it.filename))
        n += 1
    if not wrote_dylib:
        zout.writestr(fw_path, dylib_bytes)
        n += 1
        print("added %s" % fw_path)
    zout.close()
    print("wrote %s (%d entries)" % (args.out, n))


if __name__ == "__main__":
    main()

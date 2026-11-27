#!/usr/bin/env python3
"""yunluo GKI image packer — pure python, no external tools.

Subcommands:
  boot        pack a boot.img (header v4): kernel Image.gz + optional ramdisk
  vendorboot  surgically replace the vendor_ramdisk inside a stock
              vendor_boot.img, keeping the stock DTB section and table
  inspect     print header info of an existing image

Formats reverse-engineered from yunluo/xaga stock images (identical layout):
  boot:        ANDROID! v4, page 4096, empty cmdline, os_version field copied
               from stock (0x1800017b = 12.0.0 @ 2023-11)
  vendor_boot: VNDRBOOT v4, header_size 2128:
               @2076 dtb_loadaddr(0x47c80000) @2096 header_size @2100 dtb_size
               payload pages: [hdr][vendor_ramdisk][pad][dtb(+64B prefix)][tail:
               ramdisk table + bootconfig]
"""
import struct
import sys
import os

PAGE = 4096
BOOT_PART_SIZE = 67108864      # 64MB
VENDOR_BOOT_PART_SIZE = 67108864
OS_VERSION_FIELD = 0x1800017b  # 12.0.0, patch 2023-11 (stock yunluo)


def pad(data, size=PAGE):
    rem = len(data) % size
    return data if rem == 0 else data + b"\x00" * (size - rem)


def align_up(v, size=PAGE):
    return (v + size - 1) // size * size


# ---------------------------------------------------------------- boot v4
def pack_boot(kernel_path, ramdisk_path, out_path,
              cmdline="", part_size=BOOT_PART_SIZE, os_version=None):
    kernel = open(kernel_path, "rb").read()
    ramdisk = open(ramdisk_path, "rb").read() if ramdisk_path else b""

    hdr = bytearray(1584)
    hdr[0:8] = b"ANDROID!"
    struct.pack_into("<IIII", hdr, 8, len(kernel), len(ramdisk),
                     os_version if os_version is not None
                     else OS_VERSION_FIELD, 1584)
    # reserved[16] stay zero
    struct.pack_into("<I", hdr, 40, 4)          # header_version
    hdr[44:44 + 1536] = cmdline.encode()[:1536].ljust(1536, b"\x00")
    # bytes 1580..1584: signature_size = 0 (already zero)

    img = bytearray()
    img += pad(bytes(hdr))          # header page MUST be padded to PAGE
    img += kernel                   # so LK finds gzip at offset PAGE
    img = pad(img)
    img += ramdisk
    img = pad(img)
    img += b"\x00" * (part_size - len(img))
    assert len(img) == part_size
    open(out_path, "wb").write(img)
    print(f"boot.img: kernel={len(kernel)} ramdisk={len(ramdisk)} "
          f"-> {out_path} ({part_size} bytes)")


# ---------------------------------------------------------- vendor_boot v4
def parse_vendor_boot(d):
    ver, ps, ka, ra, vrsz = struct.unpack("<IIIII", d[8:28])
    cmd = d[28:28 + 2048].split(b"\x00")[0].decode(errors="replace")
    dtb_addr, = struct.unpack("<I", d[2076:2080])
    hsz, = struct.unpack("<I", d[2096:2100])
    dsz, = struct.unpack("<I", d[2100:2104])
    return dict(ver=ver, page=ps, kernel_addr=ka, ramdisk_addr=ra,
                vrsz=vrsz, cmdline=cmd, dtb_addr=dtb_addr, hsz=hsz, dsz=dsz)


def find_dtb_offset(d, vrsz):
    """DTB section starts page-aligned right after the vendor_ramdisk."""
    off = align_up(PAGE + vrsz)
    # sanity: FDT magic within first 128 bytes of the section
    if d[off:off + 4] == b"\xd0\x0d\xfe\xed":
        return off
    for probe in range(off, off + 4096, 4):
        if d[probe:probe + 4] == b"\xd0\x0d\xfe\xed":
            return probe - (probe - off)  # section base is page aligned
    return off


def pack_vendorboot(template_path, new_ramdisk_path, out_path,
                    part_size=VENDOR_BOOT_PART_SIZE):
    tpl = open(template_path, "rb").read()
    info = parse_vendor_boot(tpl)
    print("template:", {k: (hex(v) if isinstance(v, int) and k != 'vrsz'
                            and k != 'dsz' else v)
                        for k, v in info.items()})

    old_vrsz = info["vrsz"]
    new_rd = pad(open(new_ramdisk_path, "rb").read())

    dtb_off = find_dtb_offset(tpl, old_vrsz)
    dsz = info["dsz"]
    dtb_blob = tpl[dtb_off:dtb_off + dsz]
    tail_off = align_up(dtb_off + dsz)
    # tail = ramdisk table (+bootconfig): copy everything up to the last
    # non-zero byte region, capped at one page after alignment
    end = len(tpl)
    while end > tail_off and tpl[end - 1:end] == b"\x00":
        end -= 1
    tail = tpl[tail_off:min(end + PAGE, len(tpl))]

    # locate & patch the ramdisk table entry size (old_vrsz LE32 in tail)
    needle = struct.pack("<I", old_vrsz)
    patched_tail = bytearray(tail)
    pos, fixes = 0, 0
    while True:
        i = patched_tail.find(needle, pos)
        if i < 0:
            break
        struct.pack_into("<I", patched_tail, i, len(new_rd))
        fixes += 1
        pos = i + 4
    print(f"table entry size fields patched: {fixes}")

    hdr = bytearray(tpl[:PAGE])
    struct.pack_into("<I", hdr, 24, len(new_rd))     # vendor_ramdisk_size

    img = bytearray()
    img += hdr
    img += new_rd
    img = pad(img)
    img += dtb_blob
    img = pad(img)
    img += patched_tail
    img = pad(img)
    img += b"\x00" * (part_size - len(img))
    assert len(img) == part_size
    open(out_path, "wb").write(img)
    print(f"vendor_boot.img: ramdisk {old_vrsz} -> {len(new_rd)}, "
          f"dtb kept ({dsz} B) -> {out_path}")


# ------------------------------------------------------------------ misc
def inspect(path):
    d = open(path, "rb").read(8192)
    if d[:8] == b"ANDROID!":
        ksz, rsz, osv, hsz = struct.unpack("<IIII", d[8:24])
        ver, = struct.unpack("<I", d[40:44])
        cmd = d[44:1580].split(b"\x00")[0].decode(errors="replace")
        print(f"{path}: boot v{ver} kernel={ksz} ramdisk={rsz} "
              f"os_version=0x{osv:08x} header_size={hsz} cmdline={cmd!r}")
    elif d[:8] == b"VNDRBOOT":
        info = parse_vendor_boot(open(path, "rb").read())
        print(f"{path}: vendor_boot v{info['ver']} page={info['page']} "
              f"kernel_addr={hex(info['kernel_addr'])} "
              f"ramdisk={info['vrsz']} dtb_size={info['dsz']} "
              f"cmdline={info['cmdline']!r}")
    else:
        print(f"{path}: unknown format")


def main():
    ap = sys.argv[1] if len(sys.argv) > 1 else ""
    if ap == "boot":
        osv = None
        args = sys.argv[2:]
        if "--os-version" in args:
            i = args.index("--os-version")
            osv = int(args[i + 1], 0)
            args = args[:i] + args[i + 2:]
        pack_boot(args[0], args[1] if args[1] != "-" else None,
                  args[2], os_version=osv)
    elif ap == "vendorboot":
        pack_vendorboot(sys.argv[2], sys.argv[3], sys.argv[4])
    elif ap == "inspect":
        for p in sys.argv[2:]:
            inspect(p)
    else:
        print(__doc__)


if __name__ == "__main__":
    main()

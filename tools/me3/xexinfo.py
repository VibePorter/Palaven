"""Print XEX2 header facts: execution info, base/entry, import libraries with XDK versions."""
import struct, sys

def ver(v):
    return f"{v >> 28}.{(v >> 24) & 0xF}.{(v >> 8) & 0xFFFF}.{v & 0xFF}"

def main(path):
    d = open(path, 'rb').read(0x10000)
    magic, flags, pe_off, _, sec_off, n = struct.unpack('>4sIIIII', d[:24])
    print(path, magic, f"flags={flags:#x} pe_off={pe_off:#x} headers={n}")
    for i in range(n):
        key, val = struct.unpack('>II', d[24 + i * 8:32 + i * 8])
        if key == 0x00040006:
            media, version, base, tid, plat, etype, disc, ndisc = struct.unpack('>IIIIBBBB', d[val:val + 20])
            print(f"  exec: media={media:08X} version={ver(version)} base={ver(base)} title={tid:08X} disc {disc}/{ndisc}")
        elif key == 0x00010201:
            print(f"  image base {val:#x}")
        elif key == 0x00010100:
            print(f"  entry {val:#x}")
        elif key == 0x00020200:
            print(f"  default stack {val:#x}")
        elif key == 0x000103FF:
            size, strsz, count = struct.unpack('>III', d[val:val + 12])
            strs = d[val + 12:val + 12 + strsz].split(b'\0')
            names = [s.decode() for s in strs if s]
            p = val + 12 + strsz
            for _ in range(count):
                lsize, = struct.unpack('>I', d[p:p + 4])
                lid, v, vmin, ni, cnt = struct.unpack('>IIIHH', d[p + 24:p + 40])
                print(f"  import {names[ni]:<12} v{ver(v)} (min {ver(vmin)}) {cnt} records")
                p += lsize
        elif key == 0x000183FF:
            print(f"  original name {d[val + 4:val + 4 + struct.unpack('>I', d[val:val+4])[0] - 4].rstrip(b'\0').decode(errors='replace')}")
        else:
            print(f"  header {key:08X} = {val:#x}")

for p in sys.argv[1:]:
    main(p)

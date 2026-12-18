"""Unpack game 1 RomFS hash-named containers. usage: python unpack1.py <romfs dir> <out dir>
Header (0x28 bytes): u32 ver=5, u32 id, u32 count, u32 ?, u32 type, u32 payload size,
u32 header len (0x28), u32 ?, u32 -1, u32 decompressed size. Payload: zip, LZ10/LZ11 or raw."""
import sys, os, struct, zlib, io, zipfile

def lz_decode(d):
    kind = d[0]; size = d[1] | d[2] << 8 | d[3] << 16; p = 4
    out = bytearray()
    if kind == 0x10:
        while len(out) < size:
            fl = d[p]; p += 1
            for i in range(8):
                if len(out) >= size: break
                if fl & (0x80 >> i):
                    a = d[p] << 8 | d[p+1]; p += 2
                    n = (a >> 12) + 3; disp = (a & 0xFFF) + 1
                    for _ in range(n): out.append(out[-disp])
                else:
                    out.append(d[p]); p += 1
    elif kind == 0x11:
        while len(out) < size:
            fl = d[p]; p += 1
            for i in range(8):
                if len(out) >= size: break
                if fl & (0x80 >> i):
                    b = d[p]; t = b >> 4
                    if t == 0: n = ((b & 15) << 4 | d[p+1] >> 4) + 17; disp = ((d[p+1] & 15) << 8 | d[p+2]) + 1; p += 3
                    elif t == 1: n = ((b & 15) << 12 | d[p+1] << 4 | d[p+2] >> 4) + 273; disp = ((d[p+2] & 15) << 8 | d[p+3]) + 1; p += 4
                    else: n = t + 1; disp = ((b & 15) << 8 | d[p+1]) + 1; p += 2
                    for _ in range(n): out.append(out[-disp])
                else:
                    out.append(d[p]); p += 1
    return bytes(out[:size])

def unpack(b):
    ver, ident, count = struct.unpack('<III', b[:12])
    assert ver == 5
    pay = b[0x28:]
    if pay[:4] == b'PK\x03\x04':
        z = zipfile.ZipFile(io.BytesIO(pay)); return [(n, z.read(n)) for n in z.namelist()], 'zip'
    if len(pay) > 8 and pay[4] in (0x10, 0x11):
        try: return [('data', lz_decode(pay[4:]))], 'lz%x' % pay[4]
        except Exception as e: pass
    return [('raw', pay)], 'raw'

if __name__ == '__main__':
    src, dst = sys.argv[1:3]
    for n in sorted(os.listdir(src)):
        p = os.path.join(src, n)
        if not os.path.isfile(p) or len(n) != 8: continue
        parts, kind = unpack(open(p, 'rb').read())
        for pn, data in parts:
            o = os.path.join(dst, n, pn); os.makedirs(os.path.dirname(o), exist_ok=True)
            open(o, 'wb').write(data)
        print(n, kind, [(pn, len(d), d[:4]) for pn, d in parts][:3])

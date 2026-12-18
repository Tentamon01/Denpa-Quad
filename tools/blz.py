"""Decompress 3DS .code (backward LZ / 'BLZ'). usage: python blz.py in out"""
import struct, sys

def blz(d):
    d = bytearray(d)
    hdr_len = d[-5]
    enc_len, = struct.unpack('<I', d[-8:-4] + b'\0') if False else (int.from_bytes(d[-8:-5], 'little'),)
    inc, = struct.unpack('<I', d[-4:])
    if inc == 0:
        return bytes(d)
    dec_len = len(d) + inc
    out = bytearray(d) + bytearray(inc)
    src = len(d) - hdr_len          # read pointer (backwards)
    dst = dec_len
    stop = len(d) - enc_len
    while src > stop:
        src -= 1
        flags = out[src]
        for _ in range(8):
            if src <= stop: break
            if flags & 0x80:
                src -= 2
                v = out[src] | (out[src+1] << 8)
                ln = (v >> 12) + 3
                disp = (v & 0xFFF) + 3
                for _ in range(ln):
                    dst -= 1
                    out[dst] = out[dst + disp]
            else:
                src -= 1; dst -= 1
                out[dst] = out[src]
            flags = (flags << 1) & 0xFF
    return bytes(out)

if __name__ == '__main__':
    r = blz(open(sys.argv[1], 'rb').read())
    open(sys.argv[2], 'wb').write(r)
    print(len(r), hex(len(r)))

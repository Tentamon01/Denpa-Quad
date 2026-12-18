"""List/extract RomFS of a decrypted CXI or NCSD image. usage: python romfs.py <cxi|3ds> [outdir]"""
import struct, sys, os

def main(path, out=None):
    f = open(path, 'rb')
    h = f.read(0x200)
    ncch_base = 0
    if h[0x100:0x104] == b'NCSD':
        size = os.path.getsize(path)
        choices = []
        for i in range(8):
            part_off, part_size = struct.unpack_from('<II', h, 0x120 + i * 8)
            part_off *= 0x200; part_size *= 0x200
            if not part_off or part_size < 0x200 or part_off + part_size > size: continue
            f.seek(part_off); ph = f.read(0x200)
            if ph[0x100:0x104] == b'NCCH':
                product = ph[0x150:0x160].rstrip(b'\0').decode(errors='replace')
                choices.append((product, part_off, ph))
        selected = next((x for x in choices if x[0] == 'CTR-N-JF7J'), choices[0] if choices else None)
        if not selected: raise ValueError('no valid NCCH partition found')
        _, ncch_base, h = selected
    elif h[0x100:0x104] != b'NCCH':
        raise ValueError('not a decrypted NCCH/CXI or NCSD/3DS image')
    roff, = struct.unpack('<I', h[0x1B0:0x1B4]); roff = ncch_base + roff * 0x200
    f.seek(roff); iv = f.read(0x60)
    assert iv[:4] == b'IVFC'
    mh, = struct.unpack('<I', iv[8:12])
    l3off, l3size = struct.unpack('<QQ', iv[0x3C:0x4C])
    base = roff + ((0x60 + mh + 0xFFF) & ~0xFFF)
    f.seek(base); L = f.read(0x28)
    dmo, dms, fmo, fms, fdo = struct.unpack('<IIII', L[0x0C:0x10] + L[0x10:0x14] + L[0x1C:0x20] + L[0x20:0x24]) if False else (
        struct.unpack('<I', L[0x0C:0x10])[0], struct.unpack('<I', L[0x10:0x14])[0],
        struct.unpack('<I', L[0x1C:0x20])[0], struct.unpack('<I', L[0x20:0x24])[0],
        struct.unpack('<I', L[0x24:0x28])[0])
    f.seek(base + dmo); dm = f.read(dms)
    f.seek(base + fmo); fm = f.read(fms)
    files = []
    def name(buf, o, n): return buf[o:o+n].decode('utf-16le')
    def walk(doff, prefix):
        parent, sib, cdir, cfile, nh, nl = struct.unpack_from('<6I', dm, doff)
        d = prefix
        if doff: d = prefix + name(dm, doff + 24, nl) + '/'
        fo = cfile
        while fo != 0xFFFFFFFF:
            p, s, off, size, nh2, nl2 = struct.unpack_from('<IIQQII', fm, fo)
            files.append((d + name(fm, fo + 32, nl2), off, size)); fo = s
        c = cdir
        while c != 0xFFFFFFFF:
            walk(c, d); c = struct.unpack_from('<I', dm, c + 4)[0]
    walk(0, '')
    tot = sum(s for _, _, s in files)
    print(len(files), 'files', tot, 'bytes')
    for n, o, s in files[:int(os.environ.get('N', 60))]: print(f'  {s:10d} {n}')
    if out:
        for n, o, s in files:
            p = os.path.join(out, n); os.makedirs(os.path.dirname(p), exist_ok=True)
            f.seek(base + fdo + o); open(p, 'wb').write(f.read(s))

if __name__ == '__main__':
    main(*sys.argv[1:3])

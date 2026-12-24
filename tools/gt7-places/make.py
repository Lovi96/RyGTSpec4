"""make.py <1.71 eboot.bin> <1.73 eboot.bin> <table.tsv ...>: writes renderer/ryty_gpu/ryty_vr_places.inc (FEAT-GT7-820).
A table's line: 1.71 address, 1.73 address, bytes compared or moved there (0: a variable), state, feature, note (tabs between).
Only "proven" lines are taken: both programs' code was compared, the bytes this renderer writes there fit 1.73 too.
The bytes are read from the 1.73 program itself. The programs are the player's own dumps; nothing of them but these few bytes is kept."""
import struct, sys, os
def image(path):
    d = open(path, 'rb').read(); e = d.find(b'\x7fELF')
    ph, n = struct.unpack_from('<Q', d, e + 32)[0], struct.unpack_from('<H', d, e + 56)[0]
    heads = [struct.unpack_from('<IIQQQQQQ', d, e + ph + i * 56) for i in range(n)]
    parts = [struct.unpack_from('<QQQQ', d, 32 + i * 32) for i in range(struct.unpack_from('<H', d, 24)[0])] if e else []
    out = []
    for flags, off, size, _ in parts:
        if flags & 0x800 and heads[flags >> 20 & 0xfff][0] in (1, 0x61000010): out.append((heads[flags >> 20 & 0xfff][3], off, size))
    if not e: out = [(h[3], h[2], h[5]) for h in heads if h[0] in (1, 0x61000010)]
    def read(at, count):
        for start, off, size in out:
            if start <= at and at + count <= start + size: return d[off + at - start:off + at - start + count]
        return None
    return read
def main():
    old, new = image(sys.argv[1]), image(sys.argv[2]); places = {}; left = 0
    for name in sys.argv[3:]:
        for number, line in enumerate(open(name, encoding='utf8'), 1):
            f = line.rstrip('\n').split('\t')
            if len(f) < 5 or not f[0].startswith('0x'): continue
            if f[3].strip() != 'proven': left += 1; continue
            a, b, count = int(f[0], 16), int(f[1], 16), int(f[2]); was = places.get(a)
            if was and was[0] != b: sys.exit(f'{name}:{number}: {a:#x} is {was[0]:#x} elsewhere')
            if count and (old(a, count) is None or new(b, count) is None): sys.exit(f'{name}:{number}: {count} bytes at {a:#x} / {b:#x} are not in the programs')
            places[a] = (b, max(count, was[1] if was else 0), f[4])
    data, lines = bytearray(), []
    for a, (b, count, feature) in sorted(places.items()):
        bytes_ = new(b, count) if count else b''; first = data.find(bytes_) if count else 0
        if count and first < 0: first = len(data); data += bytes_
        lines.append(f'    {{{a:#x}, {b:#x}, {count}, {first}}}, // {feature}')
    here = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'renderer', 'ryty_gpu', 'ryty_vr_places.inc')
    with open(here, 'w', encoding='utf8', newline='\n') as o:
        o.write('// Made by tools/gt7-places/make.py: do not edit.\nconstexpr Place kPlaces[] = {\n' + '\n'.join(lines) + '\n};\nconstexpr u8 kBytes[] = {\n')
        for i in range(0, len(data), 20): o.write('    ' + ' '.join(f'{x:#04x},' for x in data[i:i + 20]) + '\n')
        o.write('};\n')
    print(len(places), 'places,', len(data), 'bytes,', left, 'lines not proven')
main()

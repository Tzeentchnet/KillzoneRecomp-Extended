"""Decode PSOUND_R.IRX's SPU2 RAM allocation table from an IOP RAM image (KZ_DUMP_RAM writes <file>.iop).

Usage: python tools/scripts/psound_spu_alloc.py <ram.bin.iop> [--base 0x6b200] [--list]

PSOUND's best-fit allocator (IRX text 0x85B0 alloc, 0x8788 free) keeps 1000 16-byte entries at module offset
0x11FB0: {addr, size, requested, in_use}. "gPS2LoadSampleFromEE: Error: Out of SPU memory!" is printed when no free
block is at least the 64-byte-rounded request. The module base is in stderr as "loaded IRX id=10 ... base=0x...".
"""
import argparse
import struct

TABLE_OFFSET = 0x11FB0
ENTRIES = 1000


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('image')
    ap.add_argument('--base', type=lambda s: int(s, 0), default=0x6B200)
    ap.add_argument('--list', action='store_true', help='print every block in address order')
    args = ap.parse_args()

    data = open(args.image, 'rb').read()
    table = args.base + TABLE_OFFSET
    blocks, empty = [], 0
    for i in range(ENTRIES):
        addr, size, req, used = struct.unpack_from('<IIII', data, table + i * 16)
        if not used and addr == 0:
            empty += 1
            continue
        blocks.append((addr, size, req, used, i))
    blocks.sort()

    used = [b for b in blocks if b[3]]
    free = [b for b in blocks if not b[3]]
    total = sum(b[1] for b in blocks)
    print(f'table @ IOP {table:#x}: {len(used)} used, {len(free)} free, {empty} empty slots')
    print(f'  managed {total:#x} bytes ({total / 1024:.0f} KiB) from {blocks[0][0]:#x} to '
          f'{blocks[-1][0] + blocks[-1][1]:#x}' if blocks else '  table is empty (wrong --base?)')
    print(f'  used  {sum(b[1] for b in used) / 1024:8.1f} KiB in {len(used)} blocks')
    print(f'  free  {sum(b[1] for b in free) / 1024:8.1f} KiB in {len(free)} blocks, largest '
          f'{max((b[1] for b in free), default=0) / 1024:.1f} KiB')
    gaps = [(a[0] + a[1], b[0]) for a, b in zip(blocks, blocks[1:]) if a[0] + a[1] != b[0]]
    overlaps = [(a, b) for a, b in zip(blocks, blocks[1:]) if a[0] + a[1] > b[0]]
    print(f'  unmanaged gaps {len(gaps)}, overlaps {len(overlaps)}')
    for a, b in overlaps[:10]:
        print(f'    OVERLAP {a[0]:#x}+{a[1]:#x} (slot {a[4]}) with {b[0]:#x} (slot {b[4]})')
    sizes = {}
    for b in used:
        sizes[b[2]] = sizes.get(b[2], 0) + 1
    dup = sorted(((n, s) for s, n in sizes.items() if n > 1), reverse=True)[:10]
    if dup:
        print('  most repeated used request sizes (count x bytes): ' + ', '.join(f'{n}x{s:#x}' for n, s in dup))
    if args.list:
        for addr, size, req, u, i in blocks:
            print(f'    {addr:#08x} size={size:#07x} req={req:#07x} {"USED" if u else "free"} slot={i}')


if __name__ == '__main__':
    main()

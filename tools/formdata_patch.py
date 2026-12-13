"""Read, verify and patch Recettear's bmp/chr/formdata.bin.

The retail file is a per-character table of big-endian u32 block offsets (68
slots, 0xCDCDCDCD terminator) followed by interleaved per-slot arrays:

    V = table[slot]
    V + 2*F + 0x400   fragment count for frame F   (u16 BE)
    V + 2*F + 0x600   first fragment index for F    (u16 BE, prefix sum)
    V + 2*i + 0x800   part id of fragment i         (u16 BE)

A part id is a destination cell in the frame's cell grid:
    col = part % (cellW / 32)   row = part / (cellW / 32)

Blocks interleave: a slot's arrays can run past the next slot's block offset,
so `next offset` is NOT an end bound.  Used regions of different slots do not
overlap, but slot 0's fragment array ends exactly where slot 1's count array
begins -- so growing a slot's arrays means relocating that slot's block to the
end of the file and repointing its table entry.

The end of a slot's real frames is found by the prefix-sum invariant:
start[F] must equal the total fragments of frames 0..F-1.  Past the real data
the interleaved arrays read as garbage and the invariant breaks.

Usage:
    python tools/formdata_patch.py --info extracted/bmp/chr/formdata.bin
    python tools/formdata_patch.py --roundtrip extracted/bmp/chr/formdata.bin
"""
import argparse
import struct
import sys

SLOTS = 68
TERM = 0xCDCDCDCD
MAX_FRAMES = 0x100          # counts array is 0x200 bytes of u16


def read_table(data):
    return list(struct.unpack_from('>%dI' % SLOTS, data, 0))


def parse_slot(data, V):
    """Return {frame: [part ids]} for one slot, using the prefix-sum invariant."""
    frames = {}
    prefix = 0
    for F in range(MAX_FRAMES):
        cnt = struct.unpack_from('>H', data, V + 0x400 + 2 * F)[0]
        start = struct.unpack_from('>H', data, V + 0x600 + 2 * F)[0]
        if start != prefix:
            break
        if cnt > 0x1000:
            break
        parts = [struct.unpack_from('>H', data, V + 0x800 + 2 * i)[0]
                 for i in range(start, start + cnt)]
        frames[F] = parts
        prefix += cnt
    return frames


def emit_slot(frames):
    """Serialise one slot's frames back to the three arrays."""
    counts = bytearray(0x200)
    starts = bytearray(0x200)
    parts = bytearray()
    prefix = 0
    for F in sorted(frames):
        if F >= MAX_FRAMES:
            raise ValueError('frame %d does not fit the counts array' % F)
        plist = frames[F]
        struct.pack_into('>H', counts, 2 * F, len(plist))
        struct.pack_into('>H', starts, 2 * F, prefix)
        for p in plist:
            parts += struct.pack('>H', p)
        prefix += len(plist)
    return bytes(counts), bytes(starts), bytes(parts)


def main(argv):
    ap = argparse.ArgumentParser()
    ap.add_argument('--info', metavar='FORMDATA')
    ap.add_argument('--roundtrip', metavar='FORMDATA')
    args = ap.parse_args(argv)

    if args.info:
        data = open(args.info, 'rb').read()
        tab = read_table(data)
        print('size', len(data), 'slots', sum(1 for v in tab if v != TERM))
        for slot, V in enumerate(tab):
            if V == TERM:
                break
            frames = parse_slot(data, V)
            maxf = max(frames) if frames else -1
            total = sum(len(p) for p in frames.values())
            print('slot %2d V=%6d frames=%3d maxF=%3d fragments=%4d' %
                  (slot, V, len(frames), maxf, total))
        return 0

    if args.roundtrip:
        data = bytearray(open(args.roundtrip, 'rb').read())
        tab = read_table(data)
        ok = True
        for slot, V in enumerate(tab):
            if V == TERM:
                break
            frames = parse_slot(data, V)
            counts, starts, parts = emit_slot(frames)
            if counts != bytes(data[V + 0x400:V + 0x400 + 0x200]) or \
                    starts != bytes(data[V + 0x600:V + 0x600 + 0x200]) or \
                    parts != bytes(data[V + 0x800:V + 0x800 + len(parts)]):
                print('slot %2d: re-emit differs (frames=%d)' % (slot, len(frames)))
                ok = False
        print('roundtrip', 'OK' if ok else 'DIFFERS')
        return 0 if ok else 1

    ap.print_help()
    return 1


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))

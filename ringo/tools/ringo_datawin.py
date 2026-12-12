#!/usr/bin/env python3
"""Reduced data.win for the PSP: TXTR entries point at a 1x1 PNG, AUDO sounds are empty. Nothing else changes."""
import struct, sys
from pathlib import Path
from reducir_datawin import tiny_png, align
from gm_pages import chunks_of

src, out = Path(sys.argv[1]), Path(sys.argv[2])
d = src.read_bytes()
chunks, order = chunks_of(d)
assert order[-2:] == ['TXTR', 'AUDO'], order
txtr_start = chunks['TXTR'][0] - 8
head = bytearray(d[:txtr_start])

o = chunks['TXTR'][0]
n_tex = struct.unpack_from('<I', d, o)[0]
ptrs = struct.unpack_from(f'<{n_tex}I', d, o + 4)
stride = ptrs[1] - ptrs[0]
assert stride == 28, stride
png = tiny_png()
txtr_off = txtr_start + 8
txtr = bytearray(struct.pack('<I', n_tex))
entries_at = txtr_off + 4 + 4 * n_tex
blob_at = align(entries_at + stride * n_tex, 128)
txtr += struct.pack(f'<{n_tex}I', *(entries_at + stride * i for i in range(n_tex)))
for i, ptr in enumerate(ptrs):
    f = list(struct.unpack_from('<7I', d, ptr))
    f[2] = len(png)                                   # textureBlockSize
    f[6] = blob_at + i * align(len(png), 128)         # data pointer
    txtr += struct.pack('<7I', *f)
txtr += bytes(blob_at - (txtr_off + len(txtr)))
for _ in range(n_tex):
    txtr += png + bytes(align(len(png), 128) - len(png))

o = chunks['AUDO'][0]
n_audio = struct.unpack_from('<I', d, o)[0]
audo_off = txtr_start + 8 + len(txtr) + 8
empty_at = audo_off + 4 + 4 * n_audio
audo = struct.pack('<I', n_audio) + struct.pack(f'<{n_audio}I', *([empty_at] * n_audio)) + struct.pack('<I', 0)

res = head + b'TXTR' + struct.pack('<I', len(txtr)) + txtr + b'AUDO' + struct.pack('<I', len(audo)) + audo
struct.pack_into('<I', res, 4, len(res) - 8)
out.write_bytes(res)
print(f'data.win: {len(d) / 2**20:.2f} MB -> {len(res) / 2**20:.2f} MB')

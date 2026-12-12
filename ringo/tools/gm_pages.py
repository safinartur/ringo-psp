"""Reads the texture pages (PNG / QOI / BZ2+QOI) and TPAG items of a GameMaker 2022.9 data.win."""
import bz2, ctypes, io, struct
from pathlib import Path
import numpy as np
from PIL import Image

_lib = ctypes.CDLL(str(Path(__file__).with_name('libgmqoi.so')))
_lib.gmqoi_decode.restype = ctypes.c_long
_lib.gmqoi_decode.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t]


def chunks_of(d):
    chunks, order, p = {}, [], 8
    while p < len(d):
        name = d[p:p + 4].decode('ascii')
        size = struct.unpack_from('<I', d, p + 4)[0]
        chunks[name] = (p + 8, size)
        order.append(name)
        p += 8 + size
    return chunks, order


def decode_qoi(buf):
    w, h = struct.unpack_from('<HH', buf, 4)
    out = np.zeros((h, w, 4), np.uint8)
    n = _lib.gmqoi_decode(buf, len(buf), out.ctypes.data, w * h)
    if n != w * h:
        raise SystemExit(f'QOI: decoded {n} of {w * h} pixels')
    return out


def decode_blob(d, dp, size):
    magic = d[dp:dp + 4]
    if magic == b'\x89PNG':
        return np.array(Image.open(io.BytesIO(d[dp:dp + size])).convert('RGBA'))
    if magic == b'fioq':
        return decode_qoi(d[dp:dp + size])
    if magic == b'2zoq':
        return decode_qoi(bz2.BZ2Decompressor().decompress(d[dp + 12:dp + size]))   # 2022.5+: 12-byte header
    raise SystemExit(f'Unknown texture format {magic!r}')


def read_data_win(path):
    d = Path(path).read_bytes()
    chunks, _ = chunks_of(d)
    o, size = chunks['TXTR']
    end = o + size
    n = struct.unpack_from('<I', d, o)[0]
    ptrs = struct.unpack_from(f'<{n}I', d, o + 4)
    blob_ptrs = [struct.unpack_from('<7I', d, p)[6] for p in ptrs]   # 2022.9: 7 fields, data pointer last
    pages = []
    for i, dp in enumerate(blob_ptrs):
        nxt = blob_ptrs[i + 1] if i + 1 < n else end
        a = decode_blob(d, dp, nxt - dp)
        a[a[..., 3] == 0] = 0
        pages.append(a)
    o = chunks['TPAG'][0]
    tpag_ptrs = struct.unpack_from(f'<{struct.unpack_from("<I", d, o)[0]}I', d, o + 4)
    items = [struct.unpack_from('<11H', d, q) for q in tpag_ptrs]
    return pages, items

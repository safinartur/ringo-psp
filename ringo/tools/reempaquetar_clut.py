#!/usr/bin/env python3
"""Reempaqueta las texturas de un data.win en páginas CLUT de hasta 512x512 listas para la PSP.

Cada elemento de TPAG (sprite, fondo, glifo...) se recorta de su página original y se vuelve a empaquetar.
Lo que tenga píxeles en una página original y no pertenezca a ningún elemento de TPAG (por ejemplo, lo que
añade una traducción hecha con WinPack/TranslaTale, cuyos elementos no están en la lista de TPAG) también se
guarda, en bloques de 128x128. Así el runner puede dibujar cualquier rectángulo de una página original.
Los elementos de una misma página original van juntos (GameMaker agrupa por grupo de texturas, así que
conserva qué cosas se usan a la vez). Dentro de cada grupo:
  - elementos con <=16 colores  -> páginas CLUT4 (la unión de colores de la página cabe en 16)
  - elementos con <=256 colores -> páginas CLUT8 (la unión cabe en 256)
  - elementos con >256 colores  -> páginas CLUT8 cuantizadas (con pérdida; solo ilustraciones)
Los elementos de más de 512 px se parten en trozos. Los elementos idénticos se guardan una sola vez.
Los datos van swizzleados y alineados a 16 bytes, como los espera el GE de la PSP.

El formato del archivo (versión 3, páginas comprimidas con LZ4) está descrito en utpt.py.

Uso: python -I reempaquetar_clut.py "../Undertale/data.win" "../psp"
"""
import argparse
import hashlib
import io
import json
import struct
from pathlib import Path

import numpy as np
from PIL import Image

import utpt

TILE = 512   # tamaño máximo de textura en la PSP
PAD = 1      # separación entre elementos para que no se mezclen al filtrar
VISIBLE = 8


# --- Lectura del data.win ------------------------------------------------------------------------

def read_data_win(path):
    d = Path(path).read_bytes()
    if d[:4] != b'FORM':
        raise SystemExit('No es un data.win de GameMaker')
    chunks, p = {}, 8
    while p < len(d):
        name = d[p:p + 4].decode('ascii')
        size = struct.unpack_from('<I', d, p + 4)[0]
        chunks[name] = p + 8
        p += 8 + size

    o = chunks['TXTR']
    pages = []
    for ptr in struct.unpack_from(f'<{struct.unpack_from("<I", d, o)[0]}I', d, o + 4):
        # Según la versión, la entrada es [scaled, data] o [scaled, generatedMips, data]
        vals = struct.unpack_from('<III', d, ptr)
        dp = vals[1] if d[vals[1]:vals[1] + 4] == b'\x89PNG' else vals[2]
        a = np.array(Image.open(io.BytesIO(d[dp:])).convert('RGBA'))
        a[a[..., 3] == 0] = 0
        pages.append(a)

    o = chunks['TPAG']
    tpag_ptrs = struct.unpack_from(f'<{struct.unpack_from("<I", d, o)[0]}I', d, o + 4)
    items = [struct.unpack_from('<11H', d, q) for q in tpag_ptrs]

    # WinPack (TranslaTale) guarda elementos de TPAG fuera de la lista de TPAG; sprites, fondos y fuentes apuntan
    # a ellos directamente. Butterscotch los añade al final en este mismo orden, con la página corregida en -1.
    known = set(tpag_ptrs)
    refs = []
    o = chunks['SPRT']
    for ptr in struct.unpack_from(f'<{struct.unpack_from("<I", d, o)[0]}I', d, o + 4):
        count = struct.unpack_from('<i', d, ptr + 56)[0]   # tras nombre + 13 campos de 32 bits (GMS 1)
        if count > 0:
            refs += struct.unpack_from(f'<{count}I', d, ptr + 60)
    o = chunks['BGND']
    refs += [struct.unpack_from('<I', d, ptr + 16)[0]
             for ptr in struct.unpack_from(f'<{struct.unpack_from("<I", d, o)[0]}I', d, o + 4)]
    o = chunks['FONT']
    refs += [struct.unpack_from('<I', d, ptr + 28)[0]
             for ptr in struct.unpack_from(f'<{struct.unpack_from("<I", d, o)[0]}I', d, o + 4)]
    for ref in refs:
        if ref not in known and 0 < ref < len(d):
            item = list(struct.unpack_from('<11H', d, ref))
            item[10] -= 1
            items.append(tuple(item))
    return pages, items


# --- Empaquetado -----------------------------------------------------------------------------------

class Skyline:
    """Empaquetador skyline bottom-left."""

    def __init__(self, w, h):
        self.w, self.h = w, h
        self.segs = [[0, 0, w]]   # x, y, ancho

    def find(self, w, h):
        best = None
        for i, (x, _, _) in enumerate(self.segs):
            if x + w > self.w:
                break
            y, j, left = 0, i, w
            while left > 0:
                y = max(y, self.segs[j][1])
                left -= self.segs[j][2]
                j += 1
            if y + h <= self.h and (best is None or (y + h, x) < best[:2]):
                best = (y + h, x, y)
        return None if best is None else (best[1], best[2])

    def place(self, x, y, w, h):
        new, end = [[x, y + h, w]], x + w
        for sx, sy, sw in self.segs:
            if sx < x:
                new.append([sx, sy, min(sw, x - sx)])
            if sx + sw > end:
                s = max(sx, end)
                new.append([s, sy, sx + sw - s])
        merged = []
        for s in sorted(new):
            if merged and merged[-1][1] == s[1]:
                merged[-1][2] += s[2]
            else:
                merged.append(s)
        self.segs = merged


class Piece:
    def __init__(self, img):
        self.img = img
        self.h, self.w = img.shape[:2]
        self.colors = set(np.unique(np.ascontiguousarray(img).view(np.uint32)).tolist()) | {0}
        self.bin = self.x = self.y = None


class Bin:
    def __init__(self, group, kind):
        self.group, self.kind = group, kind   # kind: 4, 8 o 'q' (CLUT8 cuantizada)
        self.sky = Skyline(TILE + PAD, TILE + PAD)
        self.colors = {0}
        self.pieces = []


def pack(pieces, group, kind, bins):
    limit = {4: 16, 8: 256, 'q': None}[kind]
    mine = [b for b in bins if b.group == group and b.kind == kind]
    for pc in sorted(pieces, key=lambda p: (-p.h, -p.w)):
        for b in mine:
            if limit and len(b.colors) + len(pc.colors - b.colors) > limit:
                continue
            pos = b.sky.find(pc.w + PAD, pc.h + PAD)
            if pos:
                break
        else:
            b = Bin(group, kind)
            mine.append(b)
            bins.append(b)
            pos = b.sky.find(pc.w + PAD, pc.h + PAD)
        b.sky.place(pos[0], pos[1], pc.w + PAD, pc.h + PAD)
        b.colors |= pc.colors
        b.pieces.append(pc)
        pc.bin, pc.x, pc.y = b, pos[0], pos[1]


def round_up(n, m):
    return (n + m - 1) // m * m


def build_page(b):
    """Devuelve (ancho, alto, bpp, paleta RGBA bytes, índices 2D uint8).

    El ancho es el del búfer (múltiplo de 16 bytes) y el alto, múltiplo de 8, por el swizzle. No hace falta
    guardar hasta la potencia de 2: el GE nunca lee fuera de las coordenadas de los trozos.
    """
    uw = max(p.x + p.w for p in b.pieces)
    uh = max(p.y + p.h for p in b.pieces)
    bpp = 4 if b.kind == 4 else 8
    w, h = round_up(uw, 32 if bpp == 4 else 16), round_up(uh, 8)
    img = np.zeros((h, w, 4), np.uint8)
    for p in b.pieces:
        img[p.y:p.y + p.h, p.x:p.x + p.w] = p.img
    flat = np.ascontiguousarray(img).view(np.uint32)[..., 0]
    if b.kind == 'q':
        q = Image.fromarray(img, 'RGBA').quantize(255, method=Image.Quantize.FASTOCTREE, dither=Image.Dither.NONE)
        idx = np.array(q, np.uint8) + 1           # el índice 0 queda reservado para transparente
        idx[img[..., 3] == 0] = 0
        pal = np.zeros((256, 4), np.uint8)
        qp = np.frombuffer(bytes(q.getpalette('RGBA')), np.uint8).reshape(-1, 4)[:255]
        pal[1:1 + len(qp)] = qp
    else:
        colors = np.array(sorted(b.colors), np.uint32)   # 0 (transparente) es el menor, queda en el índice 0
        idx = np.searchsorted(colors, flat).astype(np.uint8)
        pal = np.zeros((1 << bpp, 4), np.uint8)
        pal[:len(colors)] = colors.view(np.uint8).reshape(-1, 4)
    return w, h, bpp, pal.tobytes(), idx


def to_psp(idx, bpp):
    """Empaqueta (4 bpp: nibble bajo = píxel izquierdo) y swizzlea en bloques de 16 bytes x 8 filas."""
    if bpp == 4:
        idx = idx[:, 0::2] | (idx[:, 1::2] << 4)
    h, wb = idx.shape
    return idx.reshape(h // 8, 8, wb // 16, 16).transpose(0, 2, 1, 3).tobytes()


def from_psp(buf, w, h, bpp, pal):
    wb = w * bpp // 8
    a = np.frombuffer(buf, np.uint8).reshape(h // 8, wb // 16, 8, 16).transpose(0, 2, 1, 3).reshape(h, wb)
    if bpp == 4:
        a = np.stack([a & 15, a >> 4], -1).reshape(h, w)
    return np.frombuffer(pal, np.uint8).reshape(-1, 4)[a]


# --- Programa -------------------------------------------------------------------------------------

def collect_regions(pages, items):
    """Devuelve una lista de (página_original, x, y, imagen) que cubre el contenido visible de todos los elementos."""
    regions, seen = [], set()
    covered = [np.zeros(p.shape[:2], bool) for p in pages]
    for sx, sy, sw, sh, *_, page in items:
        if (page, sx, sy, sw, sh) in seen or sw == 0 or sh == 0:
            continue
        seen.add((page, sx, sy, sw, sh))
        # Se recorre por trozos de <=512; un elemento que se solape con otro ya guardado solo aporta lo que
        # falte, para que no haya regiones solapadas (se dibujarían dos veces)
        for oy in range(0, sh, TILE):
            for ox in range(0, sw, TILE):
                regions += split_visible(pages[page], covered[page], page, sx + ox, sy + oy,
                                         min(TILE, sw - ox), min(TILE, sh - oy))
    return regions


def split_visible(img, covered, page, x, y, w, h):
    """Recorta el rectángulo a su contenido visible aún no cubierto; si se solapa con algo ya cubierto, va fila a fila."""
    vis = (img[y:y + h, x:x + w, 3] > 0) & ~covered[y:y + h, x:x + w]
    ys, xs = np.nonzero(vis)
    if not len(ys):
        return []
    y0, y1, x0, x1 = int(ys.min()), int(ys.max()) + 1, int(xs.min()), int(xs.max()) + 1
    if h > 1 and covered[y + y0:y + y1, x + x0:x + x1].any():
        out = []
        for r in range(y0, y1):
            out += split_visible(img, covered, page, x, y + r, w, 1)
        return out
    if covered[y + y0:y + y1, x + x0:x + x1].any():
        # Fila suelta que se solapa: se guarda cada tramo continuo por separado
        out, cols = [], np.nonzero(vis[0])[0]
        start = prev = int(cols[0])
        for c in list(map(int, cols[1:])) + [None]:
            if c is None or c != prev + 1:
                covered[y, x + start:x + prev + 1] = True
                out.append((page, x + start, y, np.ascontiguousarray(img[y:y + 1, x + start:x + prev + 1])))
                if c is not None:
                    start = c
            if c is not None:
                prev = c
        return out
    covered[y + y0:y + y1, x + x0:x + x1] = True
    return [(page, x + x0, y + y0, np.ascontiguousarray(img[y + y0:y + y1, x + x0:x + x1]))]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('data_win')
    ap.add_argument('salida')
    ap.add_argument('--codec', choices=sorted(utpt.CODECS), default='lz4')
    args = ap.parse_args()
    out = Path(args.salida)
    (out / 'vista_previa').mkdir(parents=True, exist_ok=True)
    for old in (out / 'vista_previa').glob('*.png'):
        old.unlink()

    pages, items = read_data_win(args.data_win)
    regions = collect_regions(pages, items)

    # Deduplicar por contenido dentro de cada página original
    unique, refs = {}, []
    for page, x, y, img in regions:
        key = (page, img.shape, hashlib.sha1(img.tobytes()).digest())
        if key not in unique:
            unique[key] = Piece(img)
        refs.append((page, x, y, unique[key]))

    bins = []
    for group in sorted({k[0] for k in unique}):
        by_kind = {4: [], 8: [], 'q': []}
        for k, pc in unique.items():
            if k[0] == group:
                n = len(pc.colors)
                by_kind[4 if n <= 16 else 8 if n <= 256 else 'q'].append(pc)
        for kind in (8, 4, 'q'):
            if by_kind[kind]:
                pack(by_kind[kind], group, kind, bins)

    # Escribir el archivo
    bin_index = {id(b): i for i, b in enumerate(bins)}
    regions_out = sorted((page, x, y, pc.w, pc.h, bin_index[id(pc.bin)], pc.x, pc.y) for page, x, y, pc in refs)

    out_pages, manifest = [], []
    for i, b in enumerate(bins):
        w, h, bpp, pal, idx = build_page(b)
        out_pages.append(dict(ancho=w, alto=h, bpp=bpp, grupo=b.group, con_perdida=int(b.kind == 'q'), paleta=pal,
                              datos=to_psp(idx, bpp)))
        manifest.append(dict(pagina=i, ancho=w, alto=h, bpp=bpp, grupo=b.group, con_perdida=b.kind == 'q',
                             elementos=len(b.pieces), px_usados=sum(p.w * p.h for p in b.pieces),
                             colores=len(b.colors) if b.kind != 'q' else 256,
                             bytes=len(out_pages[-1]['datos']) + len(pal)))
    stored = utpt.write(out / 'texturas.utpt', out_pages, regions_out, args.codec)
    for m, n in zip(manifest, stored):
        m['bytes_guardados'] = n

    verify(out / 'texturas.utpt', pages, items, out / 'vista_previa', manifest)

    groups = {}
    for m in manifest:
        groups[m['grupo']] = groups.get(m['grupo'], 0) + m['bytes']
    summary = dict(
        tam_archivo=(out / 'texturas.utpt').stat().st_size,
        bytes_sin_comprimir=sum(m['bytes'] for m in manifest),
        bytes_guardados=sum(stored),
        paginas=len(bins),
        clut4=sum(m['bpp'] == 4 for m in manifest),
        clut8=sum(m['bpp'] == 8 and not m['con_perdida'] for m in manifest),
        clut8_con_perdida=sum(m['con_perdida'] for m in manifest),
        elementos_tpag=len(items),
        regiones=len(regions_out),
        trozos_unicos=len(unique),
        bytes_por_grupo=groups,
        pagina_mas_grande=max(m['bytes'] for m in manifest),
    )
    (out / 'manifiesto.json').write_text(json.dumps(dict(resumen=summary, paginas=manifest), indent=1,
                                                    ensure_ascii=False), encoding='utf-8')
    print(json.dumps(summary, indent=1, ensure_ascii=False))


def verify(path, pages, items, preview_dir, manifest):
    """Relee el archivo escrito, reconstruye cada página original con las regiones y compara con la original
    el contenido de todos los elementos (el borde que GameMaker añade alrededor de cada uno no se guarda)."""
    stored_pages, stored_regions = utpt.read(path)
    n_regions = len(stored_regions)
    decoded = []
    for i, sp in enumerate(stored_pages):
        img = from_psp(sp['datos'], sp['ancho'], sp['alto'], sp['bpp'], sp['paleta'])
        decoded.append(img)
        Image.fromarray(img, 'RGBA').save(preview_dir / f'{i:03d}.png')

    rebuilt = [np.zeros_like(p) for p in pages]
    hits = [np.zeros(p.shape[:2], np.uint8) for p in pages]
    lossy_mask = [np.zeros(p.shape[:2], bool) for p in pages]
    for op, ox, oy, w, h, pg, x, y in stored_regions:
        rebuilt[op][oy:oy + h, ox:ox + w] = decoded[pg][y:y + h, x:x + w]
        hits[op][oy:oy + h, ox:ox + w] += 1
        lossy_mask[op][oy:oy + h, ox:ox + w] = manifest[pg]['con_perdida']

    in_items = [np.zeros(p.shape[:2], bool) for p in pages]
    for sx, sy, sw, sh, *_, page in items:
        in_items[page][sy:sy + sh, sx:sx + sw] = True

    overlaps = sum(int((hh > 1).sum()) for hh in hits)
    bad_px = lossy_px = lossy_diff = 0
    for orig, reb, lossy, inside in zip(pages, rebuilt, lossy_mask, in_items):
        visible = ((orig[..., 3] > 0) | (reb[..., 3] > 0)) & inside
        diff = np.abs(orig.astype(int) - reb.astype(int)).max(-1)
        bad_px += int(((diff > 0) & visible & ~lossy).sum())
        lossy_px += int((visible & lossy).sum())
        lossy_diff += int(((diff > VISIBLE) & visible & lossy).sum())
    print(f'Verificación: {n_regions} regiones; píxeles sin pérdida distintos del original: {bad_px} (deberían ser 0); '
          f'píxeles solapados: {overlaps}; en páginas con pérdida: {100 * lossy_diff / max(lossy_px, 1):.2f}% distintos')
    if bad_px or overlaps:
        raise SystemExit('La reconstrucción no coincide con el original')


if __name__ == '__main__':
    main()

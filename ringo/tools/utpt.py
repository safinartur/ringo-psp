#!/usr/bin/env python3
"""Lee y escribe texturas.utpt (versión 3: páginas comprimidas con LZ4).

Formato (little-endian):
  Cabecera (32 bytes): char magic[4]="UTPT", u32 version=3, u32 n_paginas, u32 n_regiones,
                       u32 off_paginas, u32 off_regiones, u32 off_bloques, u32 tam_bloques
                       (los bloques de todas las páginas van seguidos desde off_bloques; así el runner puede
                        leerlos todos de una vez y tenerlos en RAM, o leer uno suelto cuando lo necesita)
  Página  (24 bytes):  u16 ancho, u16 alto, u8 bpp (4|8), u8 grupo, u8 con_perdida, u8 codec (0 = sin comprimir,
                       1 = LZ4 en bloque), u32 off_bloque, u32 tam_bloque, u32 tam_real, u32 off_pixeles
                       (ancho = ancho del búfer, para sceGuTexImage como tbw; alto = filas guardadas.
                        El bloque descomprimido mide tam_real: la paleta y, en off_pixeles, los píxeles
                        swizzleados, tal como los quiere el GE)
  Región  (16 bytes):  u16 pagina_original, u16 x_original, u16 y_original, u16 ancho, u16 alto,
                       u16 pagina, u16 x, u16 y
  Paleta: 16 o 256 entradas RGBA8888 (GU_PSM_8888). Índice 0 = transparente.

Uso como programa (convierte un archivo de la versión 2 o 3):
  python -I utpt.py entrada.utpt salida.utpt [--codec lz4|ninguno]
"""
import argparse
import struct
from pathlib import Path

VERSION = 3
CODECS = {'ninguno': 0, 'lz4': 1}


def compress(raw, codec):
    """Devuelve (codec usado, bytes). Si comprimir no ahorra nada, la página se guarda tal cual."""
    if codec == 'lz4':
        import lz4.block
        packed = lz4.block.compress(raw, mode='high_compression', compression=12, store_size=False)
        if len(packed) < len(raw):
            return 1, packed
    return 0, raw


def decompress(codec, blob, size):
    if codec == 0:
        return blob
    if codec == 1:
        import lz4.block
        return lz4.block.decompress(blob, uncompressed_size=size)
    raise SystemExit(f'Codec desconocido: {codec}')


def write(path, pages, regions, codec='lz4'):
    """pages: lista de dict(ancho, alto, bpp, grupo, con_perdida, paleta, datos); regions: lista de 8 enteros.

    Devuelve los bytes guardados de cada página (para el manifiesto).
    """
    off_pages = 32
    off_regions = off_pages + 24 * len(pages)
    off_blobs = off_regions + 16 * len(regions)
    table, blobs, cursor = [], [], off_blobs
    for p in pages:
        raw = p['paleta'] + p['datos']
        assert len(p['paleta']) == (16 if p['bpp'] == 4 else 256) * 4 and len(raw) % 16 == 0
        used, blob = compress(raw, codec)
        table.append(struct.pack('<HHBBBBIIII', p['ancho'], p['alto'], p['bpp'], p['grupo'], p['con_perdida'], used,
                                 cursor, len(blob), len(raw), len(p['paleta'])))
        blobs.append(blob)
        cursor += len(blob)
    header = struct.pack('<4s7I', b'UTPT', VERSION, len(pages), len(regions), off_pages, off_regions,
                         off_blobs, cursor - off_blobs)
    Path(path).write_bytes(header + b''.join(table) + b''.join(struct.pack('<8H', *r) for r in regions)
                           + b''.join(blobs))
    return [len(b) for b in blobs]


def read(path):
    """Devuelve (pages, regions) como los recibe write(). Entiende las versiones 2 y 3."""
    d = Path(path).read_bytes()
    magic, version, n_pages, n_regions, off_pages, off_regions, _, _ = struct.unpack_from('<4s7I', d, 0)
    if magic != b'UTPT' or version not in (2, 3):
        raise SystemExit(f'{path}: no es un texturas.utpt de la versión 2 o 3')
    pages = []
    for i in range(n_pages):
        e = struct.unpack_from('<HHBBBBIIII', d, off_pages + 24 * i)
        w, h, bpp, group, lossy = e[:5]
        n_pal = (16 if bpp == 4 else 256) * 4
        if version == 2:
            _, off_pal, off_data, size, _ = e[5:]
            pal, data = d[off_pal:off_pal + n_pal], d[off_data:off_data + size]
        else:
            used, off, stored, real, off_px = e[5:]
            raw = decompress(used, d[off:off + stored], real)
            assert len(raw) == real and off_px == n_pal
            pal, data = raw[:off_px], raw[off_px:]
        pages.append(dict(ancho=w, alto=h, bpp=bpp, grupo=group, con_perdida=lossy, paleta=pal, datos=data))
    regions = [struct.unpack_from('<8H', d, off_regions + 16 * i) for i in range(n_regions)]
    return pages, regions


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('entrada')
    ap.add_argument('salida')
    ap.add_argument('--codec', choices=sorted(CODECS), default='lz4')
    args = ap.parse_args()
    pages, regions = read(args.entrada)
    stored = write(args.salida, pages, regions, args.codec)
    again, regions2 = read(args.salida)
    if again != pages or regions2 != regions:
        raise SystemExit('El archivo escrito no coincide con el original')
    real = sum(len(p['paleta']) + len(p['datos']) for p in pages)
    print(f'{len(pages)} páginas, {len(regions)} regiones: {real // 1024} KB -> {sum(stored) // 1024} KB '
          f'(x{real / sum(stored):.2f}); página guardada más grande: {max(stored) // 1024} KB; comprobado')


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""Reduce el data.win para la PSP quitando el contenido de TXTR (texturas) y AUDO (sonidos incrustados).

Las texturas se sirven desde texturas.utpt (ver reempaquetar_clut.py) y los sonidos se extraen a archivos
sueltos (audio/NNNN.wav), así que el runner de PSP no necesita tenerlos dentro del data.win.

TXTR y AUDO son los dos últimos chunks del archivo y ningún otro chunk apunta dentro de sus datos (solo a
sus índices), así que se pueden reescribir sin tocar ningún puntero anterior:
  - TXTR conserva sus entradas, pero cada una apunta a un PNG transparente de 1x1.
  - AUDO conserva sus entradas, pero cada sonido queda con longitud 0.

Uso: python -I reducir_datawin.py "../Undertale/data.win" "../psp"
     -> ../psp/data.win y ../psp/audio/
"""
import argparse
import re
import struct
import zlib
from pathlib import Path


def tiny_png():
    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data))
    ihdr = struct.pack('>IIBBBBB', 1, 1, 8, 6, 0, 0, 0)   # 1x1 RGBA
    idat = zlib.compress(b'\x00\x00\x00\x00\x00')
    return b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', ihdr) + chunk(b'IDAT', idat) + chunk(b'IEND', b'')


def align(n, a):
    return (n + a - 1) // a * a


# Textos que nombran teclas de PC, con los botones de la PSP (X = cruz, O = círculo). Las líneas completas de la
# pantalla de instrucciones se sustituyen enteras; en el resto se cambian las teclas sueltas.
CONTROL_LINES = {
    '[Z o ENTER] - Confirmar': '[X] - Confirmar',
    '[X o SHIFT] - Cancelar': '[O] - Cancelar',
    '[C o CTRL] - Menú (En el juego)': '[START] - Menú (En el juego)',
    '[F4] - Pantalla completa': '[TRIANGULO] - Menú (atajo)',
    '[Mantener ESC] - Salir': '[Mantener SELECT] - Salir',
    '[PULSA Z O ENTER]': '[PULSA X]',
    'CONFIRMAR - [Z + ENTER] ::': 'CONFIRMAR - [X] ::',
    'CANCELAR    - [X + SHIFT] ::': 'CANCELAR    - [O] ::',
    'MENU         - [C + CTRL] ::': 'MENU         - [START] ::',
}
CONTROL_PHRASES = {
    'LA TECLA [C] EN TU&TECLADO': 'EL BOTON [START]&DE TU PSP',
    '(Pulsa [C] para abrir el menú.)': '(Pulsa [START] para abrir&  el menú.)',
}
CONTROL_KEYS = {'[Z]': '[X]', '[X]': '[O]', '[C]': '[START]'}


def psp_controls(text):
    if text in CONTROL_LINES:
        return CONTROL_LINES[text]
    for old, new in CONTROL_PHRASES.items():
        text = text.replace(old, new)
    # Las tres teclas a la vez, para que [Z]->[X] no se vuelva a convertir en [O]
    return re.sub(r'\[[ZXC]\]', lambda m: CONTROL_KEYS[m.group(0)], text)


def patch_control_strings(d, strg_start):
    """Devuelve el contenido del chunk STRG con los textos de controles cambiados y cuántos cambió.

    Las cadenas se leen desde el propio STRG en memoria, así que las nuevas tienen que quedarse dentro del chunk:
    si caben en el hueco de la original se escriben encima; si no, se añaden al final del chunk y se actualiza su
    puntero. Ninguna cadena existente cambia de sitio.
    """
    size = struct.unpack_from('<I', d, strg_start + 4)[0]
    base = strg_start + 8
    strg = bytearray(d[base:base + size])
    count = struct.unpack_from('<I', strg, 0)[0]
    changed = 0
    for i in range(count):
        ptr = struct.unpack_from('<I', strg, 4 + 4 * i)[0]
        if ptr == 0:
            continue
        # El prefijo cuenta caracteres, no bytes: el texto llega hasta el nulo
        end = d.index(b'\0', ptr + 4)
        old_bytes = end - (ptr + 4)
        text = d[ptr + 4:end].decode('utf-8', 'replace')
        new = psp_controls(text)
        if new == text:
            continue
        raw = new.encode('utf-8')
        if len(raw) <= old_bytes:
            rel = ptr - base
            struct.pack_into('<I', strg, rel, len(new))
            strg[rel + 4:rel + 4 + old_bytes + 1] = raw + bytes(old_bytes + 1 - len(raw))
        else:
            new_ptr = base + len(strg)
            strg += struct.pack('<I', len(new)) + raw + b'\0'
            strg += bytes(align(len(strg), 4) - len(strg))
            struct.pack_into('<I', strg, 4 + 4 * i, new_ptr)
        changed += 1
    return strg, changed


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('data_win')
    ap.add_argument('salida')
    args = ap.parse_args()
    out = Path(args.salida)
    (out / 'audio').mkdir(parents=True, exist_ok=True)

    d = Path(args.data_win).read_bytes()
    if d[:4] != b'FORM':
        raise SystemExit('No es un data.win de GameMaker')
    chunks, order, p = {}, [], 8
    while p < len(d):
        name = d[p:p + 4].decode('ascii')
        size = struct.unpack_from('<I', d, p + 4)[0]
        chunks[name] = (p, size)
        order.append(name)
        p += 8 + size
    if order[-2:] != ['TXTR', 'AUDO']:
        raise SystemExit(f'Se esperaba que TXTR y AUDO fueran los últimos chunks, pero el orden es {order}')

    # --- Extraer los sonidos ---
    audo_off = chunks['AUDO'][0] + 8
    n_audio = struct.unpack_from('<I', d, audo_off)[0]
    audio_bytes = 0
    for i, ptr in enumerate(struct.unpack_from(f'<{n_audio}I', d, audo_off + 4)):
        length = struct.unpack_from('<I', d, ptr)[0]
        blob = d[ptr + 4:ptr + 4 + length]
        ext = 'wav' if blob[:4] == b'RIFF' else 'ogg' if blob[:4] == b'OggS' else 'bin'
        (out / 'audio' / f'{i:04d}.{ext}').write_bytes(blob)
        audio_bytes += length

    # --- Textos de controles con los botones de la PSP (STRG va justo antes de TXTR) ---
    head = bytearray(d[:chunks['TXTR'][0]])
    if order[-3] == 'STRG':
        strg_start = chunks['STRG'][0]
        strg, changed = patch_control_strings(d, strg_start)
        head = bytearray(d[:strg_start]) + b'STRG' + struct.pack('<I', len(strg)) + strg
        print(f'Textos de controles adaptados a la PSP: {changed}')
    else:
        print('AVISO: STRG no va antes de TXTR; los textos de controles se quedan como en PC')

    # --- Reescribir TXTR ---
    orig_txtr_off = chunks['TXTR'][0] + 8   # en el data.win original
    txtr_start = len(head)                   # en el nuevo (puede moverse si STRG creció)
    txtr_off = txtr_start + 8
    n_tex = struct.unpack_from('<I', d, orig_txtr_off)[0]
    ptrs = struct.unpack_from(f'<{n_tex}I', d, orig_txtr_off + 4)
    # Cada entrada termina con el puntero a los datos; lo que va antes (scaled, generatedMips...) se conserva
    stride = (ptrs[1] - ptrs[0]) if n_tex > 1 else 8
    png = tiny_png()

    txtr = bytearray(struct.pack('<I', n_tex))
    entries_at = txtr_off + 4 + 4 * n_tex
    blob_at = align(entries_at + stride * n_tex, 128)
    txtr += struct.pack(f'<{n_tex}I', *(entries_at + stride * i for i in range(n_tex)))
    for i, ptr in enumerate(ptrs):
        fields = bytearray(d[ptr:ptr + stride])
        struct.pack_into('<I', fields, stride - 4, blob_at + i * align(len(png), 128))
        txtr += fields
    txtr += bytes(blob_at - (txtr_off + len(txtr)))
    for _ in range(n_tex):
        txtr += png + bytes(align(len(png), 128) - len(png))

    # --- Reescribir AUDO (todas las entradas apuntan a un sonido vacío) ---
    audo_start = txtr_start + 8 + len(txtr)
    audo_off = audo_start + 8
    empty_at = audo_off + 4 + 4 * n_audio
    audo = struct.pack('<I', n_audio) + struct.pack(f'<{n_audio}I', *([empty_at] * n_audio)) + struct.pack('<I', 0)

    result = head
    result += b'TXTR' + struct.pack('<I', len(txtr)) + txtr
    result += b'AUDO' + struct.pack('<I', len(audo)) + audo
    struct.pack_into('<I', result, 4, len(result) - 8)
    (out / 'data.win').write_bytes(result)

    print(f'data.win: {len(d) / 2**20:.2f} MB -> {len(result) / 2**20:.2f} MB')
    print(f'Sonidos extraídos: {n_audio} ({audio_bytes / 2**20:.2f} MB) en {out / "audio"}')


if __name__ == '__main__':
    main()

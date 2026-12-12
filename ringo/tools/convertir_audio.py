#!/usr/bin/env python3
"""Convierte el audio de un juego de GameMaker en el banco de sonido del port de PSP (SOUNDBNK.BIN + SOUNDS.BIN).

Todo se convierte a mono, 22050 Hz, μ-law de 8 bits (G.711): los efectos incrustados en AUDO del data.win
original y los archivos .ogg/.wav externos de la carpeta del juego. La PSP mezcla μ-law directamente con una
tabla, sin descomprimir, así que en RAM ocupa 1 byte por muestra. Hace falta ffmpeg.

SOUNDBNK.BIN (little-endian, mismo esquema que el SOUNDBNK.BIN del port de PS2):
  u8 version=1, u16 n_sond, u16 n_audo, u16 n_mus
  SOND (12 bytes): u16 indice_audo (0xFFFF = sin audio), u32 flags, i16 volumen*256, i16 pitch*256, u16 0
  AUDO (20 bytes): u32 offset en SOUNDS.BIN, u32 bytes, u16 frecuencia, u8 canales=1, u8 bits=8,
                   u8 formato=2 (μ-law), u8[3] 0, u32 muestras
  MUS: primero n_mus nombres (u8 longitud + bytes), luego n_mus entradas de 16 bytes:
       u32 offset, u32 bytes, u16 frecuencia, u8 canales, u8 formato, u32 muestras
       (para audio_create_stream; el nombre es el del archivo en la carpeta del juego)

Uso: python -I convertir_audio.py "../Undertale/data.win" "../Undertale" "../psp" [--ffmpeg C:/MPV/ffmpeg.exe]
"""
import argparse
import shutil
import struct
import subprocess
from pathlib import Path

RATE = 22050
FORMAT_MULAW = 2
FLAG_EMBEDDED = 0x01
FLAG_COMPRESSED = 0x02


def read_chunks(d):
    chunks, p = {}, 8
    while p < len(d):
        name = d[p:p + 4].decode('ascii')
        size = struct.unpack_from('<I', d, p + 4)[0]
        chunks[name] = p + 8
        p += 8 + size
    return chunks


def string_at(d, ptr):
    if ptr == 0:
        return None
    length = struct.unpack_from('<I', d, ptr - 4)[0]
    return d[ptr:ptr + length].decode('utf-8', 'replace')


def to_mulaw(ffmpeg, data=None, path=None):
    src = ['-i', str(path)] if path else ['-i', 'pipe:0']
    cmd = [ffmpeg, '-v', 'error', *src, '-ac', '1', '-ar', str(RATE), '-f', 'mulaw', 'pipe:1']
    return subprocess.run(cmd, input=data, capture_output=True, check=True).stdout


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('data_win', help='data.win ORIGINAL (con AUDO)')
    ap.add_argument('carpeta_juego', help='carpeta con los .ogg externos')
    ap.add_argument('salida')
    ap.add_argument('--ffmpeg', default=shutil.which('ffmpeg') or 'C:/MPV/ffmpeg.exe')
    args = ap.parse_args()
    game_dir, out = Path(args.carpeta_juego), Path(args.salida)
    out.mkdir(parents=True, exist_ok=True)

    d = Path(args.data_win).read_bytes()
    chunks = read_chunks(d)

    o = chunks['AUDO']
    audo_ptrs = struct.unpack_from(f'<{struct.unpack_from("<I", d, o)[0]}I', d, o + 4)
    if not audo_ptrs or struct.unpack_from('<I', d, audo_ptrs[0])[0] == 0:
        raise SystemExit('El AUDO está vacío: usa el data.win original, no el reducido')

    o = chunks['SOND']
    sounds = []
    for ptr in struct.unpack_from(f'<{struct.unpack_from("<I", d, o)[0]}I', d, o + 4):
        name, flags, _typ, file, _eff, vol, pitch, _grp, audio_file = struct.unpack_from('<IIIIIffii', d, ptr)
        sounds.append(dict(name=string_at(d, name), flags=flags, file=string_at(d, file), volume=vol, pitch=pitch,
                           audio_file=audio_file))

    blobs, audo_entries = [], []

    def add(blob):
        audo_entries.append((sum(len(b) for b in blobs), len(blob)))
        blobs.append(blob)
        return len(audo_entries) - 1

    # Efectos incrustados en AUDO, en el mismo orden
    for i, ptr in enumerate(audo_ptrs):
        length = struct.unpack_from('<I', d, ptr)[0]
        add(to_mulaw(args.ffmpeg, data=d[ptr + 4:ptr + 4 + length]))
        print(f'\rAUDO {i + 1}/{len(audo_ptrs)}', end='', flush=True)
    print()

    # Archivos externos: los que referencia SOND y cualquier otro .ogg/.wav de la carpeta (audio_create_stream)
    external = {}
    names = {s['file'] for s in sounds if s['file'] and not s['flags'] & (FLAG_EMBEDDED | FLAG_COMPRESSED)}
    names |= {p.name for p in game_dir.iterdir() if p.suffix.lower() in ('.ogg', '.wav')}
    for i, fname in enumerate(sorted(names)):
        path = game_dir / fname
        if path.exists():
            external[fname.lower()] = add(to_mulaw(args.ffmpeg, path=path))
        print(f'\rExternos {i + 1}/{len(names)}', end='', flush=True)
    print()

    sond_rows, missing = [], []
    for s in sounds:
        if s['flags'] & (FLAG_EMBEDDED | FLAG_COMPRESSED):
            audo = s['audio_file'] if 0 <= s['audio_file'] < len(audo_ptrs) else 0xFFFF
        else:
            audo = external.get((s['file'] or '').lower(), 0xFFFF)
            if audo == 0xFFFF:
                missing.append(s['file'])
        sond_rows.append(struct.pack('<HIhhH', audo, s['flags'], int(round(s['volume'] * 256)),
                                     int(round(s['pitch'] * 256)), 0))

    bank = bytearray(struct.pack('<BHHH', 1, len(sond_rows), len(audo_entries), len(external)))
    for row in sond_rows:
        bank += row
    for off, size in audo_entries:
        bank += struct.pack('<IIHBBB3xI', off, size, RATE, 1, 8, FORMAT_MULAW, size)
    mus = sorted(external.items())
    for fname, _ in mus:
        raw = fname.encode('utf-8')
        bank += struct.pack('<B', len(raw)) + raw
    for _, idx in mus:
        off, size = audo_entries[idx]
        bank += struct.pack('<IIHBBI', off, size, RATE, 1, FORMAT_MULAW, size)

    (out / 'SOUNDBNK.BIN').write_bytes(bank)
    with open(out / 'SOUNDS.BIN', 'wb') as f:
        for b in blobs:
            f.write(b)

    total = sum(len(b) for b in blobs)
    print(f'SOUNDBNK.BIN: {len(sond_rows)} SOND, {len(audo_entries)} AUDO, {len(mus)} MUS')
    print(f'SOUNDS.BIN: {total / 2**20:.1f} MB ({total / RATE / 60:.1f} minutos de audio)')
    if missing:
        print(f'SOND sin archivo externo: {sorted(set(missing))}')


if __name__ == '__main__':
    main()

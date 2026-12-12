#!/bin/sh
# Makes the PSP game files from your own copy of The friends of Ringo Ishikawa.
# Usage: ./ringo/convert.sh <folder with the game's data.win> <output folder>
set -e

if [ $# -ne 2 ] || [ ! -f "$1/data.win" ]; then
    echo "Usage: $0 <folder with the game's data.win> <output folder>"
    exit 1
fi
GAME=$(cd "$1" && pwd)
mkdir -p "$2"
OUT=$(cd "$2" && pwd)
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(dirname "$HERE")
TOOLS=$HERE/tools

echo "== 0/5 Python libraries (numpy, Pillow, lz4) in ringo/.venv"
if [ ! -x "$HERE/.venv/bin/python" ]; then
    python3 -m venv "$HERE/.venv"
    "$HERE/.venv/bin/pip" install -q numpy pillow lz4
fi
PY=$HERE/.venv/bin/python

echo "== 1/5 QOI decoder"
cc -O2 -shared -fPIC -o "$TOOLS/libgmqoi.so" "$TOOLS/gmqoi.c"

echo "== 2/5 data.win without textures and sounds"
"$PY" "$TOOLS/ringo_datawin.py" "$GAME/data.win" "$OUT/data.win"

echo "== 3/5 textures -> texturas.utpt"
"$PY" "$TOOLS/ringo_textures.py" "$GAME/data.win" "$OUT"
rm -f "$OUT/manifiesto.json"

echo "== 4/5 sounds -> SOUNDS.BIN, SOUNDBNK.BIN"
"$PY" "$TOOLS/convertir_audio.py" "$GAME/data.win" "$GAME" "$OUT"

echo "== 5/5 game code -> CODE.BIN"
if [ ! -x "$ROOT/build-noop/butterscotch" ]; then
    cmake -S "$ROOT" -B "$ROOT/build-noop" -DCMAKE_BUILD_TYPE=Release -DBACKEND=noop -DAUDIO_BACKEND=none > /dev/null
    cmake --build "$ROOT/build-noop" -j"$(nproc)" > /dev/null
fi
# Only Russian and English stay; the other languages would not fit in the PSP's memory
BS_BAKE_CODE="$OUT/CODE.BIN" BS_BAKE_DROP_LANGS=bra,chn,fra,jpn,kor,spa \
    "$ROOT/build-noop/butterscotch" "$OUT/data.win" --headless --disable-log-colours

echo
echo "Done. Copy EBOOT.PBP into $OUT, then the folder to PSP/GAME/RINGO on the memory card."
ls -la "$OUT"

#!/bin/bash
# Compila el EBOOT.PBP de Butterscotch para PSP. Ejecutar dentro de WSL con pspdev en ~/pspdev.
set -e
export PSPDEV="${PSPDEV:-$HOME/pspdev}"
export PATH="$PSPDEV/bin:$PATH"
cd "$(dirname "$0")"
cmake -S . -B build-psp -DPLATFORM=psp -DCMAKE_BUILD_TYPE=Release -DENABLE_WAD14=OFF -DENABLE_WAD17=OFF
cmake --build build-psp -j"$(nproc)" "$@"

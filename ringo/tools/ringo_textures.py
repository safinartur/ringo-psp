#!/usr/bin/env python3
"""texturas.utpt for Ringo: the kit's repacker with a GameMaker 2022.9 page reader."""
import sys
import gm_pages
import reempaquetar_clut as rc
rc.read_data_win = gm_pages.read_data_win
if __name__ == '__main__':
    rc.main()

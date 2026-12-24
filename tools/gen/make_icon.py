"""Application icon: assets/icon/icon.svg -> assets/icon/pandata-hfsmount.ico (+ PNGs for Qt).

    python tools/gen/make_icon.py [path/to/rsvg-convert.exe]

icon_base.svg is the plain Pandata panda; icon.svg adds the "HFS" badge. The .ico holds PNG
images (Windows Vista+) at the usual shell sizes; it is used by pandata-hfsgui.exe / pandata-hfsmount.exe
(.rc ICON resource) and by the installer. icon_<n>.png go into the GUI (window icon, About).
The generated files are committed: building needs no SVG renderer.
"""
import os
import struct
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
ICON_DIR = os.path.join(ROOT, 'assets', 'icon')
SVG = os.path.join(ICON_DIR, 'icon.svg')
ICO_SIZES = [16, 20, 24, 32, 40, 48, 64, 128, 256]
PNG_SIZES = [16, 32, 48, 64, 128, 256]  # kept as files for Qt


def render(rsvg, size):
    return subprocess.run([rsvg, '-w', str(size), '-h', str(size), SVG],
                          check=True, stdout=subprocess.PIPE).stdout


def main():
    rsvg = sys.argv[1] if len(sys.argv) > 1 else r'C:\msys64\mingw64\bin\rsvg-convert.exe'
    images = {s: render(rsvg, s) for s in sorted(set(ICO_SIZES) | set(PNG_SIZES))}
    for s in PNG_SIZES:
        with open(os.path.join(ICON_DIR, 'icon_%d.png' % s), 'wb') as f:
            f.write(images[s])
    # ICONDIR + ICONDIRENTRY[n] + PNG data
    header = struct.pack('<HHH', 0, 1, len(ICO_SIZES))
    offset = 6 + 16 * len(ICO_SIZES)
    entries, blobs = b'', b''
    for s in ICO_SIZES:
        data = images[s]
        dim = 0 if s >= 256 else s
        entries += struct.pack('<BBBBHHII', dim, dim, 0, 0, 1, 32, len(data), offset)
        blobs += data
        offset += len(data)
    with open(os.path.join(ICON_DIR, 'pandata-hfsmount.ico'), 'wb') as f:
        f.write(header + entries + blobs)
    print('wrote pandata-hfsmount.ico (%s) and icon_{%s}.png' %
          (', '.join(map(str, ICO_SIZES)), ','.join(map(str, PNG_SIZES))))


if __name__ == '__main__':
    main()

"""Prepare Vita LiveArea artwork and the compatible a1 template.

App artwork is validated and copied with --artwork DIR; helper apps retain generated labels.
--convert-ps5 DIR converts the approved PS5 icon and illustrated pic0.dds into the three Vita images.
Conversion alone requires Pillow; normal packaging and validation use only the Python standard library.
"""
import argparse
import os
import struct
import zlib
from pathlib import Path

IMAGE_SIZES = {'icon0.png': (128, 128), 'bg.png': (840, 500), 'startup.png': (280, 158)}
PNG_SIGNATURE = b'\x89PNG\r\n\x1a\n'
IDAT_CHUNK_BYTES = 65536


def png_chunk(kind, data):
    body = kind + data
    return struct.pack('>I', len(data)) + body + struct.pack('>I', zlib.crc32(body) & 0xffffffff)


def write_indexed_png(path, width, height, pixels, palette):
    if len(pixels) != width * height or len(palette) != 768:
        raise ValueError('LiveArea PNG needs one byte per pixel and a 256-colour RGB palette')
    raw = b''.join(b'\0' + pixels[y * width:(y + 1) * width] for y in range(height))
    data = PNG_SIGNATURE
    data += png_chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 3, 0, 0, 0))
    data += png_chunk(b'PLTE', palette)
    compressed = zlib.compress(raw, 9)
    for offset in range(0, len(compressed), IDAT_CHUNK_BYTES):
        data += png_chunk(b'IDAT', compressed[offset:offset + IDAT_CHUNK_BYTES])
    data += png_chunk(b'IEND', b'')
    Path(path).write_bytes(data)


def validate_livearea_png(path, size):
    """Match goldenballoon-vita's opaque, 8-bit indexed, non-interlaced LiveArea images."""
    data = Path(path).read_bytes()
    if not data.startswith(PNG_SIGNATURE):
        raise ValueError(f'{path}: not a PNG')
    chunks = []
    offset = len(PNG_SIGNATURE)
    while offset < len(data):
        if len(data) - offset < 12:
            raise ValueError(f'{path}: truncated PNG chunk')
        length, = struct.unpack_from('>I', data, offset)
        end = offset + 12 + length
        if end > len(data):
            raise ValueError(f'{path}: truncated PNG payload')
        kind = data[offset + 4:offset + 8]
        payload = data[offset + 8:offset + 8 + length]
        crc, = struct.unpack_from('>I', data, end - 4)
        if crc != zlib.crc32(kind + payload) & 0xffffffff:
            raise ValueError(f'{path}: PNG CRC mismatch')
        chunks.append((kind, payload))
        offset = end
    kinds = [kind for kind, _ in chunks]
    if (len(kinds) < 4 or kinds[:2] != [b'IHDR', b'PLTE'] or kinds[-1] != b'IEND'
            or any(kind != b'IDAT' for kind in kinds[2:-1])):
        raise ValueError(f'{path}: expected only IHDR, PLTE, IDAT and IEND (no transparency or extra metadata)')
    if len(chunks[0][1]) != 13:
        raise ValueError(f'{path}: invalid PNG header')
    header = struct.unpack('>IIBBBBB', chunks[0][1])
    if header != (*size, 8, 3, 0, 0, 0):
        raise ValueError(f'{path}: expected {size[0]}x{size[1]}, 8-bit indexed, non-interlaced PNG; got {header}')
    if len(chunks[1][1]) != 768 or chunks[-1][1]:
        raise ValueError(f'{path}: expected a 256-colour palette and an empty IEND')
    if any(not payload or len(payload) > IDAT_CHUNK_BYTES for _, payload in chunks[2:-1]):
        raise ValueError(f'{path}: IDAT chunks must contain 1..65536 bytes')
    width, height = size
    expected_bytes = (width + 1) * height
    decoder = zlib.decompressobj()
    compressed = b''.join(payload for kind, payload in chunks if kind == b'IDAT')
    try:
        pixels = decoder.decompress(compressed, expected_bytes + 1)
    except zlib.error as error:
        raise ValueError(f'{path}: invalid PNG image data') from error
    if (not decoder.eof or decoder.unused_data or decoder.unconsumed_tail or len(pixels) != expected_bytes
            or any(pixels[y * (width + 1)] > 4 for y in range(height))):
        raise ValueError(f'{path}: invalid PNG scanlines')
    return data


def convert_ps5_artwork(source, output):
    from PIL import Image as PillowImage, ImageOps

    for name, size in IMAGE_SIZES.items():
        original = Path(source) / ('icon0.png' if name == 'icon0.png' else 'pic0.dds')
        with PillowImage.open(original) as image:
            rgba = image.convert('RGBA')
            opaque = PillowImage.new('RGBA', rgba.size, (*PALETTE[0], 255))
            opaque.alpha_composite(rgba)
            fitted = ImageOps.fit(opaque.convert('RGB'), size, method=PillowImage.Resampling.LANCZOS)
            indexed = fitted.quantize(colors=256, method=PillowImage.Quantize.MEDIANCUT)
            path = Path(output) / name
            write_indexed_png(path, *size, indexed.tobytes(), bytes(indexed.getpalette()))
            validate_livearea_png(path, size)

FONT = {
    'A': ["01110", "10001", "10001", "11111", "10001", "10001", "10001"],
    'B': ["11110", "10001", "10001", "11110", "10001", "10001", "11110"],
    'C': ["01110", "10001", "10000", "10000", "10000", "10001", "01110"],
    'D': ["11110", "10001", "10001", "10001", "10001", "10001", "11110"],
    'E': ["11111", "10000", "10000", "11110", "10000", "10000", "11111"],
    'F': ["11111", "10000", "10000", "11110", "10000", "10000", "10000"],
    'G': ["01110", "10001", "10000", "10111", "10001", "10001", "01111"],
    'H': ["10001", "10001", "10001", "11111", "10001", "10001", "10001"],
    'I': ["01110", "00100", "00100", "00100", "00100", "00100", "01110"],
    'J': ["00111", "00010", "00010", "00010", "00010", "10010", "01100"],
    'K': ["10001", "10010", "10100", "11000", "10100", "10010", "10001"],
    'L': ["10000", "10000", "10000", "10000", "10000", "10000", "11111"],
    'M': ["10001", "11011", "10101", "10101", "10001", "10001", "10001"],
    'N': ["10001", "10001", "11001", "10101", "10011", "10001", "10001"],
    'O': ["01110", "10001", "10001", "10001", "10001", "10001", "01110"],
    'P': ["11110", "10001", "10001", "11110", "10000", "10000", "10000"],
    'Q': ["01110", "10001", "10001", "10001", "10101", "10010", "01101"],
    'R': ["11110", "10001", "10001", "11110", "10100", "10010", "10001"],
    'S': ["01111", "10000", "10000", "01110", "00001", "00001", "11110"],
    'T': ["11111", "00100", "00100", "00100", "00100", "00100", "00100"],
    'U': ["10001", "10001", "10001", "10001", "10001", "10001", "01110"],
    'V': ["10001", "10001", "10001", "10001", "10001", "01010", "00100"],
    'W': ["10001", "10001", "10001", "10101", "10101", "10101", "01010"],
    'X': ["10001", "10001", "01010", "00100", "01010", "10001", "10001"],
    'Y': ["10001", "10001", "01010", "00100", "00100", "00100", "00100"],
    'Z': ["11111", "00001", "00010", "00100", "01000", "10000", "11111"],
    '0': ["01110", "10001", "10011", "10101", "11001", "10001", "01110"],
    '1': ["00100", "01100", "00100", "00100", "00100", "00100", "01110"],
    '2': ["01110", "10001", "00001", "00010", "00100", "01000", "11111"],
    '3': ["11110", "00001", "00001", "01110", "00001", "00001", "11110"],
    '4': ["00010", "00110", "01010", "10010", "11111", "00010", "00010"],
    '5': ["11111", "10000", "11110", "00001", "00001", "10001", "01110"],
    '6': ["00110", "01000", "10000", "11110", "10001", "10001", "01110"],
    '7': ["11111", "00001", "00010", "00100", "01000", "01000", "01000"],
    '8': ["01110", "10001", "10001", "01110", "10001", "10001", "01110"],
    '9': ["01110", "10001", "10001", "01111", "00001", "00010", "01100"],
    '-': ["00000", "00000", "00000", "11111", "00000", "00000", "00000"],
    '.': ["00000", "00000", "00000", "00000", "00000", "01100", "01100"],
    ' ': ["00000"] * 7,
}

# Palette: 0 background, 1 band, 2 text, 3 accent.
PALETTE = [(10, 14, 22), (24, 40, 60), (230, 236, 240), (200, 40, 30)]


class Image:
    def __init__(self, width, height):
        self.width, self.height = width, height
        self.pixels = bytearray(width * height)

    def fill(self, x0, y0, x1, y1, index):
        for y in range(max(0, y0), min(self.height, y1)):
            row = y * self.width
            for x in range(max(0, x0), min(self.width, x1)):
                self.pixels[row + x] = index

    def text(self, cx, y, string, scale, index):
        width = len(string) * 6 * scale - scale
        x = cx - width // 2
        for ch in string.upper():
            glyph = FONT.get(ch, FONT[' '])
            for gy, line in enumerate(glyph):
                for gx, bit in enumerate(line):
                    if bit == '1':
                        self.fill(x + gx * scale, y + gy * scale, x + (gx + 1) * scale, y + (gy + 1) * scale, index)
            x += 6 * scale

    def png(self, path):
        palette = b''.join(bytes(c) for c in PALETTE).ljust(768, b'\0')
        write_indexed_png(path, self.width, self.height, bytes(self.pixels), palette)


def scale_for(image_width, string, fraction):
    return max(1, int(image_width * fraction) // max(1, len(string) * 6))


def draw(width, height, title, subtitle):
    image = Image(width, height)
    band_top, band_bottom = height * 30 // 100, height * 74 // 100
    image.fill(0, band_top, width, band_bottom, 1)
    image.fill(0, band_bottom, width, band_bottom + max(2, height // 60), 3)
    title_scale = scale_for(width, title, 0.86)
    sub_scale = max(1, title_scale // 2)
    title_h, sub_h = 7 * title_scale, 7 * sub_scale
    gap = max(2, title_scale * 2)
    y = (band_top + band_bottom - title_h - gap - sub_h) // 2
    image.text(width // 2, y, title, title_scale, 2)
    image.text(width // 2, y + title_h + gap, subtitle, sub_scale, 3)
    return image


TEMPLATE = """<?xml version="1.0" encoding="utf-8"?>
<livearea style="a1" format-ver="01.00" content-rev="1">
  <livearea-background>
    <image>bg.png</image>
  </livearea-background>
  <gate>
    <startup-image>startup.png</startup-image>
  </gate>
</livearea>
"""


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--out', required=True)
    parser.add_argument('--title', default='OMEGA STRAIN')
    parser.add_argument('--subtitle', default='NATIVE PORT')
    artwork = parser.add_mutually_exclusive_group()
    artwork.add_argument('--artwork', help='copy and validate the three approved Vita PNGs from this directory')
    artwork.add_argument('--convert-ps5', help='convert PS5 shell art into the three Vita PNGs (requires Pillow)')
    args = parser.parse_args()
    images = []
    if args.artwork:
        images = [(name, validate_livearea_png(Path(args.artwork) / name, size))
                  for name, size in IMAGE_SIZES.items()]
    os.makedirs(args.out, exist_ok=True)
    if args.convert_ps5:
        convert_ps5_artwork(args.convert_ps5, args.out)
        return
    if images:
        for name, data in images:
            (Path(args.out) / name).write_bytes(data)
    else:
        for name, size in IMAGE_SIZES.items():
            draw(*size, args.title, args.subtitle).png(os.path.join(args.out, name))
    with open(os.path.join(args.out, 'template.xml'), 'w', encoding='utf-8', newline='\n') as f:
        f.write(TEMPLATE)


if __name__ == '__main__':
    main()

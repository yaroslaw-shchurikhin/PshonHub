#!/usr/bin/env python3
"""Генерация иконки PshonHub (PNG и ICO) без внешних библиотек.

Чёрный скруглённый квадрат, квадратная оранжевая плашка (как «Hub» в логотипе) и два
смещённых треугольника воспроизведения — «смотрим синхронно». Сглаживание — суперсэмплингом.
Использование: scripts/make-icons.py assets/icons
Пишет pshonhub.png (окна Windows/Linux), pshonhub.ico (Windows) и pshonhub-macos.png (бандл macOS).
"""
import struct
import sys
import zlib
from pathlib import Path

ORANGE = (0xFF, 0x99, 0x00)
BLACK = (0x00, 0x00, 0x00)
SS = 4  # суперсэмплинг


def inside_rounded(x, y, x0, y0, x1, y1, r):
    if x < x0 or x > x1 or y < y0 or y > y1:
        return False
    cx = min(max(x, x0 + r), x1 - r)
    cy = min(max(y, y0 + r), y1 - r)
    return (x - cx) ** 2 + (y - cy) ** 2 <= r * r


def inside_triangle(x, y, a, b, c):
    def sign(p, q, r):
        return (p[0] - r[0]) * (q[1] - r[1]) - (q[0] - r[0]) * (p[1] - r[1])
    d1, d2, d3 = sign((x, y), a, b), sign((x, y), b, c), sign((x, y), c, a)
    neg = d1 < 0 or d2 < 0 or d3 < 0
    pos = d1 > 0 or d2 > 0 or d3 > 0
    return not (neg and pos)


def render(size, inset=0.0, radius=0.18):
    """inset — прозрачное поле с каждой стороны (доля холста), radius — скругление тела (доля тела)."""
    s = size
    body = 1.0 - 2.0 * inset
    rows = []
    for py in range(s):
        row = bytearray()
        for px in range(s):
            acc = [0, 0, 0, 0]
            for sy in range(SS):
                for sx in range(SS):
                    x = ((px + (sx + 0.5) / SS) / s - inset) / body
                    y = ((py + (sy + 0.5) / SS) / s - inset) / body
                    if not inside_rounded(x, y, 0.0, 0.0, 1.0, 1.0, radius):
                        continue
                    color = BLACK
                    if inside_rounded(x, y, 0.18, 0.18, 0.82, 0.82, 0.08):
                        color = ORANGE
                        back = inside_triangle(x, y, (0.30, 0.30), (0.30, 0.58), (0.52, 0.44))
                        front = inside_triangle(x, y, (0.44, 0.42), (0.44, 0.70), (0.66, 0.56))
                        # Передний треугольник с оранжевой обводкой отделяется от заднего.
                        front_outline = inside_triangle(x, y, (0.41, 0.37), (0.41, 0.75), (0.71, 0.56))
                        if front:
                            color = BLACK
                        elif front_outline:
                            color = ORANGE
                        elif back:
                            color = BLACK
                    acc[0] += color[0]
                    acc[1] += color[1]
                    acc[2] += color[2]
                    acc[3] += 255
            n = SS * SS
            alpha = acc[3] // n
            if alpha:
                # Цвет без предварительного умножения на альфу.
                row += bytes((acc[0] * 255 // acc[3], acc[1] * 255 // acc[3], acc[2] * 255 // acc[3], alpha))
            else:
                row += b"\0\0\0\0"
        rows.append(bytes(row))
    return rows


def png_bytes(size, inset=0.0, radius=0.18):
    rows = render(size, inset, radius)
    raw = b"".join(b"\0" + r for r in rows)

    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    ihdr = struct.pack(">IIBBBBB", size, size, 8, 6, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b"")


def ico_bytes(images):
    # ICO с PNG внутри (поддерживается начиная с Windows Vista).
    header = struct.pack("<HHH", 0, 1, len(images))
    offset = 6 + 16 * len(images)
    entries = b""
    data = b""
    for size, png in images:
        dim = 0 if size >= 256 else size
        entries += struct.pack("<BBBBHHII", dim, dim, 0, 0, 1, 32, len(png), offset + len(data))
        data += png
    return header + entries + data


def main():
    out = Path(sys.argv[1] if len(sys.argv) > 1 else "assets/icons")
    out.mkdir(parents=True, exist_ok=True)
    (out / "pshonhub.png").write_bytes(png_bytes(512))
    ico_sizes = [256, 48, 32, 16]
    (out / "pshonhub.ico").write_bytes(ico_bytes([(s, png_bytes(s)) for s in ico_sizes]))
    # macOS: сетка Apple — тело 824×824 на холсте 1024×1024 (поле 100 px) со скруглением ~22.5 %,
    # иначе иконка в Dock выглядит крупнее соседних.
    (out / "pshonhub-macos.png").write_bytes(png_bytes(1024, inset=100 / 1024, radius=0.225))
    print(f"icons written to {out}")


if __name__ == "__main__":
    main()

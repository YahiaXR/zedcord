#!/usr/bin/env python3
"""Bake official Font Awesome Solid glyphs into a zlib-compressed 512x512 A8 atlas header."""

import argparse
import ctypes
import glob
import math
import os
import sys
import zlib

try:
    from PIL import Image
    HAS_PIL = True
except ImportError:
    HAS_PIL = False

ATLAS_W = 512
ATLAS_H = 512
CELL_PX = 64
ATLAS_COLS = 8
ATLAS_ROWS = 4
SS_FACTOR = 4
SS_PX = CELL_PX * SS_FACTOR  # 256x256
INNER_MAX = 192              # <= 192x192 in SS => <= 48x48 in atlas (>= 8 px border)

DEFAULT_FONT = (
    "/home/soulflake/.local/share/JetBrains/Toolbox/apps/pycharm/"
    "plugins/jupyter-plugin/jupyter-web/assets/webfonts/fa-solid-900.ttf"
)

FALLBACK_PATTERNS = [
    DEFAULT_FONT,
    "/usr/share/fonts/**/fa-solid-900.ttf",
    "/usr/local/share/fonts/**/fa-solid-900.ttf",
    os.path.expanduser("~/.local/share/fonts/**/fa-solid-900.ttf"),
    os.path.expanduser("~/.local/share/**/fa-solid-900.ttf"),
]

# Exact order matching enum Wp81IconId in src/wp81_icons.h
# Tuple: (name, codepoint, rotate_ccw_deg)
ICONS = [
    ("ICON_SETTINGS",    0xF013, 0.0),
    ("ICON_MENTIONS",    0xF1FA, 0.0),
    ("ICON_BACK",        0xF060, 0.0),
    ("ICON_SEARCH",      0xF002, 0.0),
    ("ICON_PLUS",        0xF067, 0.0),
    ("ICON_EMOJI",       0xF118, 0.0),
    ("ICON_MIC",         0xF130, 0.0),
    ("ICON_SEND",        0xF1D8, 0.0),
    ("ICON_PLAY",        0xF04B, 0.0),
    ("ICON_PAUSE",       0xF04C, 0.0),
    ("ICON_CLOSE",       0xF00D, 0.0),
    ("ICON_PIN",         0xF08D, 0.0),
    ("ICON_REPLY",       0xF3E5, 0.0),
    ("ICON_EDIT",        0xF304, 0.0),
    ("ICON_DELETE",      0xF1F8, 0.0),
    ("ICON_COPY",        0xF0C5, 0.0),
    ("ICON_CHECK",       0xF00C, 0.0),
    ("ICON_REFRESH",     0xF2F9, 0.0),
    ("ICON_CALL_ACTIVE", 0xF095, 0.0),
    ("ICON_CALL_MISSED", 0xF3DD, 0.0),
    ("ICON_CALL_ENDED",  0xF095, 135.0),
    ("ICON_FOLDER",      0xF07B, 0.0),
    ("ICON_FILE",        0xF15B, 0.0),
    ("ICON_AUDIO",       0xF001, 0.0),
    ("ICON_VIDEO",       0xF03D, 0.0),
    ("ICON_IMAGE",       0xF03E, 0.0),
    ("ICON_STICKER",     0xF249, 0.0),
    ("ICON_GIF",         0xF008, 0.0),
    ("ICON_USER_PLUS",   0xF234, 0.0),
    ("ICON_BOOST",       0xF3A5, 0.0),
]

# FreeType2 LP64 struct offsets verified against libfreetype.so.6 headers
FT_FACE_GLYPH_OFFSET = 152
FT_SLOT_BITMAP_OFFSET = 152
FT_BITMAP_ROWS_OFFSET = 0
FT_BITMAP_WIDTH_OFFSET = 4
FT_BITMAP_PITCH_OFFSET = 8
FT_BITMAP_BUFFER_OFFSET = 16
FT_BITMAP_PIXEL_MODE_OFFSET = 26

FT_LOAD_DEFAULT = 0
FT_LOAD_RENDER = 4
FT_RENDER_MODE_NORMAL = 0
FT_PIXEL_MODE_GRAY = 2


class FreeType:
    def __init__(self, font_path: str):
        self.lib = ctypes.CDLL("libfreetype.so.6")
        self.lib.FT_Init_FreeType.argtypes = [ctypes.POINTER(ctypes.c_void_p)]
        self.lib.FT_Init_FreeType.restype = ctypes.c_int
        self.lib.FT_Done_FreeType.argtypes = [ctypes.c_void_p]
        self.lib.FT_Done_FreeType.restype = ctypes.c_int
        self.lib.FT_New_Face.argtypes = [
            ctypes.c_void_p,
            ctypes.c_char_p,
            ctypes.c_long,
            ctypes.POINTER(ctypes.c_void_p),
        ]
        self.lib.FT_New_Face.restype = ctypes.c_int
        self.lib.FT_Done_Face.argtypes = [ctypes.c_void_p]
        self.lib.FT_Done_Face.restype = ctypes.c_int
        self.lib.FT_Set_Pixel_Sizes.argtypes = [
            ctypes.c_void_p,
            ctypes.c_uint,
            ctypes.c_uint,
        ]
        self.lib.FT_Set_Pixel_Sizes.restype = ctypes.c_int
        self.lib.FT_Get_Char_Index.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
        self.lib.FT_Get_Char_Index.restype = ctypes.c_uint
        self.lib.FT_Load_Glyph.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_int]
        self.lib.FT_Load_Glyph.restype = ctypes.c_int
        self.lib.FT_Render_Glyph.argtypes = [ctypes.c_void_p, ctypes.c_int]
        self.lib.FT_Render_Glyph.restype = ctypes.c_int

        self.library = ctypes.c_void_p()
        err = self.lib.FT_Init_FreeType(ctypes.byref(self.library))
        if err != 0:
            raise RuntimeError(f"FT_Init_FreeType failed: {err}")

        self.face = ctypes.c_void_p()
        err = self.lib.FT_New_Face(
            self.library, font_path.encode("utf-8"), 0, ctypes.byref(self.face)
        )
        if err != 0:
            self.lib.FT_Done_FreeType(self.library)
            raise RuntimeError(f"FT_New_Face failed ({font_path}): {err}")

    def close(self):
        if self.face:
            self.lib.FT_Done_Face(self.face)
            self.face = ctypes.c_void_p()
        if self.library:
            self.lib.FT_Done_FreeType(self.library)
            self.library = ctypes.c_void_p()

    def render_codepoint(self, codepoint: int, px_size: int):
        err = self.lib.FT_Set_Pixel_Sizes(self.face, 0, px_size)
        if err != 0:
            raise RuntimeError(f"FT_Set_Pixel_Sizes({px_size}) failed: {err}")
        gid = self.lib.FT_Get_Char_Index(self.face, codepoint)
        if gid == 0:
            raise RuntimeError(f"Missing glyph for U+{codepoint:04X}")
        err = self.lib.FT_Load_Glyph(self.face, gid, FT_LOAD_DEFAULT)
        if err != 0:
            raise RuntimeError(f"FT_Load_Glyph(U+{codepoint:04X}) failed: {err}")
        slot_ptr = ctypes.c_void_p.from_address(
            self.face.value + FT_FACE_GLYPH_OFFSET
        ).value
        err = self.lib.FT_Render_Glyph(slot_ptr, FT_RENDER_MODE_NORMAL)
        if err != 0:
            raise RuntimeError(f"FT_Render_Glyph(U+{codepoint:04X}) failed: {err}")

        bm_addr = slot_ptr + FT_SLOT_BITMAP_OFFSET
        rows = ctypes.c_uint.from_address(bm_addr + FT_BITMAP_ROWS_OFFSET).value
        width = ctypes.c_uint.from_address(bm_addr + FT_BITMAP_WIDTH_OFFSET).value
        pitch = ctypes.c_int.from_address(bm_addr + FT_BITMAP_PITCH_OFFSET).value
        buf_ptr = ctypes.c_void_p.from_address(bm_addr + FT_BITMAP_BUFFER_OFFSET).value
        pixel_mode = ctypes.c_ubyte.from_address(
            bm_addr + FT_BITMAP_PIXEL_MODE_OFFSET
        ).value
        if pixel_mode != FT_PIXEL_MODE_GRAY:
            raise RuntimeError(
                f"Unexpected FT pixel_mode {pixel_mode} for U+{codepoint:04X}"
            )
        if rows == 0 or width == 0 or not buf_ptr:
            raise RuntimeError(f"Empty bitmap for U+{codepoint:04X}")

        out = bytearray(width * rows)
        for y in range(rows):
            src_row = buf_ptr + y * pitch if pitch >= 0 else buf_ptr + (rows - 1 - y) * (-pitch)
            row_data = ctypes.string_at(src_row, width)
            out[y * width : (y + 1) * width] = row_data
        return width, rows, bytes(out)


def find_font(explicit_path: str | None) -> str:
    if explicit_path:
        if os.path.isfile(explicit_path):
            return explicit_path
        raise FileNotFoundError(f"Font not found: {explicit_path}")
    for pat in FALLBACK_PATTERNS:
        if "*" in pat:
            matches = sorted(glob.glob(pat, recursive=True))
            if matches:
                return matches[0]
        elif os.path.isfile(pat):
            return pat
    raise FileNotFoundError("Could not locate fa-solid-900.ttf; pass --font PATH")


def crop_alpha(w: int, h: int, data: bytes):
    x0, y0, x1, y1 = w, h, -1, -1
    for y in range(h):
        row = y * w
        for x in range(w):
            if data[row + x] != 0:
                if x < x0:
                    x0 = x
                if x > x1:
                    x1 = x
                if y < y0:
                    y0 = y
                if y > y1:
                    y1 = y
    if x1 < x0 or y1 < y0:
        return 0, 0, b""
    nw = x1 - x0 + 1
    nh = y1 - y0 + 1
    out = bytearray(nw * nh)
    for y in range(nh):
        s = (y0 + y) * w + x0
        out[y * nw : (y + 1) * nw] = data[s : s + nw]
    return nw, nh, bytes(out)


def rotate_alpha_bilinear(w: int, h: int, data: bytes, deg_ccw: float):
    if abs(deg_ccw) < 1e-6:
        return w, h, data
    if HAS_PIL:
        img = Image.frombytes("L", (w, h), data)
        # Use BICUBIC on padded canvas so rotation never clips corners
        pad = max(w, h)
        canvas = Image.new("L", (w + pad, h + pad), 0)
        canvas.paste(img, (pad // 2, pad // 2))
        rot = canvas.rotate(deg_ccw, resample=Image.Resampling.BICUBIC, expand=True)
        return rot.width, rot.height, rot.tobytes()

    rad = math.radians(deg_ccw)
    c = math.cos(rad)
    s = math.sin(rad)
    nw = int(math.ceil(abs(w * c) + abs(h * s))) + 4
    nh = int(math.ceil(abs(w * s) + abs(h * c))) + 4
    cx = (w - 1) * 0.5
    cy = (h - 1) * 0.5
    ncx = (nw - 1) * 0.5
    ncy = (nh - 1) * 0.5
    out = bytearray(nw * nh)
    for y in range(nh):
        dy = y - ncy
        row = y * nw
        for x in range(nw):
            dx = x - ncx
            # Inverse map for CCW rotation in screen-Y-down coordinates
            sx = dx * c - dy * s + cx
            sy = dx * s + dy * c + cy
            if 0.0 <= sx <= w - 1 and 0.0 <= sy <= h - 1:
                ix = int(sx)
                iy = int(sy)
                fx = sx - ix
                fy = sy - iy
                ix1 = min(ix + 1, w - 1)
                iy1 = min(iy + 1, h - 1)
                v00 = data[iy * w + ix]
                v10 = data[iy * w + ix1]
                v01 = data[iy1 * w + ix]
                v11 = data[iy1 * w + ix1]
                v0 = v00 + (v10 - v00) * fx
                v1 = v01 + (v11 - v01) * fx
                val = int(round(v0 + (v1 - v0) * fy))
                out[row + x] = 0 if val < 0 else (255 if val > 255 else val)
    return nw, nh, bytes(out)


def render_cell_64(ft: FreeType, codepoint: int, rotate_deg: float) -> bytes:
    # Probe pass to fit rendered (and rotated) glyph tightly into INNER_MAX x INNER_MAX
    probe_px = 192
    w, h, data = ft.render_codepoint(codepoint, probe_px)
    w, h, data = rotate_alpha_bilinear(w, h, data, rotate_deg)
    w, h, data = crop_alpha(w, h, data)
    if w == 0 or h == 0:
        raise RuntimeError(f"Empty glyph after crop for U+{codepoint:04X}")

    target_px = max(16, int(round(probe_px * (INNER_MAX / float(max(w, h))))))
    for _ in range(8):
        w, h, data = ft.render_codepoint(codepoint, target_px)
        w, h, data = rotate_alpha_bilinear(w, h, data, rotate_deg)
        w, h, data = crop_alpha(w, h, data)
        if w <= INNER_MAX and h <= INNER_MAX:
            break
        scale = min(INNER_MAX / float(max(w, 1)), INNER_MAX / float(max(h, 1)))
        next_px = max(16, int(math.floor(target_px * scale)) - 1)
        if next_px >= target_px:
            next_px = target_px - 1
        target_px = next_px

    if w > INNER_MAX or h > INNER_MAX:
        raise RuntimeError(
            f"Glyph U+{codepoint:04X} still exceeds {INNER_MAX}px: {w}x{h}"
        )

    # Optically center inside 256x256 supersampled cell
    ss = bytearray(SS_PX * SS_PX)
    ox = (SS_PX - w) // 2
    oy = (SS_PX - h) // 2
    for y in range(h):
        d = (oy + y) * SS_PX + ox
        s = y * w
        ss[d : d + w] = data[s : s + w]

    # 4x4 box-filter downsample -> 64x64 A8 cell
    cell = bytearray(CELL_PX * CELL_PX)
    for y in range(CELL_PX):
        sy0 = y * SS_FACTOR
        drow = y * CELL_PX
        for x in range(CELL_PX):
            sx0 = x * SS_FACTOR
            acc = 0
            for dy in range(SS_FACTOR):
                srow = (sy0 + dy) * SS_PX + sx0
                acc += ss[srow] + ss[srow + 1] + ss[srow + 2] + ss[srow + 3]
            cell[drow + x] = (acc + 8) >> 4
    return bytes(cell)


def verify_cell(name: str, cell: bytes):
    nz = sum(1 for b in cell if b != 0)
    if nz == 0:
        raise RuntimeError(f"{name}: zero non-empty pixels")
    for y in range(CELL_PX):
        for x in range(CELL_PX):
            if x < 2 or x >= CELL_PX - 2 or y < 2 or y >= CELL_PX - 2:
                if cell[y * CELL_PX + x] != 0:
                    raise RuntimeError(
                        f"{name}: border bleed at ({x},{y}) = {cell[y * CELL_PX + x]}"
                    )
    return nz


def emit_header(out_path: str, comp: bytes, font_path: str):
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    lines = [
        "/* Auto-generated by tools/bake_fa_icons.py. Do not edit manually. */",
        f"/* Source: {os.path.basename(font_path)} ({len(ICONS)} Font Awesome Solid glyphs) */",
        "#ifndef ZTD_WP81_FA_ATLAS_DATA_H",
        "#define ZTD_WP81_FA_ATLAS_DATA_H",
        "",
        f"#define WP81_FA_ATLAS_W {ATLAS_W}",
        f"#define WP81_FA_ATLAS_H {ATLAS_H}",
        f"#define WP81_FA_CELL_PX {CELL_PX}",
        f"#define WP81_FA_COLS {ATLAS_COLS}",
        f"#define WP81_FA_ROWS {ATLAS_ROWS}",
        f"#define WP81_FA_RAW_LEN {ATLAS_W * ATLAS_H}",
        f"#define WP81_FA_ZLIB_LEN {len(comp)}",
        "",
        f"static const unsigned char k_wp81_fa_atlas_zlib[{len(comp)}] = {{",
    ]
    for i in range(0, len(comp), 16):
        chunk = ", ".join(f"0x{b:02X}" for b in comp[i : i + 16])
        lines.append(f"\t{chunk},")
    lines.extend([
        "};",
        "",
        "#endif /* ZTD_WP81_FA_ATLAS_DATA_H */",
        "",
    ])
    with open(out_path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines))


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--font", default=None, help="Path to fa-solid-900.ttf")
    ap.add_argument(
        "--out",
        default=os.path.join(os.path.dirname(__file__), "..", "src", "wp81_fa_atlas_data.h"),
        help="Output header path",
    )
    args = ap.parse_args()

    font_path = find_font(args.font)
    if len(ICONS) > ATLAS_COLS * ATLAS_ROWS:
        raise RuntimeError("Icon count exceeds atlas capacity")

    ft = FreeType(font_path)
    atlas = bytearray(ATLAS_W * ATLAS_H)
    try:
        for idx, (name, cp, rot) in enumerate(ICONS):
            cell = render_cell_64(ft, cp, rot)
            nz = verify_cell(name, cell)
            col = idx % ATLAS_COLS
            row = idx // ATLAS_COLS
            dx = col * CELL_PX
            dy = row * CELL_PX
            for y in range(CELL_PX):
                d = (dy + y) * ATLAS_W + dx
                s = y * CELL_PX
                atlas[d : d + CELL_PX] = cell[s : s + CELL_PX]
            print(f"  [{idx:2d}] {name:<18s} U+{cp:04X} rot={rot:5.1f} nz={nz:4d}")
    finally:
        ft.close()

    raw = bytes(atlas)
    comp = zlib.compress(raw, 9)
    if len(comp) > 65536:
        raise RuntimeError(f"Compressed atlas too large: {len(comp)} > 65536")

    out_path = os.path.normpath(args.out)
    emit_header(out_path, comp, font_path)
    print(f"Wrote {out_path}: raw={len(raw)} bytes, zlib={len(comp)} bytes ({100.0 * len(comp) / len(raw):.1f}%)")


if __name__ == "__main__":
    sys.exit(main())

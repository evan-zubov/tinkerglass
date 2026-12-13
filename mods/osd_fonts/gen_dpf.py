#!/usr/bin/env python3
"""Build .dpf atlases: the goggles' MSP-DisplayPort OSD sheets, in another typeface.

The stock overlay draws from four bitmap font atlases: `MxDisplayPort{BF,INAV}{HD,Auto}Font`,
each a 16-column character grid whose cell index is `code = row*16 + col`. `osd_fonts.c` serves
these files in their place, so a sheet here must be exactly the size and code order of the
stock one:

    BFHD     576x540    16 x 10 cells of 36x54   DJI OSD symbol codes 0x00-0x9F
    BFAuto   704x660    16 x 10 cells of 44x66   same
    INAVHD   576x1728   16 x 32 cells of 36x54   INAV font codes 0x00-0x1FF
    INAVAuto 704x2112   16 x 32 cells of 44x66   same

Glyphs come from a character set in one of two formats, both GPL-3.0 art: INAV's digital OSD
PNGs at their native 36x54 (`--inav`, which is the HD cell, so the HD sheets are 1:1 and crisp) or Betaflight's MAX7456 set (`--bf`, a .mcm from
betaflight-configurator, 12x18 per glyph). Each set is placed by meaning: the BF-coded sheet wants Betaflight's symbol codes and the
INAV-coded one INAV's, so a set that is not native to a sheet goes through DJI_TO_INAV (or its
inverse). Betaflight's 12x18 art is one bit per pixel and therefore upscaled by an integer
factor; INAV's art is antialiased and placed 1:1 on HD, 1.222x on Auto. Text sits on the stock
baseline (y=42 of 54, y=51 of 66) so the OSD layout does not move.

Pixel data is EW-compressed, the format the engine decodes: stock streams are LZW, and `lzw_encode`
writes the same thing; every stream is decoded again with `lzw_decode` before it is saved.

    gen_dpf.py --inav <inav-configurator>/resources/osd/digital/default \
                  --out assets/inav.dpf --preview /tmp/bfhd.png
    gen_dpf.py --inav <...> --ttf ../../device/lib/ui/font/AtkinsonHyperlegible-Regular.ttf \
                  --out assets/atkinson.dpf
    gen_dpf.py --bf <betaflight-configurator>/resources/osd/1/betaflight.png \
                  --out assets/betaflight.dpf
"""
import argparse
import struct
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

# atlas name -> (cell_w, cell_h, cols, rows)
SHEETS = {
    "MxDisplayPortBFHDFont": (36, 54, 16, 10),
    "MxDisplayPortBFAutoFont": (44, 66, 16, 10),
    "MxDisplayPortINAVHDFont": (36, 54, 16, 32),
    "MxDisplayPortINAVAutoFont": (44, 66, 16, 32),
}
BASELINE = {54: 42, 66: 51}           # measured on the stock sheets
TEXT_LO, TEXT_HI = 0x20, 0x5F
TEXT = set(range(TEXT_LO, TEXT_HI + 1))   # ASCII slots (uppercase only, as in the stock sheets)
# In INAV's set these codes are symbols, not punctuation: draw those text slots from the TTF.
INAV_NOT_TEXT = {0x22, 0x24, 0x27}

# DJI OSD symbol code -> INAV 24x36 code, by meaning (INAV's io/dji_osd_symbols.h names).
DJI_TO_INAV = {
    0x01: 0x01, 0x04: 0x95, 0x05: 0x0A, 0x06: 0x1F, 0x07: 0x99, 0x08: 0x0B,
    0x0C: 0x82, 0x0D: 0x96, 0x0E: 0x97, 0x0F: 0x74, 0x10: 0xFE, 0x11: 0x10,
    0x12: 0x8B, 0x13: 0x17, 0x14: 0xAE, 0x15: 0xB0,
    0x18: 0xC8, 0x19: 0xC9, 0x1A: 0xCA, 0x1B: 0xCB, 0x1C: 0x1D, 0x1D: 0x1E,
    0x1E: 0x08, 0x1F: 0x09,
    0x57: 0x71, 0x71: 0x75, 0x75: 0x15, 0x76: 0x16,
    0x7A: 0xC2, 0x7B: 0x02, 0x7D: 0x83, 0x7E: 0x84, 0x7F: 0x76,
    0x89: 0x03, 0x98: 0x04, 0x99: 0x8D, 0x9A: 0x6A,
    0x9B: 0x9E, 0x9C: 0x9F, 0x9D: 0x91, 0x9E: 0x90, 0x9F: 0x8F,
}
for _i in range(7):                   # battery ladder, same order in both sets
    DJI_TO_INAV[0x90 + _i] = 0x63 + _i

# the reverse, for art that is BF-coded but has to fill an INAV-coded sheet (lowest code wins)
INAV_TO_DJI = {}
for _dji, _inav in sorted(DJI_TO_INAV.items()):
    INAV_TO_DJI.setdefault(_inav, _dji)


# ---- EW LZW (inverse of EwDecompress) ---------------------------------------

def lzw_encode(data: bytes) -> bytes:
    """GIF-style LZW over 32-bit little-endian words, LSB first, 9..12-bit codes.

    Code widths follow the *decoder's* schedule (it adds its table entry one code later than the
    encoder), which is what EwDecompress expects; when the dictionary fills, a CLEAR is emitted.
    """
    out = []
    width, dec_free, prev = 9, 0x102, False
    table = {bytes([i]): i for i in range(256)}
    nxt = 0x102

    def emit(code):
        nonlocal width, dec_free, prev
        out.append((code, width))
        if prev and dec_free < 4096:
            dec_free += 1
            if dec_free == 1 << width and width < 12:
                width += 1
        prev = True

    def clear():
        nonlocal table, nxt, width, dec_free, prev
        emit(0x100)
        table = {bytes([i]): i for i in range(256)}
        nxt, width, dec_free, prev = 0x102, 9, 0x102, False

    clear()
    cur = b""
    for byte in data:
        nxt_seq = cur + bytes([byte])
        if nxt_seq in table:
            cur = nxt_seq
            continue
        emit(table[cur])
        if nxt < 4096:
            table[nxt_seq] = nxt
            nxt += 1
        else:
            clear()
        cur = bytes([byte])
    if cur:
        emit(table[cur])
    emit(0x101)

    bits = nbits = 0
    words = []
    for code, w in out:
        bits |= code << nbits
        nbits += w
        while nbits >= 32:
            words.append(bits & 0xFFFFFFFF)
            bits >>= 32
            nbits -= 32
    if nbits:
        words.append(bits & 0xFFFFFFFF)
    return struct.pack("<%dI" % len(words), *words)


def lzw_decode(stream: bytes, expect: int) -> bytes:
    words = struct.unpack("<%dI" % (len(stream) // 4), stream[: len(stream) // 4 * 4])
    nbits, pos = len(words) * 32, 0

    def code(n):
        nonlocal pos
        if pos + n > nbits:
            return None
        v = 0
        for i in range(n):
            v |= ((words[(pos + i) >> 5] >> ((pos + i) & 31)) & 1) << i
        pos += n
        return v

    out = bytearray()
    table = [bytes([i]) for i in range(256)] + [b"", b""]
    free, width, prev = 0x102, 9, None
    while len(out) < expect:
        c = code(width)
        if c is None or c == 0x101:
            break
        if c == 0x100:
            table, free, width, prev = table[:0x102], 0x102, 9, None
            continue
        if c < free:
            entry = table[c]
        elif c == free and prev is not None:
            entry = prev + prev[:1]
        else:
            raise ValueError("bad code %#x (free %#x)" % (c, free))
        out += entry
        if prev is not None and free < 4096:
            table.append(prev + entry[:1])
            free += 1
            if free == 1 << width and width < 12:
                width += 1
        prev = entry
    return bytes(out[:expect])


# ---- glyph sources ----------------------------------------------------------
#
# A set describes its own art: `cell` is (w, h, baseline row) of one cell, `cap` the ink height of
# an uppercase letter, and `glyph(code)` returns that cell as RGBA. The sheets ask for the cap DJI
# draws (CAPS), so text is the same optical size as stock on both canvases.

class Inav:
    """INAV's digital OSD set: one PNG per code, antialiased.

    inav-configurator ships the same set at three sizes, 12x18, 24x36 and **36x54** - and 36x54
    is exactly the HD cell, so pass the set's parent directory and the largest size is used at
    1:1 for the HD sheets (no resampling at all, which is what made the first packs blurry: the
    24x36 art upscaled by 1.18). The Auto cell (44x66) is 1.222x, the same step stock uses.
    """

    smooth = True                    # antialiased art: resample when it is not 1:1
    text_symbols = INAV_NOT_TEXT     # slots where this set has a symbol, not punctuation

    def __init__(self, directory: Path, target: int = 36):
        # a set directory (".../default") holds 12x18/24x36/36x54; a size directory holds the PNGs
        sizes = {p.name for p in directory.iterdir() if p.is_dir()}
        pick = [d for d in ("36x54", "24x36", "12x18") if d in sizes]
        if pick:
            self.dir = directory / pick[0]
            w, h = (int(x) for x in pick[0].split("x"))
        else:
            self.dir = directory
            w, h = self._measure(directory, target)
        self.cell = (w, h, self._baseline())

    def _measure(self, directory: Path, target: int) -> tuple:
        """The art's cell size: the most common PNG size in the directory."""
        sizes = {}
        for p in sorted(directory.glob("*.png"))[:64]:
            sizes[Image.open(p).size] = sizes.get(Image.open(p).size, 0) + 1
        if not sizes:
            raise SystemExit(f"{directory}: no glyph PNGs")
        best = max(sizes, key=sizes.get)
        return best

    def _baseline(self) -> int:
        """Last ink row of a baseline glyph, measured on '.' (it rests on the baseline)."""
        img = self.glyph(0x2E)
        box = img.getchannel("A").point(lambda v: 255 if v > 60 else 0).getbbox() if img else None
        return box[3] - 1 if box else int(self.cell[1] * 5 / 6)

    def scale_for(self, cw: int, target_cap: float):
        return cw / self.cell[0]         # 1.0 for HD, 1.222 for Auto

    def code_for(self, code: int, inav_coded: bool):
        if inav_coded:
            return code
        return code if code in TEXT else DJI_TO_INAV.get(code)

    def glyph(self, code: int):
        p = self.dir / f"{code:03d}.png"
        return Image.open(p).convert("RGBA") if p.exists() else None


class Bf:
    """Betaflight's MAX7456 set: 12x18 per glyph, two bits per pixel, 9 px cap.

    The .mcm file (betaflight-configurator resources/osd/1/<font>.mcm) is text: a "MAX7456" line,
    then 256 x 64 lines of eight '0'/'1', each line one byte = four 2-bit pixels left to right.
    The first 54 bytes of a character are its 18 rows of 12 pixels, the last ten are padding; the
    value 2 is white, 0 black, 1 and 3 transparent.

    Codes are Betaflight's own - the map the DJI BF atlas uses - so a BF-coded sheet takes this
    art 1:1, including the symbols INAV has no counterpart for (the nine artificial-horizon bars,
    the progress-bar pieces, the sixteen arrows).
    """

    cell = (12, 18, 12)
    cap = 9
    smooth = False                   # 1-bit pixel art: integer upscale, never resample
    text_symbols = frozenset()       # 0x24 is BF's own "max" symbol; 1:1 either way
    LINES, BYTES = 64, 54            # per character: file lines, bytes carrying pixels

    def __init__(self, path: Path):
        lines = Path(path).read_text().splitlines()
        if lines and lines[0].strip() == "MAX7456":
            lines = lines[1:]
        lines = [ln.strip() for ln in lines if ln.strip()]
        if len(lines) != 256 * self.LINES or any(len(ln) != 8 or set(ln) - set("01")
                                                for ln in lines):
            raise SystemExit(f"{path}: not a MAX7456 .mcm font (256 x 64 lines of 8 bits)")
        self.lines = lines
        self.cache = {}

    def scale_for(self, cw: int, target_cap: float):
        # 1-bit art: an integer factor, and the art cell has to fit the sheet cell - 12 x 3 = 36,
        # which is exactly HD's width, so both canvases get 3x (cap 24 against stock's 28 / 34).
        return max(1, cw // self.cell[0])

    def code_for(self, code: int, inav_coded: bool):
        if not inav_coded:
            return code
        return code if code in TEXT else INAV_TO_DJI.get(code)

    def glyph(self, code: int):
        if not 0 <= code < 256:
            return None
        if code in self.cache:
            return self.cache[code]
        cw, ch, _ = self.cell
        levels = []
        for line in self.lines[code * self.LINES: code * self.LINES + self.BYTES]:
            v = int(line, 2)
            levels += [(v >> (6 - 2 * i)) & 3 for i in range(4)]      # leftmost pair is the top
        mask = Image.new("L", (cw, ch))
        mask.putdata([255 if v == 2 else 0 for v in levels])
        white = Image.new("L", (cw, ch), 255)
        img = Image.merge("RGBA", (white, white, white, mask))
        self.cache[code] = img
        return img


class Ttf:
    """ASCII from a TTF (sized so the widest character still fits the cell), symbols from a set."""

    cell = None                      # rasterised per sheet, so no art cell to honour
    smooth = True

    def __init__(self, path: Path, fallback):
        self.path = path
        self.fallback = fallback
        self.cap = 0
        self.font = None

    def prepare(self, target_cap: float, max_w: int):
        """Pick the size once per sheet: cap close to the stock one, widest glyph inside the cell."""
        self.cap = target_cap
        px = max(6, round(target_cap / 0.72))
        f = ImageFont.truetype(str(self.path), px)
        widest = max(f.getlength(chr(c)) for c in TEXT if 0x21 <= c <= 0x7E)
        if widest > max_w:
            px = max(6, int(px * max_w / widest))
        self.font = ImageFont.truetype(str(self.path), px)

    def glyph(self, code: int, cap: float):
        if code in TEXT and 0x21 <= code <= 0x7E:
            if not self._missing(code):
                d = ImageDraw.Draw(Image.new("L", (1, 1)))
                b = d.textbbox((0, 0), chr(code), font=self.font, anchor="ls")
                if b[2] > b[0] and b[3] > b[1]:
                    asc, desc = -b[1], max(0, b[3])     # ink above and below the baseline
                    mask = Image.new("L", (b[2] - b[0], max(1, asc + desc)), 0)
                    ImageDraw.Draw(mask).text((-b[0], asc), chr(code), font=self.font, fill=255,
                                              anchor="ls")
                    white = Image.new("L", mask.size, 255)
                    img = Image.merge("RGBA", (white, white, white, mask))
                    img.info["baseline"] = asc          # its row, for place()
                    return img
        return self.fallback.glyph(code)

    def _mask(self, ch: str):
        d = ImageDraw.Draw(Image.new("L", (1, 1)))
        b = d.textbbox((0, 0), ch, font=self.font, anchor="ls")
        if b[2] <= b[0] or b[3] <= b[1]:
            return None
        mask = Image.new("L", (b[2] - b[0], b[3] - b[1]), 0)
        ImageDraw.Draw(mask).text((-b[0], -b[1]), ch, font=self.font, fill=255, anchor="ls")
        return mask

    def _missing(self, code: int) -> bool:
        """Pillow draws the font's .notdef for a character it does not have. Some fonts' .notdef is
        a small mark, not empty, so compare the mask with one the font cannot contain - that keeps
        a missing glyph from being stored as an invisible speck (tgl.31034 has no '%')."""
        a = self._mask(chr(code))
        if a is None:
            return True
        n = self._mask("\ue000")
        return n is not None and a.size == n.size and a.tobytes() == n.tobytes()


# ---- sheet composition ------------------------------------------------------

# Ink height of an uppercase letter in the stock sheets, and the row text rests on: measured on
# them - BF 28/34 px, INAV 26/32 px, baseline 42 / 51 px.
CAPS = {"BF": {54: 28, 66: 34}, "INAV": {54: 32, 66: 39}}


def place(sheet, img, code, cw, ch, src, target_cap):
    """Put one glyph in its cell: art keeps its own side bearings and baseline, text is centred."""
    if img is None:
        return
    r, c = divmod(code, 16)
    x0, y0 = c * cw, r * ch
    if src.cell is None:                      # rasterised text: already at the sheet's size
        if img.getchannel("A").getbbox() is None:
            return
        baseline = img.info.get("baseline", img.height)
        x = x0 + (cw - img.width) // 2
        y = y0 + BASELINE[ch] - baseline
        sheet.alpha_composite(img, (max(x0, x), max(y0, y)))
        return
    aw, ah, base = src.cell
    scale = src.scale_for(cw, target_cap)
    if img.width > aw:                        # a composite glyph: fit the whole thing in a cell
        scale = min(scale, cw / img.width)
    w, h = max(1, round(img.width * scale)), max(1, round(img.height * scale))
    if (w, h) != img.size:
        img = img.resize((w, h), Image.BICUBIC if src.smooth else Image.NEAREST)
    x = x0 + (cw - w) // 2
    y = y0 + BASELINE[ch] - round((base + 1) * scale)
    sheet.alpha_composite(img, (max(x0, x), min(max(y0, y), y0 + ch - h)))


def build(name, sources, ttf, target_cap, layer="all"):
    """One sheet. `layer` keeps only the ASCII cells ("text") or only the symbols ("icons"), which
    is how a typeface and a symbol set stay independent (osd_fonts.c composes them at load).

    A text layer is stored **sparse**: only the four rows that hold codes 0x20-0x5F, so its sheet is
    16 x 4 cells instead of 16 x 10 (BF) or 16 x 32 (INAV) - that is 10-30x less pixel data, and
    the loader knows a 4-row sheet is a text layer.
    """
    cw, ch, cols, rows = SHEETS[name]
    inav_coded = "INAV" in name
    first, nrows = (TEXT_LO, 4) if layer == "text" else (0, rows)
    sheet = Image.new("RGBA", (cw * cols, ch * nrows), (255, 255, 255, 0))
    # a set fills the sheets whose code space it is native to; without it, the other set is mapped
    src = sources["INAV" if inav_coded else "BF"] or sources["BF" if inav_coded else "INAV"]
    for code in range(first, first + 16 * nrows):
        if layer == "icons" and code in TEXT:
            continue
        src_code = src.code_for(code, inav_coded)
        img, owner = None, src
        if code in TEXT:
            # ASCII slots: the TTF when asked for, else the set's own glyph - unless that slot is
            # a symbol in this set (INAV puts one at 0x22/0x24/0x27), which no text slot may take.
            if ttf and code not in src.text_symbols:
                img, owner = ttf.glyph(code, target_cap), ttf
            elif code in src.text_symbols:
                img = ttf.glyph(code, target_cap) if ttf else None
                owner = ttf
            elif src_code is not None:
                img = src.glyph(src_code)
        elif src_code is not None:
            img = src.glyph(src_code)
        place(sheet, img, code - first, cw, ch, owner, target_cap)
    return sheet


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--inav", type=Path,
                    help="INAV digital OSD set (inav-configurator resources/osd/digital/default)")
    ap.add_argument("--bf", type=Path,
                    help="Betaflight .mcm font (betaflight-configurator resources/osd/1/)")
    ap.add_argument("--ttf", type=Path, help="draw the ASCII slots with this font instead")
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--preview", type=Path, help="also write the BF HD sheet as PNG")
    ap.add_argument("--layer", choices=("all", "text", "icons"), default="all",
                    help="all: a complete pack; text/icons: only those cells, for the mod to "
                         "combine a typeface with a symbol set (assets/text-*.dpf, icons-*.dpf)")
    a = ap.parse_args()
    if not a.inav and not a.bf:
        ap.error("give at least one character set: --inav <dir> and/or --bf <font.mcm>")

    sources = {"INAV": Inav(a.inav) if a.inav else None, "BF": Bf(a.bf) if a.bf else None}
    # the TTF takes its symbols from the set native to a sheet, so it needs that lookup only at
    # draw time; give it the INAV set when available, else Betaflight's.
    ttf = Ttf(a.ttf, sources["INAV"] or sources["BF"]) if a.ttf else None

    # a text layer is the same art for both canvases, so it only carries the two BF sheets (the
    # loader falls back to them for the INAV descriptors, whose ASCII cells are the same)
    wanted = [n for n in SHEETS if a.layer != "text" or "BF" in n]
    head = bytearray(b"DPF1" + struct.pack("<HH", 1, len(wanted)))
    body = bytearray()
    off = len(head) + 64 * len(wanted)
    for name in wanted:
        cw, ch, cols, rows = SHEETS[name]
        cap = CAPS["INAV" if "INAV" in name else "BF"][ch]
        if ttf:
            ttf.prepare(cap, cw - 6)
        sheet = build(name, sources, ttf, cap, a.layer)
        rows = sheet.height // ch
        px = bytearray()
        data = sheet.tobytes()                   # RGBA
        # Stock streams are straight alpha (e.g. 239,239,239,221): the engine premultiplies when
        # it decompresses. So inks go in as white with coverage as alpha.
        for i in range(3, len(data), 4):
            px += bytes((255, 255, 255, data[i]))
        stream = lzw_encode(bytes(px))
        if lzw_decode(stream, len(px)) != bytes(px):
            raise SystemExit(f"{name}: LZW round-trip mismatch")
        w, h = sheet.size
        head += name.encode().ljust(32, b"\0")
        head += struct.pack("<HHHHHHI", cw, ch, w, h, cols, rows, off)
        head += b"\0" * (64 - 48)                # header stride is 64 (see osd_fonts.c)
        body += stream
        off += len(stream)
        if a.preview and name == "MxDisplayPortBFHDFont":
            sheet.save(a.preview)
        print(f"    {name:26s} {w}x{h}  {len(stream)} B")

    a.out.parent.mkdir(parents=True, exist_ok=True)
    a.out.write_bytes(bytes(head) + bytes(body))
    print(f"  {a.out}  {len(head) + len(body)} bytes")


if __name__ == "__main__":
    main()

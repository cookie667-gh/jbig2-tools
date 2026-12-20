import ctypes, os, shutil, struct, subprocess, sys, tempfile
import re
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
_IS_WIN = (sys.platform == "win32")
_BDIR = Path(os.environ.get("JBIG2_BUILD_DIR", str(ROOT / "build" / "Release" if _IS_WIN else ROOT / "build")))
DLL = _BDIR / ("jbig2_wic.dll" if _IS_WIN else "libjbig2.so")
TEST_EXE = _BDIR / ("encoder_test.exe" if _IS_WIN else "encoder_test")
CORE_EXE = _BDIR / ("core_test.exe" if _IS_WIN else "core_test")

class Page(ctypes.Structure):
    _fields_ = [
        ("pixels", ctypes.c_void_p), ("width", ctypes.c_uint32),
        ("height", ctypes.c_uint32), ("stride", ctypes.c_uint32),
        ("dpi_x", ctypes.c_double), ("dpi_y", ctypes.c_double),
    ]

lib = ctypes.WinDLL(str(DLL)) if _IS_WIN else ctypes.CDLL(str(DLL))
lib.jbig2_encode_multipage_1bpp.argtypes = [
    ctypes.POINTER(Page), ctypes.c_uint32, ctypes.c_int,
    ctypes.POINTER(ctypes.POINTER(ctypes.c_uint8)), ctypes.POINTER(ctypes.c_size_t),
]
lib.jbig2_free_buffer.argtypes = [ctypes.c_void_p]

def set_black(buf: bytearray, stride: int, x: int, y: int) -> None:
    buf[y * stride + (x >> 3)] &= ~(1 << (7 - (x & 7)))

def draw_glyph_f(buf: bytearray, stride: int, ox: int, oy: int, variant: int) -> None:
    for y in range(13):
        set_black(buf, stride, ox + 0, oy + y)
        set_black(buf, stride, ox + 1, oy + y)
    for x in range(11):
        set_black(buf, stride, ox + x, oy + 0)
        set_black(buf, stride, ox + x, oy + 1)
    for x in range(9):
        set_black(buf, stride, ox + x, oy + 6)
        set_black(buf, stride, ox + x, oy + 7)
    if variant == 0:
        set_black(buf, stride, ox + 11, oy + 1)
        set_black(buf, stride, ox + 0, oy + 13)
    elif variant == 1:
        set_black(buf, stride, ox + 0, oy + 13)
    elif variant == 2:
        set_black(buf, stride, ox + 11, oy + 1)
    elif variant == 4:
        set_black(buf, stride, ox + 11, oy + 1)
        set_black(buf, stride, ox + 12, oy + 1)
        set_black(buf, stride, ox + 0, oy + 13)
        set_black(buf, stride, ox + 0, oy + 14)

def draw_glyph_h(buf: bytearray, stride: int, ox: int, oy: int, noise: bool) -> None:
    for y in range(14):
        for dx in (0, 1, 9, 10):
            set_black(buf, stride, ox + dx, oy + y)
    for x in range(11):
        set_black(buf, stride, ox + x, oy + 6)
        set_black(buf, stride, ox + x, oy + 7)
    if noise:
        set_black(buf, stride, ox + 2, oy + 5)
        set_black(buf, stride, ox + 8, oy + 8)

def make_test_page(w: int, h: int, seed_shift: int) -> tuple[ctypes.Array, Page]:
    stride = (w + 7) // 8
    buf = bytearray([0xFF] * (stride * h))
    for row in range(6):
        y = 24 + row * 40
        for col in range(12):
            x = 24 + col * 28
            if (row + col + seed_shift) % 2 == 0:
                draw_glyph_f(buf, stride, x, y, (row * 12 + col) % 5)
            else:
                draw_glyph_h(buf, stride, x, y, ((row + col) % 3) == 1)
    raw = ctypes.create_string_buffer(bytes(buf), len(buf))
    return raw, Page(ctypes.addressof(raw), w, h, stride, 300.0, 300.0)

def encode(pages: list[Page], flags: int) -> bytes:
    arr = (Page * len(pages))(*pages)
    ptr, sz = ctypes.POINTER(ctypes.c_uint8)(), ctypes.c_size_t(0)
    rc = lib.jbig2_encode_multipage_1bpp(arr, len(pages), flags, ctypes.byref(ptr), ctypes.byref(sz))
    assert rc == 0, f"jbig2_encode_multipage_1bpp fehlgeschlagen: rc={rc}"
    data = ctypes.string_at(ptr, sz.value)
    lib.jbig2_free_buffer(ptr)
    return data

def test_single_page_api(page: Page) -> None:
    for symbol in ("jbig2_encode_1bpp", "jbig2_encode_1bpp_ex"):
        fn = getattr(lib, symbol)
        fn.argtypes = [ctypes.c_void_p, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_uint32,
                       ctypes.c_double, ctypes.c_double, ctypes.c_int,
                       ctypes.POINTER(ctypes.POINTER(ctypes.c_uint8)), ctypes.POINTER(ctypes.c_size_t)]
        ptr, size = ctypes.POINTER(ctypes.c_uint8)(), ctypes.c_size_t()
        assert fn(page.pixels, page.width, page.height, page.stride - 1, page.dpi_x, page.dpi_y,
                  0, ctypes.byref(ptr), ctypes.byref(size)) == -1, symbol
        for flags in (0, 16):
            ptr, size = ctypes.POINTER(ctypes.c_uint8)(), ctypes.c_size_t()
            assert fn(page.pixels, page.width, page.height, page.stride, page.dpi_x, page.dpi_y,
                      flags, ctypes.byref(ptr), ctypes.byref(size)) == 0, symbol
            try:
                assert ctypes.string_at(ptr, size.value) == encode([page], flags), symbol
            finally:
                lib.jbig2_free_buffer(ptr)

def parse_segments(data: bytes) -> list[tuple[int, int, int]]:
    pos = 13
    segs = []
    while pos + 11 <= len(data):
        seg_num = struct.unpack_from(">I", data, pos)[0]; pos += 4
        flags = data[pos]; pos += 1
        seg_type = flags & 0x3F
        ref_cnt = data[pos] >> 5; pos += 1
        ref_sz = 1 if seg_num <= 256 else (2 if seg_num <= 65536 else 4)
        pos += ref_cnt * ref_sz
        page = struct.unpack_from(">I", data, pos)[0] if (flags & 0x40) else data[pos]
        pos += 4 if (flags & 0x40) else 1
        dlen = struct.unpack_from(">I", data, pos)[0]; pos += 4
        pos += dlen
        segs.append((seg_type, page, dlen))
    return segs

def compare_check(ref_data: bytes, test_data: bytes, label: str) -> None:
    with tempfile.TemporaryDirectory() as td:
        p_ref, p_tst = Path(td) / "ref.jb2", Path(td) / "tst.jb2"
        p_ref.write_bytes(ref_data)
        p_tst.write_bytes(test_data)
        r = subprocess.run([str(TEST_EXE), "--compare", str(p_ref), str(p_tst)], capture_output=True, text=True)
        assert r.returncode == 0, f"{label}: encoder_test rc={r.returncode}\n{r.stdout}\n{r.stderr}"
        assert "0 Bit" in r.stdout, f"{label}: Bit-Abweichung!\n{r.stdout}"

def test_adam7_png() -> None:
    from PIL import Image, ImageChops

    def chunk(tag: bytes, data: bytes) -> bytes:
        return struct.pack('>I', len(data)) + tag + data + struct.pack('>I', zlib.crc32(tag + data))

    passes = ((0, 0, 8, 8), (4, 0, 8, 8), (0, 4, 4, 8), (2, 0, 4, 4),
              (0, 2, 2, 4), (1, 0, 2, 2), (0, 1, 1, 2))
    cli = DLL.parent / ("jbig2-cli.exe" if _IS_WIN else "jbig2-cli")
    with tempfile.TemporaryDirectory() as td:
        path = Path(td)
        for width, height, indexed in ((1, 1, False), (1, 9, True), (13, 19, False), (13, 19, True)):
            expected = Image.new('1', (width, height))
            expected.putdata([255 * ((x + 3 * y + x * y) % 7 < 3)
                              for y in range(height) for x in range(width)])
            scanlines = bytearray()
            for start_x, start_y, step_x, step_y in passes:
                xs = range(start_x, width, step_x)
                if not xs:
                    continue
                previous = bytes((len(xs) + 7) // 8)
                for i, y in enumerate(range(start_y, height, step_y)):
                    row = bytearray(len(previous))
                    for j, x in enumerate(xs):
                        white = expected.getpixel((x, y)) != 0
                        if white != indexed:
                            row[j // 8] |= 0x80 >> (j % 8)
                    if i % 2:
                        scanlines.append(2)  # Up restarts with each pass.
                        scanlines.extend((a - b) & 255 for a, b in zip(row, previous))
                    else:
                        scanlines.append(0)
                        scanlines.extend(row)
                    previous = row
            data = zlib.compress(scanlines)
            header = struct.pack('>IIBBBBB', width, height, 1, 3 if indexed else 0, 0, 0, 1)
            source = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', header)
            if indexed:
                source += chunk(b'PLTE', bytes(6)) + chunk(b'tRNS', b'\x00\xff')
            source += chunk(b'IDAT', data[:5]) + chunk(b'IDAT', data[5:]) + chunk(b'IEND', b'')
            (path / 'source.png').write_bytes(source)
            subprocess.run([cli, path / 'source.png', '-o', path / 'image.jb2'], check=True)
            subprocess.run([cli, 'decode', path / 'image.jb2', path / 'actual.png'], check=True)
            with Image.open(path / 'actual.png') as actual:
                assert actual.size == expected.size and ImageChops.difference(actual, expected).getbbox() is None
    print('[OK] Adam7 grayscale and indexed 1-bit PNGs, split IDAT and empty passes')


def test_cli_image_input() -> None:
    from PIL import Image, ImageChops, ImageDraw

    cli = DLL.parent / ("jbig2-cli.exe" if _IS_WIN else "jbig2-cli")
    rasterizer = shutil.which("pdftoppm")
    with tempfile.TemporaryDirectory() as td:
        path = Path(td)
        source = path / "scan.png"
        image = Image.new("1", (400, 300), 255)
        ImageDraw.Draw(image).rectangle((80, 72, 179, 179), fill=0)
        image.save(source)

        subprocess.run([cli, source], check=True)
        output = source.with_suffix(".jb2")
        decoded = path / "decoded.PNG"
        subprocess.run([cli, "decode", output, decoded], check=True)
        assert decoded.stat().st_size < len(image.tobytes()), "Expected compressed 1-bit PNG"
        with Image.open(decoded) as actual:
            assert actual.mode == "1" and actual.size == image.size
            assert ImageChops.difference(actual.convert("L"), image.convert("L")).getbbox() is None

        thumbnail = path / "thumbnail.png"
        subprocess.run([cli, "thumb", output, thumbnail, "200"], check=True)
        with Image.open(thumbnail) as actual:
            assert actual.mode == "L" and actual.size == (200, 150)
            assert actual.getpixel((0, 0)) == 255 and actual.getpixel((52, 52)) == 0
            assert thumbnail.stat().st_size < len(actual.tobytes()), "Expected compressed thumbnail PNG"

        temp_preview = path / "thumbnail.tmp"
        subprocess.run([cli, "thumb", output, temp_preview, "200", "--format", "png"], check=True)
        assert temp_preview.read_bytes() == thumbnail.read_bytes()

        decoded_pbm = path / "decoded.PBM"
        subprocess.run([cli, "decode", output, decoded_pbm], check=True)
        assert decoded_pbm.read_bytes().startswith(b"P4\n")

        for name in ("target.jpg", "target"):
            invalid = path / name
            for args, message in (
                ([source, "-o", invalid], "Expected a .jb2, .jbig2 or .pdf"),
                (["encode", source, "-o", invalid], "Expected a .jb2, .jbig2 or .pdf"),
                (["decode", output, invalid], "Expected a .png or .pbm"),
                (["thumb", output, invalid, "200"], "Expected a .png"),
            ):
                result = subprocess.run([cli, *args], capture_output=True, text=True)
                assert result.returncode == 1 and message in result.stderr, result.stderr
                assert not invalid.exists()
                invalid.write_bytes(b"existing file")
                result = subprocess.run([cli, *args], capture_output=True, text=True)
                assert result.returncode == 1 and invalid.read_bytes() == b"existing file"
                invalid.unlink()

        indexed_source = path / "indexed.png"
        indexed = Image.new("P", (13, 9), 0)
        indexed.putpalette([255, 255, 255, 0, 0, 0])
        indexed.paste(1, (4, 2, 13, 7))
        indexed.save(indexed_source, bits=1)
        multipage = path / "multipage.jb2"
        subprocess.run([cli, source, indexed_source, "-o", multipage], check=True)
        for options in ([], ["--verify"]):
            info = subprocess.run([cli, "info", multipage, *options], check=True, capture_output=True, text=True)
            assert "Pages: 2" in info.stdout and "Page 1: 400x300" in info.stdout
            assert "Page 2: 13x9" in info.stdout
        subprocess.run([cli, "decode", multipage, decoded, "--page", "2"], check=True)
        with Image.open(decoded) as actual:
            assert actual.size == indexed.size
            assert ImageChops.difference(actual.convert("L"), indexed.convert("L")).getbbox() is None

        extracted_pdf = path / "from-jbig2.pdf"
        selected_pdf = path / "selected.pdf"
        subprocess.run([cli, multipage, extracted_pdf], check=True)
        subprocess.run([cli, multipage, selected_pdf, "--page", "2"], check=True)
        actual_pdf = selected_pdf.read_bytes()
        subprocess.run([cli, "decode", multipage, selected_pdf, "--page", "2"], check=True)
        assert actual_pdf == selected_pdf.read_bytes()
        for invalid in ("0", "-1", "3", "2x", "4294967296"):
            for args in ([multipage, selected_pdf], ["decode", multipage, selected_pdf]):
                result = subprocess.run([cli, *args, "--page", invalid], capture_output=True, text=True)
                assert result.returncode != 0 and selected_pdf.read_bytes() == actual_pdf
        assert b"/Count 2" in extracted_pdf.read_bytes()
        assert b"/Count 1" in selected_pdf.read_bytes()
        tiny = path / "tiny.pbm"
        tiny.write_bytes(b"P4\n1 1\n\x80")
        tiny_jb2, tiny_pdf = path / "tiny.jb2", path / "tiny.pdf"
        subprocess.run([cli, tiny, "--dpi", "100000", "-o", tiny_jb2], check=True)
        subprocess.run([cli, tiny_jb2, tiny_pdf], check=True)
        tiny_data = tiny_pdf.read_bytes()
        media_box = re.search(rb"/MediaBox \[0 0 ([0-9.]+) ([0-9.]+)\]", tiny_data)
        assert media_box and all(abs(float(size) - 0.00072) < 1e-8 for size in media_box.groups())
        assert b"/Width 1 /Height 1" in tiny_data
        extractor = shutil.which("pdfimages")
        if extractor:
            for document, expected in ((extracted_pdf, [image, indexed]), (selected_pdf, [indexed])):
                prefix = path / document.stem
                subprocess.run([extractor, "-png", document, prefix], check=True)
                extracted = sorted(path.glob(f"{prefix.name}-*.png"))
                assert len(extracted) == len(expected)
                for page, source_page in zip(extracted, expected):
                    with Image.open(page) as actual:
                        assert actual.size == source_page.size
                        assert ImageChops.difference(actual.convert("L"), source_page.convert("L")).getbbox() is None

        pdf = path / "scan.pdf"
        subprocess.run([cli, source, pdf, "--fast"], check=True)
        if rasterizer:
            rendered_pdf = subprocess.run([rasterizer, "-r", "300", "-gray", "-singlefile", pdf, path / "pdf"],
                                          check=True, capture_output=True)
            assert b"Unknown segment type" not in rendered_pdf.stderr, rendered_pdf.stderr
            with Image.open(path / "pdf.pgm") as rendered:
                assert rendered.getpixel((20, 20)) == 255, "PDF background must be white"
                assert rendered.getpixel((120, 120)) == 0, "PDF foreground must be black"

        from_pipe = path / "pipe.JBIG2"
        pbm = b"P4\n400 300\n" + bytes(byte ^ 0xFF for byte in image.tobytes())
        subprocess.run([cli, "encode", "-", "-o", from_pipe], input=pbm, check=True)
        assert from_pipe.read_bytes() == output.read_bytes()
    print("[OK] CLI 1-bit PNG input, output formats, JBIG2/PDF conversions and PBM pipe")

def main() -> int:
    subprocess.run([TEST_EXE, "--worker-error"], check=True)
    print("[OK] Worker failure propagates after joining the group")
    raw0, pg0 = make_test_page(400, 300, 0)
    test_single_page_api(pg0)
    gen1 = encode([pg0], 16)
    sym1 = encode([pg0], 2)
    assert encode([pg0], 0) == sym1, "Single-Page Default (flags=0) nicht balanced"
    compare_check(gen1, gen1, "Single-Page Generic")
    compare_check(gen1, sym1, "Single-Page Symbol vs Generic")
    assert len(sym1) < len(gen1), f"Symbol ({len(sym1)} B) nicht kleiner als Generic ({len(gen1)} B)"
    print(f"[OK] Single-Page: Generic={len(gen1)} B | Symbol={len(sym1)} B ({(len(sym1)-len(gen1))/len(gen1)*100:+.1f}%) | 0 Bit vs Generic")

    raws, pgs = [], []
    for i in range(3):
        r, p = make_test_page(400, 300, i)
        raws.append(r); pgs.append(p)
    mgen = encode(pgs, 16)
    msym = encode(pgs, 2)
    assert encode(pgs, 0) == msym, "Multi-Page Default (flags=0) nicht balanced"
    segs = parse_segments(msym)
    assert any(t == 0 and p == 0 for t, p, _ in segs), f"Kein globales Segment 0 (Page=0): {segs}"
    text_pages = {p for t, p, _ in segs if t == 7}
    assert text_pages == {1, 2, 3}, f"Erwartete Text-Regionen auf Seiten 1..3, erhalten: {text_pages}"
    assert len(msym) < len(mgen), f"Multi-Page Symbol ({len(msym)} B) nicht kleiner als Generic ({len(mgen)} B)"
    compare_check(mgen, msym, "Multi-Page Global-Dict vs Generic")
    print(f"[OK] Multi-Page (3 Seiten): Generic={len(mgen)} B | Symbol={len(msym)} B ({(len(msym)-len(mgen))/len(mgen)*100:+.1f}%) | Global-Dict OK | 0 Bit (alle 3 Seiten)")

    ls1 = encode([pg0], 6)
    assert len(ls1) < len(sym1), f'LossySafe ({len(ls1)} B) nicht kleiner als Lossless ({len(sym1)} B)'
    with tempfile.TemporaryDirectory() as td:
        pj, pr = Path(td) / 'ls1.jb2', Path(td) / 'ls1.raw'
        pj.write_bytes(ls1)
        r = subprocess.run([str(CORE_EXE), str(pj), str(pr)], capture_output=True, text=True)
        assert r.returncode == 0, f'LossySafe Single-Page core_test rc={r.returncode}'
        aa, bb = bytes(raw0), pr.read_bytes()
        w, h, st = pg0.width, pg0.height, pg0.stride
        rm = ((1 << w) - 1) << (st * 8 - w)
        xs = [(int.from_bytes(aa[y*st:(y+1)*st], 'big') ^ int.from_bytes(bb[y*st:(y+1)*st], 'big')) & rm for y in range(h)]
        h2 = [x & (x >> 1) for x in xs]
        dpx = sum(x.bit_count() for x in xs)
        b2 = sum((h2[y] & h2[y-1]).bit_count() for y in range(1, h))
        assert b2 == 0, f'LossySafe 2x2-Fehlerbloecke gefunden: {b2}'
    print(f'[OK] Single-Page LossySafe: {len(ls1)} B ({(len(ls1)-len(gen1))/len(gen1)*100:+.1f}% vs Gen, {(len(ls1)-len(sym1))/len(sym1)*100:+.1f}% vs LL) | Diff={dpx} px | 2x2-Blk=0')

    mls = encode(pgs, 6)
    lsegs = parse_segments(mls)
    assert any(t == 0 and p == 0 for t, p, _ in lsegs), f'LossySafe: Kein globales Segment 0: {lsegs}'
    assert {p for t, p, _ in lsegs if t == 7} == {1, 2, 3}, 'LossySafe: Text-Regionen fehlen'
    assert len(mls) < len(msym), f'Multi-Page LossySafe ({len(mls)} B) nicht kleiner als Lossless ({len(msym)} B)'
    with tempfile.TemporaryDirectory() as td:
        pj = Path(td) / 'mls.jb2'
        pj.write_bytes(mls)
        r = subprocess.run([str(CORE_EXE), str(pj)], capture_output=True, text=True)
        assert r.returncode == 0, f'LossySafe Multi-Page core_test rc={r.returncode}'
    print(f'[OK] Multi-Page LossySafe (3 Seiten): {len(mls)} B ({(len(mls)-len(mgen))/len(mgen)*100:+.1f}% vs Gen, {(len(mls)-len(msym))/len(msym)*100:+.1f}% vs LL) | Global-Dict OK')

    class PdfOut(ctypes.Structure):
        _fields_ = [('gb', ctypes.c_void_p), ('gs', ctypes.c_size_t), ('n', ctypes.c_uint32), ('pb', ctypes.POINTER(ctypes.c_void_p)), ('ps', ctypes.POINTER(ctypes.c_size_t))]
    lib.jbig2_encode_pdf_1bpp.argtypes = [ctypes.POINTER(Page), ctypes.c_uint32, ctypes.c_int, ctypes.POINTER(PdfOut)]
    lib.jbig2_free_pdf_output.argtypes = [ctypes.POINTER(PdfOut)]
    arr3 = (Page * len(pgs))(*pgs)
    po = PdfOut()
    assert lib.jbig2_encode_pdf_1bpp(arr3, len(pgs), 2, ctypes.byref(po)) == 0
    gbytes = ctypes.string_at(po.gb, po.gs) if po.gs else b''
    pbytes = [ctypes.string_at(po.pb[i], po.ps[i]) for i in range(po.n)]
    lib.jbig2_free_pdf_output(ctypes.byref(po))
    assert len(gbytes) > 0 and len(pbytes) == 3, 'PDF Lossless: Globals/Pages ungueltig'
    hdr = bytes([0x97, 0x4A, 0x42, 0x32, 0x0D, 0x0A, 0x1A, 0x0A, 0x01, 0, 0, 0, 1])
    eof = bytes([0, 0, 0, 99, 51, 0, 0, 0, 0, 0, 0])
    for i in range(3):
        compare_check(encode([pgs[i]], 0), hdr + gbytes + pbytes[i] + eof, f'PDF Page {i+1}')
    po6 = PdfOut()
    assert lib.jbig2_encode_pdf_1bpp(arr3, len(pgs), 6, ctypes.byref(po6)) == 0
    p6_tot = po6.gs + sum(po6.ps[i] for i in range(po6.n))
    lib.jbig2_free_pdf_output(ctypes.byref(po6))
    assert p6_tot < len(gbytes) + sum(len(x) for x in pbytes), 'PDF LossySafe nicht kleiner als Lossless'
    print(f'[OK] PDF-Export (3 Seiten): Globals={len(gbytes)} B | LL={len(gbytes)+sum(len(x) for x in pbytes)} B (0 Bit) | LS={p6_tot} B')
    test_cli_image_input()
    test_adam7_png()
    test_halftone()
    test_cli_rejected_inputs()
    if _IS_WIN:
        subprocess.run([DLL.parent / "wic_roundtrip_test.exe", "--frame-commit", DLL.resolve()], check=True)
        print("[OK] WIC frame roundtrip, profile validation, commit conflict and encoder reuse")
    return 0

def test_halftone() -> None:
    from PIL import Image

    bayer = [0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5]
    im = Image.new("1", (256, 256), 1)
    px = im.load()
    for gy in range(0, 256, 4):
        for gx in range(0, 256, 4):
            lvl = int(((gx + gy) / 512) * 16)
            for dy in range(4):
                for dx in range(4):
                    px[gx + dx, gy + dy] = 0 if bayer[dy * 4 + dx] < lvl else 1

    raw = im.tobytes()
    buf = ctypes.create_string_buffer(raw, len(raw))
    page = Page(ctypes.addressof(buf), 256, 256, 32, 300.0, 300.0)
    gb, hb = encode([page], 16), encode([page], 8)
    assert len(hb) < len(gb) * 0.5, f"Halftone zu gross: {len(hb)} vs {len(gb)}"
    with tempfile.TemporaryDirectory() as td:
        fg, fh = Path(td) / "g.jb2", Path(td) / "h.jb2"
        fg.write_bytes(gb)
        fh.write_bytes(hb)
        r = subprocess.run([str(TEST_EXE), "--compare", str(fg), str(fh)],
                           capture_output=True, text=True, check=True)
        assert "0 Bit" in r.stdout, r.stdout
    print(f"[OK] Halftone (4x4): Generic={len(gb)} B | Halftone={len(hb)} B "
          f"({(len(hb)-len(gb))/len(gb)*100:+.1f}%) | 0 Bit")


def test_cli_rejected_inputs() -> None:
    cli = DLL.parent / ("jbig2-cli.exe" if _IS_WIN else "jbig2-cli")
    with tempfile.TemporaryDirectory() as td:
        path = Path(td) / "input.jb2"
        for data in (b"", b"This is not a JBIG2 file.", b"\x97JB2\r\n\x1a\n"):
            path.write_bytes(data)
            result = subprocess.run([cli, "info", path], capture_output=True)
            assert result.returncode in (2, 3), result.stderr
    version = subprocess.run([cli, "--version"], check=True, capture_output=True, text=True)
    assert "jbig2-tools" in version.stdout
    print("[OK] CLI rejects empty files, foreign formats and incomplete headers")


if __name__ == "__main__":
    sys.exit(main())

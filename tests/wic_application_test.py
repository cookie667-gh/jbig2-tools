import os
import subprocess
import tempfile
from pathlib import Path

from PIL import Image, ImageChops, ImageDraw

from ci_selftest import make_test_page


def test_profiles(build: Path, temp: Path) -> None:
    cli = build / "jbig2-cli.exe"
    roundtrip = build / "wic_roundtrip_test.exe"
    text = temp / "text.png"
    cells = temp / "cells.png"
    raw, page = make_test_page(400, 300, 0)
    Image.frombytes("1", (page.width, page.height), raw.raw).save(text)
    halftone = Image.new("1", (256, 256))
    bayer = (0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5)
    halftone.putdata([
        255 if bayer[(y % 4) * 4 + x % 4] >= ((x // 4) + (y // 4)) // 8 else 0
        for y in range(256) for x in range(256)
    ])
    halftone.save(cells)
    for source in (text, cells):
        subprocess.run([cli, source], check=True)

    text_results = set()
    for name, flags, source in (("balanced", "0", text), ("fast", "16", text),
                                ("lossy-safe", "6", text), ("halftone", "8", cells)):
        expected = temp / f"cli-{name}.jb2"
        actual = temp / f"wic-{name}.jb2"
        subprocess.run([cli, source, source, "-o", expected, "--profile", name], check=True)
        subprocess.run([roundtrip, source.with_suffix(".jb2"), actual, flags], check=True)
        assert actual.read_bytes() == expected.read_bytes(), name
        if source == text:
            text_results.add(expected.read_bytes())
        else:
            generic = temp / "cli-cells-generic.jb2"
            subprocess.run([cli, cells, cells, "-o", generic, "--fast"], check=True)
            assert expected.stat().st_size < generic.stat().st_size
    assert len(text_results) == 3, "Text fixture must exercise three distinct profile outputs"
    print("[OK] Registered WIC: all four profiles match CLI bytes and the second frame inherits")


def main() -> None:
    root = Path(__file__).resolve().parent.parent
    build = Path(os.environ.get("JBIG2_BUILD_DIR", root / "build" / "Release")).resolve()
    cli = build / "jbig2-cli.exe"
    codec = build / "jbig2_wic.dll"
    regsvr32 = Path(os.environ["SystemRoot"]) / "System32" / "regsvr32.exe"

    with tempfile.TemporaryDirectory() as d:
        temp = Path(d)
        source = temp / "source.png"
        original = Image.new("1", (403, 300), 255)
        draw = ImageDraw.Draw(original)
        draw.rectangle((50, 60, 170, 190), fill=0)
        draw.line((2, 4, 385, 252), fill=0, width=3)
        original.save(source)
        jb2 = source.with_suffix(".jb2")
        decoded = temp / "wic.png"
        roundtrip = temp / "roundtrip.jb2"

        subprocess.run([cli, source], check=True)
        try:
            subprocess.run([regsvr32, "/s", codec], check=True)
            subprocess.run([build / "wic_roundtrip_test.exe", "--source-formats"], check=True)
            print("[OK] Registered WIC: BlackWhite and both opaque palette orders preserve pixels; RGB, grayscale and invalid palettes are rejected")
            subprocess.run([build / "wic_smoke_test.exe", jb2, decoded], check=True)
            with Image.open(decoded) as output:
                assert output.size == original.size
                assert ImageChops.difference(output.convert("L"), original.convert("L")).getbbox() is None
            subprocess.run([build / "wic_roundtrip_test.exe", jb2, roundtrip], check=True)
            subprocess.run([cli, "info", roundtrip, "--verify"], check=True)
            for page in (0, 1):
                page_file = temp / f"roundtrip-{page}.png"
                subprocess.run([cli, "decode", roundtrip, page_file, "--page", str(page + 1)], check=True)
                with Image.open(page_file) as output:
                    assert output.size == original.size
                    assert ImageChops.difference(output.convert("L"), original.convert("L")).getbbox() is None
            test_profiles(build, temp)
        finally:
            subprocess.run([regsvr32, "/s", "/u", codec], check=True)
    print("[OK] Registered WIC: CLI JBIG2 -> Windows WIC PNG and two-page WIC -> CLI roundtrip")


if __name__ == "__main__":
    main()

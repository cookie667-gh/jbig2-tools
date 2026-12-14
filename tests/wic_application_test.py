import os
import subprocess
import tempfile
from pathlib import Path

from PIL import Image, ImageChops, ImageDraw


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
            subprocess.run([build / "wic_smoke_test.exe", jb2, decoded], check=True)
            with Image.open(decoded) as output:
                assert output.size == original.size
                assert ImageChops.difference(output.convert("L"), original.convert("L")).getbbox() is None
            subprocess.run([build / "wic_roundtrip_test.exe", jb2, roundtrip], check=True)
            subprocess.run([cli, "info", roundtrip, "--verify"], check=True)
            for page in (0, 1):
                page_file = temp / f"roundtrip-{page}.png"
                subprocess.run([cli, "decode", roundtrip, page_file, "--page", str(page)], check=True)
                with Image.open(page_file) as output:
                    assert output.size == original.size
                    assert ImageChops.difference(output.convert("L"), original.convert("L")).getbbox() is None
        finally:
            subprocess.run([regsvr32, "/s", "/u", codec], check=True)
    print("[OK] Registered WIC: CLI JBIG2 -> Windows WIC PNG and two-page WIC -> CLI roundtrip")


if __name__ == "__main__":
    main()

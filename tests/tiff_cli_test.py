"""Exercise the CLI's TIFF paths with Pillow as an independent reader and writer."""

import argparse
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from PIL import Image, ImageDraw, ImageSequence


def run(cli: Path, *args, error: str | None = None) -> None:
    result = subprocess.run([cli, *args], capture_output=True, text=True)
    if error is None:
        assert result.returncode == 0, (args, result.stderr, result.returncode)
    else:
        assert result.returncode != 0 and error in result.stderr, (args, result.stderr)


def pixels(actual: Image.Image, expected: Image.Image) -> None:
    assert actual.size == expected.size, (actual.size, expected.size)
    assert actual.convert("1").tobytes() == expected.tobytes(), "Visible pixels differ"


def check_document(cli: Path, folder: Path, pages: list[Image.Image], label: str) -> None:
    source = folder / "source.TIFF"
    jb2 = folder / "encoded.jb2"
    tiff = folder / "roundtrip.tif"
    pages[0].save(source, save_all=True, append_images=pages[1:], compression="group4", dpi=(300, 240))
    run(cli, source, jb2, "--fast")
    for index, expected in enumerate(pages):
        decoded = folder / "decoded.png"
        run(cli, "decode", jb2, decoded, "--page", str(index + 1))
        with Image.open(decoded) as actual:
            pixels(actual, expected)

    run(cli, "decode", jb2, tiff)
    with Image.open(tiff) as output:
        assert output.n_frames == len(pages), (label, output.n_frames, len(pages))
        for expected, actual in zip(pages, ImageSequence.Iterator(output)):
            assert actual.tag_v2.get(258, (1,)) == (1,), actual.tag_v2
            assert actual.tag_v2[259] == 4, actual.tag_v2
            assert abs(float(actual.tag_v2[282]) - 300) < 1, actual.tag_v2
            assert abs(float(actual.tag_v2[283]) - 240) < 1, actual.tag_v2
            pixels(actual, expected)

    run(cli, tiff, folder / "reimport.jb2", "--fast")
    assert (folder / "reimport.jb2").read_bytes() == jb2.read_bytes(), label


def sample(width: int, height: int) -> Image.Image:
    image = Image.new("1", (width, height), 255)
    ImageDraw.Draw(image).rectangle((1, 2, width // 2, height // 2), fill=0)
    return image


def check_orientations(cli: Path, folder: Path) -> None:
    source = sample(23, 35)
    modes = (None, Image.Transpose.FLIP_LEFT_RIGHT, Image.Transpose.ROTATE_180,
             Image.Transpose.FLIP_TOP_BOTTOM, Image.Transpose.TRANSPOSE,
             Image.Transpose.ROTATE_270, Image.Transpose.TRANSVERSE, Image.Transpose.ROTATE_90)
    for orientation, mode in enumerate(modes, 1):
        tiff = folder / "orientation.tif"
        jb2, png = folder / "orientation.jb2", folder / "orientation.png"
        source.save(tiff, tiffinfo={274: orientation}, dpi=(310, 240))
        run(cli, tiff, jb2, "--fast")
        run(cli, "decode", jb2, png)
        expected = source if mode is None else source.transpose(mode)
        with Image.open(png) as actual:
            pixels(actual, expected)
        run(cli, "decode", jb2, tiff)
        with Image.open(tiff) as actual:
            dpi = (310, 240) if orientation < 5 else (240, 310)
            assert abs(float(actual.tag_v2[282]) - dpi[0]) < 1
            assert abs(float(actual.tag_v2[283]) - dpi[1]) < 1
            pixels(actual, expected)
    print("[OK] All eight TIFF orientations and DPI axes")


def uncompressed_tiff(path: Path, photometric: int, image: Image.Image) -> None:
    """Write a one-strip bilevel fixture with explicit TIFF photometric polarity."""
    data = image.tobytes()
    if photometric == 0:
        data = bytes(value ^ 0xFF for value in data)
    width, height = image.size
    fields = [(256, width), (257, height), (258, 1), (259, 1), (262, photometric),
              (273, 8 + 2 + 9 * 12 + 4), (277, 1), (278, height), (279, len(data))]
    entries = b"".join(struct.pack("<HHII", tag, 3 if tag in (258, 259, 262, 277) else 4, 1, value)
                       for tag, value in fields)
    path.write_bytes(b"II*\0\x08\0\0\0" + struct.pack("<H", len(fields)) + entries + bytes(4) + data)


def check_missing_libtiff(cli: Path, folder: Path) -> None:
    # Make the dynamic loader treat libtiff as absent in test subprocesses only.
    audit = folder / "without_libtiff.so"
    subprocess.run(["cc", "-x", "c", "-shared", "-fPIC", "-o", audit, "-"], text=True, check=True, input="""
#define _GNU_SOURCE
#include <link.h>
#include <string.h>
unsigned int la_version(unsigned int version) { return version; }
char *la_objsearch(const char *name, uintptr_t *cookie, unsigned int flag) {
    return strcmp(name, "libtiff.so.6") == 0 ? 0 : (char *)name;
}
""")
    env = dict(os.environ, LD_AUDIT=str(audit), XDG_STATE_HOME=str(folder / "state"))
    out = folder / "untouched.tif"
    out.write_bytes(b"existing file")
    jb2 = folder / "encoded.jb2"
    args = [
        [folder / "source.TIFF", folder / "should-not-exist.jb2"],
        ["decode", jb2, out],
        ["decode", jb2, out],
    ]
    for index, command in enumerate(args):
        result = subprocess.run([cli, *command], env=env, capture_output=True, text=True)
        assert result.returncode != 0 and "libtiff.so.6 could not be loaded" in result.stderr, result
        assert ("sudo apt install libtiff6" in result.stderr) == (index == 0), result
    assert out.read_bytes() == b"existing file"
    assert not (folder / "should-not-exist.jb2").exists()
    subprocess.run([cli, "decode", jb2, folder / "without-tiff.png"], env=env, check=True)
    subprocess.run([cli, jb2, folder / "without-tiff.pdf"], env=env, check=True)
    print("[OK] Missing libtiff, one install hint, PNG and PDF still available")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    root = Path(__file__).resolve().parent.parent
    windows = sys.platform == "win32"
    default_build = root / "build" / "Release" if windows else root / "build"
    parser.add_argument("--cli", type=Path, default=Path(os.environ.get(
        "JBIG2_BUILD_DIR", default_build)) / ("jbig2-cli.exe" if windows else "jbig2-cli"))
    parser.add_argument("--corpus", type=Path, help="directory of prepared 1-bit PNGs")
    args = parser.parse_args()
    if not windows and sys.platform != "linux":
        parser.error("this test requires Windows WIC or Linux libtiff")
    cli = args.cli.resolve()
    with tempfile.TemporaryDirectory(prefix="jbig2 TIFF ") as temp:
        folder = Path(temp)
        pages = [sample(49, 37), sample(88, 52), sample(17, 15)]
        check_document(cli, folder, pages, "synthetic Group 4")
        check_orientations(cli, folder)
        for photometric in (0, 1):
            source = folder / f"polarity-{photometric}.tif"
            jb2 = folder / f"polarity-{photometric}.jb2"
            uncompressed_tiff(source, photometric, pages[0])
            run(cli, source, jb2, "--fast")
            run(cli, "decode", jb2, folder / "polarity.png")
            with Image.open(folder / "polarity.png") as actual:
                pixels(actual, pages[0])

        one = folder / "single.tiff"
        run(cli, "decode", folder / "encoded.jb2", one, "--page", "2")
        with Image.open(one) as actual:
            assert actual.n_frames == 1 and actual.tag_v2[259] == 4
            pixels(actual, pages[1])
        run(cli, "decode", folder / "encoded.jb2", one, "--page", "4", error="out of range")

        source = folder / "mixed.tif"
        output = folder / "rejected.jb2"
        for mode in ("L", "RGB"):
            Image.new(mode, (49, 37)).save(source)
            run(cli, source, output, error="Expected a 1-bit")
            assert not output.exists()
        pages[0].save(source, save_all=True, append_images=[Image.new("L", pages[0].size)])
        output.write_bytes(b"existing file")
        run(cli, source, output, error="Expected a 1-bit")
        assert output.read_bytes() == b"existing file"
        print("[OK] TIFF Group 4, multipage, polarity, DPI, page selection and rejection")
        if not windows:
            existing = folder / "mode-preserved.tiff"
            existing.touch(mode=0o600)
            existing.chmod(0o640)
            run(cli, "decode", folder / "encoded.jb2", existing)
            assert existing.stat().st_mode & 0o777 == 0o640
            fresh = folder / "mode-umask.tiff"
            old_mask = os.umask(0o027)
            try:
                run(cli, "decode", folder / "encoded.jb2", fresh)
            finally:
                os.umask(old_mask)
            assert fresh.stat().st_mode & 0o777 == 0o640
            check_missing_libtiff(cli, folder)

        if args.corpus:
            inputs = sorted(args.corpus.rglob("*.png"))
            assert inputs, args.corpus
            for start in range(0, len(inputs), 8):
                group = []
                for path in inputs[start:start + 8]:
                    with Image.open(path) as image:
                        assert image.mode == "1", path
                        group.append(image.copy())
                check_document(cli, folder, group, str(inputs[start]))
            print(f"[OK] {len(inputs)} extended corpus pages, pixel-exact through TIFF")


if __name__ == "__main__":
    main()

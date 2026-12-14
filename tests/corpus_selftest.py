"""Run codec regressions and compare encoders on an external PNG corpus."""

import argparse
import ctypes
import os
import statistics
import subprocess
import tempfile
import time
from dataclasses import dataclass
from pathlib import Path

from PIL import Image


PROFILES = {"balanced": 0, "fast": 16, "lossy-safe": 6, "halftone": 8}


@dataclass
class Result:
    size: int = 0
    seconds: float = 0
    changed_pixels: int = 0
    maximum_changed_fraction: float = 0
    baseline_size: int = 0
    baseline_seconds: float = 0
    different_streams: int = 0


def load_encoder(path: Path):
    library = (ctypes.WinDLL if os.name == "nt" else ctypes.CDLL)(str(path.resolve()))
    # The compatibility entry point supports released v3.1.x builds as baselines.
    encode = library.jbig2_encode_1bpp
    encode.argtypes = [
        ctypes.c_void_p, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_uint32,
        ctypes.c_double, ctypes.c_double, ctypes.c_int,
        ctypes.POINTER(ctypes.c_void_p), ctypes.POINTER(ctypes.c_size_t),
    ]
    library.jbig2_free_buffer.argtypes = [ctypes.c_void_p]
    library.jbig2_free_buffer.restype = None

    def run(pixels, width, height, flags):
        out, size = ctypes.c_void_p(), ctypes.c_size_t()
        start = time.perf_counter()
        rc = encode(pixels, width, height, (width + 7) // 8, 300.0, 300.0, flags,
                    ctypes.byref(out), ctypes.byref(size))
        elapsed = time.perf_counter() - start
        if rc != 0:
            raise RuntimeError(f"{path.name}: encode returned {rc}")
        try:
            return ctypes.string_at(out, size.value), elapsed
        finally:
            library.jbig2_free_buffer(out)

    return run


def prepare_png(source: Path, converted: Path, smart_dither: Path | None) -> Path:
    with Image.open(source) as image:
        if image.mode == "1":
            return source
    if smart_dither is None:
        raise ValueError(f"{source}: supply --smart-dither to prepare grayscale or color PNGs")
    converted.unlink(missing_ok=True)
    subprocess.run([smart_dither, source, "-o", converted, "--dpi", "300"],
                   check=True, stdout=subprocess.DEVNULL)
    return converted


def bitmap(path: Path) -> tuple[tuple[int, int], bytes]:
    with Image.open(path) as image:
        if image.mode != "1":
            raise ValueError(f"{path}: expected a black-and-white 1-bit PNG")
        pixels = image.tobytes()
        if remainder := image.width % 8:
            # Compare visible pixels only, regardless of the padding at the end of each row.
            pixels = bytearray(pixels)
            stride = (image.width + 7) // 8
            mask = 0xFF << (8 - remainder)
            for i in range(stride - 1, len(pixels), stride):
                pixels[i] &= mask
            pixels = bytes(pixels)
        return image.size, pixels


def compare_file(source, cli, current, baseline, args, temp, totals):
    source_png = prepare_png(source, temp / "source.png", args.smart_dither)
    (width, height), pixels = bitmap(source_png)
    original = int.from_bytes(pixels, "big")
    buf = ctypes.create_string_buffer(pixels, len(pixels))
    encoded, decoded, cli_encoded = (temp / name for name in ("api.jb2", "decoded.png", "cli.jb2"))
    for profile, flags in PROFILES.items():
        encoders = [current, baseline] if baseline else [current]
        samples = [[] for _ in encoders]
        streams = [b""] * len(encoders)
        for repeat in range(args.repeats):
            order = range(len(encoders)) if repeat % 2 == 0 else reversed(range(len(encoders)))
            for i in order:
                data, elapsed = encoders[i](buf, width, height, flags)
                if repeat and data != streams[i]:
                    raise ValueError(f"{profile}: repeated encoding changed the JBIG2 stream")
                streams[i] = data
                samples[i].append(elapsed)

        data = streams[0]
        subprocess.run([cli, source_png, "-o", cli_encoded, "--profile", profile], check=True)
        if cli_encoded.read_bytes() != data:
            raise ValueError(f"{profile}: CLI and C API produced different streams")
        encoded.write_bytes(data)
        subprocess.run([cli, "decode", encoded, decoded], check=True)
        size, output = bitmap(decoded)
        if size != (width, height):
            raise ValueError(f"{profile}: decoded dimensions {size} differ from {(width, height)}")
        changed = (original ^ int.from_bytes(output, "big")).bit_count()
        if profile != "lossy-safe" and changed:
            raise ValueError(f"{profile}: lossless roundtrip changed {changed} pixels")

        result = totals[profile]
        result.size += len(data)
        result.seconds += statistics.median(samples[0])
        result.changed_pixels += changed
        result.maximum_changed_fraction = max(result.maximum_changed_fraction, changed / (width * height))
        if baseline:
            result.baseline_size += len(streams[1])
            result.baseline_seconds += statistics.median(samples[1])
            result.different_streams += data != streams[1]


def main() -> None:
    root = Path(__file__).resolve().parents[1]
    windows = os.name == "nt"
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("corpus", type=Path, help="directory scanned recursively for PNG files")
    parser.add_argument("--build", type=Path, default=root / ("build/Release" if windows else "build"))
    parser.add_argument("--baseline-library", type=Path, help="optional v3.1.x library for comparison")
    parser.add_argument("--smart-dither", type=Path, help="prepare non-binary PNGs with this executable")
    parser.add_argument("--repeats", type=int, default=3, help="use the median encoding time per file")
    args = parser.parse_args()
    if args.repeats < 1:
        parser.error("--repeats must be at least one")
    files = sorted(p for p in args.corpus.rglob("*") if p.is_file() and p.suffix.lower() == ".png")
    if not files:
        parser.error(f"no PNG files in {args.corpus}")
    build = args.build.resolve()
    cli = build / ("jbig2-cli.exe" if windows else "jbig2-cli")
    encoder = load_encoder(build / ("jbig2_wic.dll" if windows else "libjbig2.so"))
    baseline = load_encoder(args.baseline_library) if args.baseline_library else None
    if args.smart_dither:
        args.smart_dither = args.smart_dither.resolve()
    totals = {name: Result() for name in PROFILES}
    with tempfile.TemporaryDirectory() as temp_dir:
        for index, source in enumerate(files, 1):
            try:
                compare_file(source, cli, encoder, baseline, args, Path(temp_dir), totals)
            except (OSError, RuntimeError, ValueError, subprocess.CalledProcessError) as error:
                raise SystemExit(f"{source}: {error}") from error
            if index % 10 == 0 or index == len(files):
                print(f"Checked {index}/{len(files)} images", flush=True)

    for name, result in totals.items():
        print(f"{name:10} {result.size:10} bytes, {result.seconds:7.3f} s, "
              f"{result.changed_pixels} changed pixels (worst file {result.maximum_changed_fraction:.3%})")
        if baseline:
            print(f"{'baseline':10} {result.baseline_size:10} bytes, {result.baseline_seconds:7.3f} s, "
                  f"{result.different_streams}/{len(files)} streams differ")


if __name__ == "__main__":
    main()

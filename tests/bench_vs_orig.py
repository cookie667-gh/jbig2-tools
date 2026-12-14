import argparse
import re, subprocess, sys
from pathlib import Path
from PIL import Image

parser = argparse.ArgumentParser(description="Compare JBIG2 profiles with the Corpus100 PNGs")
parser.add_argument("corpus", type=Path)
args = parser.parse_args()
FOLDERS = ["01_scans", "02_text_mixed", "03_graphics", "04_photos", "05_edgecases"]
for name in FOLDERS:
    if len(list((args.corpus / name).glob("*.png"))) < 2:
        parser.error(f"Expected at least two PNG files in {args.corpus / name}")

RE_MP = re.compile(
    r"MULTI-PAGE \(Global-Dict\)\s*\|\s*([\d.]+)\s*KB\s*\|\s*([\d.]+)ms\s*\|\s*([\d.]+)\s*KB\s*\|\s*([\d.]+)ms"
)

def pct(val: float, ref: float) -> str:
    return f"{(val - ref) / ref * 100.0:+6.1f}%" if ref > 0 else "   n/a "

hdr = (
    f"{'Kategorie':<16} | {'Raw 1bpp':>9} | {'Orig PNG':>9} | "
    f"{'JBIG2 Gen':>9} | {'vs PNG':>7} | {'JBIG2 Sym':>9} | {'vs PNG':>7} | {'Sym/Gen':>7} | {'Gen/Sym ms':>12}"
)
print(hdr)
print("-" * len(hdr))

tot_raw = tot_png = tot_gen = tot_sym = 0.0; tot_files = 0

for label in FOLDERS:
    folder = args.corpus / label
    pngs = sorted(folder.glob("*.png"))
    png_kb = sum(p.stat().st_size for p in pngs) / 1024.0
    raw_kb = 0.0
    for p in pngs:
        with Image.open(p) as im:
            w, h = im.size
            raw_kb += (((w + 7) // 8) * h) / 1024.0

    proc = subprocess.run(
        [sys.executable, str(Path(__file__).with_name("bench_symbol.py")), str(folder)],
        capture_output=True, text=True, check=True
    )
    m = RE_MP.search(proc.stdout)
    if not m:
        raise SystemExit(f"{label}: missing multi-page benchmark result")

    gen_kb, gen_ms, sym_kb, sym_ms = map(float, m.groups())
    tot_raw += raw_kb; tot_png += png_kb; tot_gen += gen_kb; tot_sym += sym_kb; tot_files += len(pngs)

    print(
        f"{label:<16} | {raw_kb:6.1f} KB | {png_kb:6.1f} KB | "
        f"{gen_kb:6.1f} KB | {pct(gen_kb, png_kb)} | {sym_kb:6.1f} KB | {pct(sym_kb, png_kb)} | "
        f"{pct(sym_kb, gen_kb)} | {gen_ms:4.1f}/{sym_ms:5.1f}ms"
    )

print("-" * len(hdr))
print(
    f"{f'GESAMT ({tot_files})':<16} | {tot_raw:6.1f} KB | {tot_png:6.1f} KB | "
    f"{tot_gen:6.1f} KB | {pct(tot_gen, tot_png)} | {tot_sym:6.1f} KB | {pct(tot_sym, tot_png)} | "
    f"{pct(tot_sym, tot_gen)} |"
)

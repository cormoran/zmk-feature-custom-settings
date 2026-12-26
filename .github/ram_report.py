"""Report the linker RAM span, including stacks and noinit sections."""

from pathlib import Path
import subprocess


def ram_bytes(elf: Path) -> int:
    symbols = subprocess.check_output(["nm", "-P", "-t", "d", elf], text=True)
    for row in symbols.splitlines():
        if row.startswith("_image_ram_size "):
            return int(row.split()[2])
    raise ValueError(f"No _image_ram_size in {elf}")


print("### Static RAM (bytes)")
print("| Firmware | Base | Current | Change |")
print("| --- | ---: | ---: | ---: |")
for elf in sorted(Path("build").glob("*/zephyr/zmk.elf")):
    target = elf.parents[1].name
    current = ram_bytes(elf)
    baseline = Path("ram-base") / elf
    if baseline.exists():
        base = ram_bytes(baseline)
        print(f"| {target} | {base:,} | {current:,} | {current - base:+,} |")
    else:
        print(f"| {target} | — | {current:,} | — |")

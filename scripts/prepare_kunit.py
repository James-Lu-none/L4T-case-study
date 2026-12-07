#!/usr/bin/env python3
"""Extract full, unmodified BPMP functions from the pinned kernel into a test TU."""
import argparse
import hashlib
import re
import shutil
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FUNCTIONS = (
    "tegra_bpmp_message_valid",
    "tegra_bpmp_suspend",
    "tegra_bpmp_resume",
    "tegra_bpmp_transfer_atomic",
    "tegra_bpmp_transfer",
)

def extract(source, name):
    # Kernel coding style: a function definition ends at a column-zero brace.
    # Do not match the forward declaration.
    pattern = rf"(?m)^(?:static\s+)?(?:int|bool)\s+(?:__maybe_unused\s+)?{name}\s*\([^;{{}}]*\)\s*\{{[\s\S]*?^\}}"
    matches = re.findall(pattern, source)
    if len(matches) != 1:
        raise ValueError(f"{name}: expected one definition, found {len(matches)}")
    return matches[0]

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("kernel", type=Path)
    args = parser.parse_args()
    kernel = args.kernel.resolve()
    source_path = kernel / "drivers/firmware/tegra/bpmp.c"
    source = source_path.read_text()
    functions = {name: extract(source, name) for name in FUNCTIONS}
    for name in ("tegra_bpmp_transfer", "tegra_bpmp_transfer_atomic"):
        assert "msg->flags & TEGRA_BPMP_MESSAGE_RESET" in functions[name]
    assert "bpmp->suspended = false;" in functions["tegra_bpmp_resume"]
    print("BPMP source sha256:", hashlib.sha256(source_path.read_bytes()).hexdigest())
    out = kernel / "lib/kunit"
    (out / "bpmp_upstream.inc").write_text(
        "// SPDX-License-Identifier: GPL-2.0-only\n"
        "/* Extracted from drivers/firmware/tegra/bpmp.c, Linux v6.7.\n"
        " * Copyright (c) 2016, NVIDIA CORPORATION. All rights reserved.\n */\n"
        + "\n\n".join(functions.values()) + "\n"
    )
    shutil.copyfile(ROOT / "tests/bpmp_resume_kunit.c", out / "bpmp_resume_kunit.c")
    makefile = out / "Makefile"
    line = "obj-$(CONFIG_KUNIT) += bpmp_resume_kunit.o"
    old = makefile.read_text()
    if line not in old.splitlines():
        makefile.write_text(old + "\n" + line + "\n")

if __name__ == "__main__":
    main()

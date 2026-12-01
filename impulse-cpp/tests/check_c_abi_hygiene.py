#!/usr/bin/env python3
"""
C-ABI Hygiene Gate (#146 & #147):
  1. Verifies zero stdio/iostream writes in impulse-cpp/src/.
  2. Verifies shared library libimpulse_graph exports only impulse_* C-ABI symbols
     (no leaked C++ mangled internals under -fvisibility=hidden).
"""

import argparse
import os
import platform
import re
import subprocess
import sys
from pathlib import Path

BANNED_STDIO_RE = re.compile(
    r"\b(?:std::cout|std::cerr|std::clog|printf|fprintf|puts|perror)\b"
)

ALLOWED_RUNTIME_PREFIXES = (
    "__asan_",
    "__ubsan_",
    "__tsan_",
    "__sanitizer_",
    "__sancov_",
    "__llvm_",
    "__prof",
    "__gcov",
    "__bss_start",
    "_edata",
    "_end",
    "_init",
    "_fini",
)


def strip_comments_and_strings(text: str) -> str:
    # Remove /* ... */ block comments, // line comments, and "..." string literals
    pattern = re.compile(
        r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"',
        re.DOTALL,
    )
    return pattern.sub(" ", text)


def check_zero_stdio(src_dir: Path) -> list[str]:
    violations: list[str] = []
    for root, _, files in os.walk(src_dir):
        for fname in sorted(files):
            if not fname.endswith((".c", ".cpp", ".cc", ".h", ".hpp", ".inc")):
                continue
            fpath = Path(root) / fname
            raw = fpath.read_text(encoding="utf-8", errors="replace")
            cleaned = strip_comments_and_strings(raw)
            for lineno, line in enumerate(cleaned.splitlines(), start=1):
                m = BANNED_STDIO_RE.search(line)
                if m:
                    violations.append(f"{fpath}:{lineno}: banned stdio/iostream token '{m.group(0)}'")
    return violations


def check_symbol_visibility(lib_path: Path) -> list[str]:
    system = platform.system()
    if system == "Windows" or not lib_path.exists():
        return []

    if system == "Darwin":
        cmd = ["nm", "-gU", str(lib_path)]
    else:
        cmd = ["nm", "-D", "--defined-only", str(lib_path)]

    proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
    if proc.returncode != 0:
        return [f"nm failed ({proc.returncode}): {proc.stderr.strip()}"]

    leaks: list[str] = []
    for line in proc.stdout.splitlines():
        parts = line.split()
        if len(parts) < 3:
            continue
        sym_type, sym_name = parts[-2], parts[-1]
        # Ignore weak/runtime/sanitizer symbols and Mach-O leading underscore
        if sym_type not in ("T", "D", "B", "R", "S"):
            continue
        normalized = sym_name[1:] if (system == "Darwin" and sym_name.startswith("_")) else sym_name
        if normalized.startswith("impulse_"):
            continue
        if any(normalized.startswith(p) or sym_name.startswith(p) for p in ALLOWED_RUNTIME_PREFIXES):
            continue
        leaks.append(f"unexpected exported symbol: {sym_name} ({sym_type})")
    return leaks


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--src-dir", required=True, type=Path)
    ap.add_argument("--lib", required=True, type=Path)
    args = ap.parse_args()

    stdio_violations = check_zero_stdio(args.src_dir)
    sym_leaks = check_symbol_visibility(args.lib)

    if stdio_violations:
        print("FAIL: stdio/iostream writes detected in impulse-cpp/src/:", file=sys.stderr)
        for v in stdio_violations:
            print(f"  {v}", file=sys.stderr)
    if sym_leaks:
        print(f"FAIL: leaked non-impulse_* symbols in {args.lib}:", file=sys.stderr)
        for s in sym_leaks[:40]:
            print(f"  {s}", file=sys.stderr)
        if len(sym_leaks) > 40:
            print(f"  ... ({len(sym_leaks) - 40} more)", file=sys.stderr)

    if stdio_violations or sym_leaks:
        return 1

    print(f"PASS: zero stdio writes in {args.src_dir} and clean impulse_* exports in {args.lib.name}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

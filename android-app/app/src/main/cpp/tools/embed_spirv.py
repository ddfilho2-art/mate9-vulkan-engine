#!/usr/bin/env python3
import argparse
from pathlib import Path


def main() -> int:
    parser = argparse.ArgumentParser(description="Embed a SPIR-V binary in a C header.")
    parser.add_argument("--input", required=True)
    parser.add_argument("--output", required=True)
    parser.add_argument("--symbol", default="mate9_shader_spv")
    args = parser.parse_args()

    source = Path(args.input).read_bytes()
    if len(source) < 20 or len(source) % 4 != 0:
        raise SystemExit("Invalid SPIR-V size (must be at least 20 bytes and a multiple of 4)")
    if source[:4] != bytes((0x03, 0x02, 0x23, 0x07)):
        raise SystemExit("Invalid SPIR-V magic")

    words = [int.from_bytes(source[i:i + 4], "little") for i in range(0, len(source), 4)]
    lines = [
        "#pragma once",
        "#include <stdint.h>",
        "",
        f"static const uint32_t {args.symbol}[] = {{",
    ]
    for offset in range(0, len(words), 8):
        chunk = words[offset:offset + 8]
        lines.append("    " + ", ".join(f"0x{word:08x}u" for word in chunk) + ",")
    lines.extend([
        "};",
        f"static const uint32_t {args.symbol}_word_count = {len(words)}u;",
        "",
    ])

    output = Path(args.output)
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text("\n".join(lines), encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

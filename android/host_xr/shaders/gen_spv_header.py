#!/usr/bin/env python3
"""Generate a C++ header embedding compiled SPIR-V uint32_t arrays for Host VkCompositor."""

from __future__ import annotations

import struct
import sys
from pathlib import Path


def spv_to_c_array(name: str, spv_path: Path) -> str:
    data = spv_path.read_bytes()
    if len(data) == 0 or (len(data) % 4) != 0:
        raise ValueError(f"Invalid SPIR-V binary size ({len(data)} bytes): {spv_path}")
    words = struct.unpack(f"<{len(data) // 4}I", data)
    lines = [f"static const uint32_t {name}[] = {{"]
    for i in range(0, len(words), 8):
        chunk = ", ".join(f"0x{w:08x}u" for w in words[i : i + 8])
        lines.append(f"    {chunk},")
    lines.append("};")
    return "\n".join(lines)


def main() -> int:
    if len(sys.argv) != 4:
        print("Usage: gen_spv_header.py <vert.spv> <frag.spv> <out.h>", file=sys.stderr)
        return 2
    vert_spv = Path(sys.argv[1])
    frag_spv = Path(sys.argv[2])
    out_h = Path(sys.argv[3])
    out_h.parent.mkdir(parents=True, exist_ok=True)
    content = (
        "// Auto-generated from soft_aa.vert & soft_aa.frag by gen_spv_header.py\n"
        "#pragma once\n"
        "#include <cstdint>\n\n"
        + spv_to_c_array("kSoftAaVertSpv", vert_spv)
        + "\n\n"
        + spv_to_c_array("kSoftAaFragSpv", frag_spv)
        + "\n"
    )
    out_h.write_text(content, encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

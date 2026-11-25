#!/usr/bin/env python3
"""Parse a flattened device tree (DTB) and extract MSM8956 / Adreno 510 GPU, SMMU,
GCC clock controller, RPM, and memory-region nodes for A510Metal hardware audit.

Zero external dependencies (pure Python 3.10+ FDT parser).
"""

from __future__ import annotations

import argparse
import json
import struct
import sys
from pathlib import Path
from typing import Any

FDT_MAGIC = 0xD00DFEED
FDT_BEGIN_NODE = 0x00000001
FDT_END_NODE = 0x00000002
FDT_PROP = 0x00000003
FDT_NOP = 0x00000004
FDT_END = 0x00000009


def align4(offset: int) -> int:
    return (offset + 3) & ~3


def parse_dtb(blob: bytes) -> dict[str, Any]:
    if len(blob) < 40:
        raise ValueError("DTB too small")
    (
        magic,
        totalsize,
        off_dt_struct,
        off_dt_strings,
        off_mem_rsvmap,
        version,
        last_comp_version,
        boot_cpuid_phys,
        size_dt_strings,
        size_dt_struct,
    ) = struct.unpack_from(">10I", blob, 0)
    if magic != FDT_MAGIC:
        raise ValueError(f"Bad FDT magic: 0x{magic:08x}")

    strings_end = off_dt_strings + size_dt_strings

    def read_string(str_off: int) -> str:
        start = off_dt_strings + str_off
        end = blob.index(b"\x00", start, strings_end)
        return blob[start:end].decode("utf-8", errors="replace")

    off = off_dt_struct
    end_struct = off_dt_struct + size_dt_struct
    stack: list[dict[str, Any]] = []
    root: dict[str, Any] | None = None

    while off < end_struct:
        (token,) = struct.unpack_from(">I", blob, off)
        off += 4
        if token == FDT_BEGIN_NODE:
            nul = blob.index(b"\x00", off, end_struct)
            name = blob[off:nul].decode("utf-8", errors="replace")
            off = align4(nul + 1)
            node: dict[str, Any] = {"name": name, "props": {}, "children": []}
            if stack:
                stack[-1]["children"].append(node)
            else:
                root = node
            stack.append(node)
        elif token == FDT_END_NODE:
            stack.pop()
        elif token == FDT_PROP:
            prop_len, nameoff = struct.unpack_from(">2I", blob, off)
            off += 8
            raw = blob[off : off + prop_len]
            off = align4(off + prop_len)
            prop_name = read_string(nameoff)
            stack[-1]["props"][prop_name] = raw
        elif token == FDT_NOP:
            continue
        elif token == FDT_END:
            break
        else:
            raise ValueError(f"Unknown FDT token 0x{token:x} at 0x{off - 4:x}")

    if root is None:
        raise ValueError("Empty DTB")
    return root


def decode_strings(raw: bytes) -> list[str]:
    if not raw:
        return []
    return [s.decode("utf-8", errors="replace") for s in raw.rstrip(b"\x00").split(b"\x00")]


def decode_u32_list(raw: bytes) -> list[int]:
    count = len(raw) // 4
    return list(struct.unpack_from(f">{count}I", raw, 0))


def is_printable_strlist(raw: bytes) -> bool:
    if not raw or raw[-1] != 0:
        return False
    for b in raw:
        if b == 0:
            continue
        if b < 0x20 or b > 0x7E:
            return False
    return True


def format_prop(name: str, raw: bytes) -> Any:
    if len(raw) == 0:
        return True
    string_props = {
        "compatible",
        "status",
        "model",
        "device_type",
        "reg-names",
        "clock-names",
        "interrupt-names",
        "power-domain-names",
        "label",
        "qcom,label",
        "qcom,iommu-ctx-name",
    }
    if name in string_props or (is_printable_strlist(raw) and len(raw) > 2 and name.endswith("-names")):
        vals = decode_strings(raw)
        return vals[0] if len(vals) == 1 else vals
    if len(raw) % 4 == 0:
        u32s = decode_u32_list(raw)
        if name in {"reg", "ranges", "interrupts", "qcom,gpu-pwrlevels", "qcom,bus-freq", "iommus"}:
            return [f"0x{v:x}" for v in u32s]
        if len(u32s) == 1:
            return f"0x{u32s[0]:x} ({u32s[0]})"
        if len(u32s) <= 32:
            return [f"0x{v:x}" for v in u32s]
        return f"<{len(u32s)} u32 cells>"
    if is_printable_strlist(raw):
        return decode_strings(raw)
    return f"<{len(raw)} bytes>"


def walk_nodes(node: dict[str, Any], path: str = "") -> list[tuple[str, dict[str, Any]]]:
    cur_path = "/" if not path and not node["name"] else f"{path}/{node['name']}".replace("//", "/")
    out = [(cur_path, node)]
    for child in node["children"]:
        out.extend(walk_nodes(child, cur_path))
    return out


def build_phandle_map(nodes: list[tuple[str, dict[str, Any]]]) -> dict[int, str]:
    phandles: dict[int, str] = {}
    for path, node in nodes:
        for key in ("phandle", "linux,phandle"):
            raw = node["props"].get(key)
            if raw and len(raw) == 4:
                phandles[struct.unpack(">I", raw)[0]] = path
    return phandles


def summarize_node(path: str, node: dict[str, Any], phandles: dict[int, str]) -> dict[str, Any]:
    props_out: dict[str, Any] = {}
    for k, raw in node["props"].items():
        val = format_prop(k, raw)
        if k.endswith("-supply") and len(raw) == 4:
            ph = struct.unpack(">I", raw)[0]
            val = f"phandle 0x{ph:x} -> {phandles.get(ph, '?')}"
        elif k in {"interrupt-parent", "memory-region"} and len(raw) == 4:
            ph = struct.unpack(">I", raw)[0]
            val = f"phandle 0x{ph:x} -> {phandles.get(ph, '?')}"
        props_out[k] = val
    children_summary = [
        {"name": c["name"], "props": {ck: format_prop(ck, cv) for ck, cv in c["props"].items()}}
        for c in node["children"]
    ]
    return {"path": path, "props": props_out, "children": children_summary}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "dtb",
        type=Path,
        nargs="?",
        default=Path(r"c:\Users\Jason\Documents\unixnu-kenzo\kenzo-dump\extracted_dtb_0.dtb"),
    )
    parser.add_argument("--json-out", type=Path, help="Optional JSON dump path")
    args = parser.parse_args()

    blob = args.dtb.read_bytes()
    root = parse_dtb(blob)
    nodes = walk_nodes(root)
    phandles = build_phandle_map(nodes)

    keywords = (
        "kgsl",
        "adreno",
        "oxili",
        "gfx",
        "iommu",
        "smmu",
        "clock-controller",
        "gcc",
        "gdsc",
        "cpr",
        "rpm",
    )

    matched: list[dict[str, Any]] = []
    for path, node in nodes:
        compat_raw = node["props"].get("compatible", b"")
        compat_str = " ".join(decode_strings(compat_raw)).lower()
        name_l = node["name"].lower()
        if any(k in name_l or k in compat_str for k in keywords):
            # Skip deep child nodes if parent already matched (e.g., pwrlevels / ctx banks handled in parent)
            parent_path = path.rsplit("/", 1)[0]
            if any(m["path"] == parent_path for m in matched):
                continue
            matched.append(summarize_node(path, node, phandles))

    if args.json_out:
        args.json_out.parent.mkdir(parents=True, exist_ok=True)
        args.json_out.write_text(json.dumps(matched, indent=2) + "\n", encoding="utf-8")

    print(f"DTB: {args.dtb} ({len(blob)} bytes, {len(nodes)} total nodes, {len(matched)} GPU/SMMU/Clock/RPM matches)")
    for item in matched:
        compat = item["props"].get("compatible", "")
        reg = item["props"].get("reg", "")
        irqs = item["props"].get("interrupts", "")
        print(f"- {item['path']}  compat={compat}  reg={reg}  irqs={irqs}  children={len(item['children'])}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

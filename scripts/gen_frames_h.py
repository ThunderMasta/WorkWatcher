#!/usr/bin/env python3
"""Generate include/workwatcher/frames.h from resources/frames.json.

Bake frames into a header as const wchar_t tables — no runtime JSON parser.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_SRC = ROOT / "resources" / "frames.json"
DEFAULT_DST = ROOT / "include" / "workwatcher" / "frames.h"
FRAME_NAMES = ("idle", "left", "right")


def c_wchar_string(s: str) -> str:
    parts = ['L"']
    for ch in s:
        o = ord(ch)
        if not (0x2800 <= o <= 0x28FF):
            raise ValueError(f"non-braille U+{o:04X}")
        parts.append(f"\\u{o:04x}")
    parts.append('"')
    return "".join(parts)


def generate(src: Path, dst: Path) -> None:
    src = src.resolve()
    dst = dst.resolve()
    data = json.loads(src.read_text(encoding="utf-8"))
    width = int(data["width"])
    height = int(data["height"])
    frame_ms = int(data["frame_ms"])
    sequence = list(data["sequence"])
    frames = data["frames"]

    for name in FRAME_NAMES:
        if name not in frames:
            raise KeyError(f"missing frame {name!r}")
        rows = frames[name]
        if len(rows) != height:
            raise ValueError(f"{name}: expected {height} rows, got {len(rows)}")
        for i, row in enumerate(rows):
            if len(row) != width:
                raise ValueError(f"{name}[{i}]: expected {width} cols, got {len(row)}")

    seq_idx = [FRAME_NAMES.index(name) for name in sequence]
    try:
        src_label = src.relative_to(ROOT).as_posix()
    except ValueError:
        src_label = src.as_posix()

    lines: list[str] = [
        "/**",
        " * @file frames.h",
        " * @brief Статические кадры фоновой анимации (сгенерировано).",
        " *",
        f" * Источник: {src_label}",
        " * Перегенерация: python3 scripts/gen_frames_h.py",
        " */",
        "",
        "#ifndef WORKWATCHER_FRAMES_H",
        "#define WORKWATCHER_FRAMES_H",
        "",
        "#include <wchar.h>",
        "",
        f"#define WW_BG_FRAME_WIDTH  {width}",
        f"#define WW_BG_FRAME_HEIGHT {height}",
        f"#define WW_BG_FRAME_MS     {frame_ms}",
        f"#define WW_BG_FRAME_COUNT  {len(FRAME_NAMES)}",
        f"#define WW_BG_SEQUENCE_LEN {len(sequence)}",
        "",
        "enum {",
    ]
    for i, name in enumerate(FRAME_NAMES):
        lines.append(f"    WW_BG_FRAME_{name.upper()} = {i},")
    lines.append("};")
    lines.append("")
    lines.append(
        "/* Кадры: [индекс][строка] → строка из WW_BG_FRAME_WIDTH символов Брайля + L'\\0'. */"
    )
    lines.append(
        "static const wchar_t *const ww_bg_frames[WW_BG_FRAME_COUNT][WW_BG_FRAME_HEIGHT] = {"
    )

    for name in FRAME_NAMES:
        lines.append("    {")
        for row in frames[name]:
            lines.append(f"        {c_wchar_string(row)},")
        lines.append("    },")

    lines.append("};")
    lines.append("")
    lines.append("/* Порядок воспроизведения (индексы в ww_bg_frames), по кругу. */")
    lines.append("static const int ww_bg_sequence[WW_BG_SEQUENCE_LEN] = {")
    lines.append("    " + ", ".join(str(i) for i in seq_idx) + ",")
    lines.append("};")
    lines.append("")
    lines.append("#endif /* WORKWATCHER_FRAMES_H */")
    lines.append("")

    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.write_text("\n".join(lines), encoding="utf-8")


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--src", type=Path, default=DEFAULT_SRC)
    parser.add_argument("--dst", type=Path, default=DEFAULT_DST)
    args = parser.parse_args(argv)
    generate(args.src, args.dst)
    print(f"wrote {args.dst}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

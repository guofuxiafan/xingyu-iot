"""Generate LVGL muscle artwork and region data from the muscle-masks export."""

from __future__ import annotations

import argparse
from pathlib import Path

from PIL import Image


CANVAS_WIDTH = 408
CANVAS_HEIGHT = 316
BODY_WIDTH = 198
BODY_HEIGHT = 306
BODY_Y = 5
FRONT_X = 3
BACK_X = 207
REGION_NONE = 0xFF

# Bit positions from fitness_ui_muscle_mask_t. The detailed source atlas is
# deliberately folded into the existing public API so voice parsing remains
# compatible with callers that already send these masks.
LEFT_SHOULDER = 0
RIGHT_SHOULDER = 1
LEFT_ARM = 2
RIGHT_ARM = 3
LOWER_BACK = 4
LEFT_HIP = 5
RIGHT_HIP = 6
LEFT_THIGH = 7
RIGHT_THIGH = 8
LEFT_CALF = 9
RIGHT_CALF = 10
LEFT_CHEST = 11
RIGHT_CHEST = 12
ABDOMEN = 13
UPPER_BACK = 14


def _side_region(x: int, front: bool, left_bit: int, right_bit: int) -> int:
    viewer_left = x < BODY_WIDTH // 2
    subject_left = not viewer_left if front else viewer_left
    return left_bit if subject_left else right_bit


def _map_front(index: int, x: int) -> int:
    if index == 1:
        return _side_region(x, True, LEFT_SHOULDER, RIGHT_SHOULDER)
    if index == 2:
        return _side_region(x, True, LEFT_CHEST, RIGHT_CHEST)
    if index in (3, 4):
        return _side_region(x, True, LEFT_ARM, RIGHT_ARM)
    if index in (5, 6):
        return ABDOMEN
    if index in (7, 8):
        return _side_region(x, True, LEFT_THIGH, RIGHT_THIGH)
    if index == 9:
        return _side_region(x, True, LEFT_CALF, RIGHT_CALF)
    return REGION_NONE


def _map_back(index: int, x: int) -> int:
    if index == 1:
        return _side_region(x, False, LEFT_SHOULDER, RIGHT_SHOULDER)
    if index in (2, 5):
        return UPPER_BACK
    if index in (3, 4):
        return _side_region(x, False, LEFT_ARM, RIGHT_ARM)
    if index == 6:
        return LOWER_BACK
    if index == 7:
        return _side_region(x, False, LEFT_HIP, RIGHT_HIP)
    if index in (8, 9):
        return _side_region(x, False, LEFT_THIGH, RIGHT_THIGH)
    if index in (10, 11):
        return _side_region(x, False, LEFT_CALF, RIGHT_CALF)
    return REGION_NONE


def _load_outline(path: Path) -> Image.Image:
    luminance = Image.open(path).convert("L").resize(
        (BODY_WIDTH, BODY_HEIGHT), Image.Resampling.LANCZOS
    )
    alpha = luminance.point(
        lambda value: min(255, int((255 - value) * 1.45)) if value < 248 else 0
    )
    body = Image.new("RGBA", (BODY_WIDTH, BODY_HEIGHT), (66, 57, 63, 0))
    body.putalpha(alpha)
    return body


def _write_byte_array(handle, data: bytes, values_per_line: int = 16) -> None:
    for offset in range(0, len(data), values_per_line):
        chunk = data[offset : offset + values_per_line]
        handle.write("    " + ",".join(f"0x{value:02x}" for value in chunk) + ",\n")


def _rgb565a8_bytes(image: Image.Image) -> bytes:
    color = bytearray()
    alpha = bytearray()
    for red, green, blue, opacity in image.get_flattened_data():
        rgb565 = ((red & 0xF8) << 8) | ((green & 0xFC) << 3) | (blue >> 3)
        color.extend((rgb565 & 0xFF, rgb565 >> 8))
        alpha.append(opacity)
    return bytes(color + alpha)


def _write_base_c(path: Path, image: Image.Image) -> None:
    data = _rgb565a8_bytes(image)
    with path.open("w", encoding="utf-8", newline="\n") as handle:
        handle.write(
            "#include \"lvgl.h\"\n\n"
            "#ifndef LV_ATTRIBUTE_MEM_ALIGN\n#define LV_ATTRIBUTE_MEM_ALIGN\n#endif\n\n"
            "#ifndef LV_ATTRIBUTE_FITNESS_MUSCLE_BASE\n"
            "#define LV_ATTRIBUTE_FITNESS_MUSCLE_BASE\n#endif\n\n"
            "static const LV_ATTRIBUTE_MEM_ALIGN LV_ATTRIBUTE_LARGE_CONST "
            "LV_ATTRIBUTE_FITNESS_MUSCLE_BASE\n"
            "uint8_t fitness_muscle_base_map[] = {\n"
        )
        _write_byte_array(handle, data)
        handle.write(
            "};\n\n"
            "const lv_image_dsc_t fitness_muscle_base = {\n"
            "    .header = {\n"
            "        .magic = LV_IMAGE_HEADER_MAGIC,\n"
            "        .cf = LV_COLOR_FORMAT_RGB565A8,\n"
            "        .flags = 0,\n"
            f"        .w = {CANVAS_WIDTH},\n"
            f"        .h = {CANVAS_HEIGHT},\n"
            f"        .stride = {CANVAS_WIDTH * 2},\n"
            "        .reserved_2 = 0,\n"
            "    },\n"
            "    .data_size = sizeof(fitness_muscle_base_map),\n"
            "    .data = fitness_muscle_base_map,\n"
            "    .reserved = NULL,\n"
            "};\n"
        )


def _build_region_map(source: Path) -> bytes:
    regions = bytearray([REGION_NONE] * (CANVAS_WIDTH * CANVAS_HEIGHT))
    views = (
        (source / "indexed" / "front_indexed.png", FRONT_X, _map_front),
        (source / "indexed" / "back_indexed.png", BACK_X, _map_back),
    )
    for path, x_offset, mapper in views:
        indexed = Image.open(path).convert("L").resize(
            (BODY_WIDTH, BODY_HEIGHT), Image.Resampling.NEAREST
        )
        pixels = indexed.load()
        for y in range(BODY_HEIGHT):
            row = (BODY_Y + y) * CANVAS_WIDTH + x_offset
            for x in range(BODY_WIDTH):
                regions[row + x] = mapper(pixels[x, y], x)
    return bytes(regions)


def _write_regions_c(path: Path, regions: bytes) -> None:
    with path.open("w", encoding="utf-8", newline="\n") as handle:
        handle.write(
            "#include \"fitness_muscle_regions.h\"\n\n"
            "const uint8_t fitness_muscle_region_map"
            "[FITNESS_MUSCLE_REGION_WIDTH * FITNESS_MUSCLE_REGION_HEIGHT] = {\n"
        )
        _write_byte_array(handle, regions)
        handle.write("};\n")


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--output", type=Path, default=Path("main/assets"))
    args = parser.parse_args()

    source = args.source.resolve()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)

    canvas = Image.new("RGBA", (CANVAS_WIDTH, CANVAS_HEIGHT), (255, 255, 255, 0))
    canvas.alpha_composite(_load_outline(source / "base" / "front_base.png"), (FRONT_X, BODY_Y))
    canvas.alpha_composite(_load_outline(source / "base" / "back_base.png"), (BACK_X, BODY_Y))
    canvas.save(output / "fitness_muscle_base.png")

    _write_base_c(output / "fitness_muscle_base.c", canvas)
    _write_regions_c(output / "fitness_muscle_regions.c", _build_region_map(source))


if __name__ == "__main__":
    main()

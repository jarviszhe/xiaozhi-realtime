"""Build an offline UI font from the pinned component CBIN and actual UI text.

Outputs belong in the build directory. No font download or vendor mutation.
Fail on missing glyphs so new Chinese UI strings cannot silently disappear.
"""
import argparse
import base64
import importlib.util
from pathlib import Path
import re
import struct


def scaled(glyph, scale):
    """Resample the packed 4-bit glyph without a build-time imaging dependency."""
    result = dict(glyph)
    width, height = glyph["box_w"], glyph["box_h"]
    target_w, target_h = round(width * scale), round(height * scale)
    raw = base64.b64decode(glyph["bitmap"])
    pixels = []
    for y in range(target_h):
        sy = min(height - 1, max(0, (y + .5) / scale - .5))
        y0 = int(sy)
        for x in range(target_w):
            sx = min(width - 1, max(0, (x + .5) / scale - .5))
            x0 = int(sx)
            def pixel(px, py):
                index = py * width + px
                return (raw[index // 2] >> (4 if index % 2 == 0 else 0)) & 15
            top = pixel(x0, y0) * (1 - sx + x0) + pixel(min(x0 + 1, width - 1), y0) * (sx - x0)
            bottom = pixel(x0, min(y0 + 1, height - 1)) * (1 - sx + x0) + pixel(min(x0 + 1, width - 1), min(y0 + 1, height - 1)) * (sx - x0)
            pixels.append(round(top * (1 - sy + y0) + bottom * (sy - y0)))
    result.update(adv_w=round(glyph["adv_w"] * scale), box_w=target_w, box_h=target_h,
                  ofs_x=round(glyph["ofs_x"] * scale), ofs_y=round(glyph["ofs_y"] * scale))
    if len(pixels) % 2:
        pixels.append(0)
    result["bitmap"] = base64.b64encode(bytes((a << 4) | b for a, b in zip(pixels[::2], pixels[1::2]))).decode()
    return result


def embolden(glyph, width):
    result = dict(glyph)
    old_w, height = glyph["box_w"], glyph["box_h"]
    if not old_w or not height:
        return result
    raw = base64.b64decode(glyph["bitmap"])
    pixels = []
    for y in range(height):
        for x in range(old_w + width):
            samples = [y*old_w + px for px in range(max(0, x-width), min(x+1, old_w))]
            pixels.append(max((raw[i//2] >> (4 if i % 2 == 0 else 0)) & 15 for i in samples))
    if len(pixels) % 2:
        pixels.append(0)
    result["box_w"] += width
    result["adv_w"] += width*16
    result["bitmap"] = base64.b64encode(bytes((a << 4) | b for a, b in zip(pixels[::2], pixels[1::2]))).decode()
    return result


def emit(font, codepoints, symbol, scale=1):
    glyphs = [font.glyph(c) for c in codepoints]
    missing = [chr(c) for c, glyph in zip(codepoints, glyphs) if glyph is None]
    if missing:
        raise ValueError("UI font missing codepoints: " + repr(missing))
    if scale != 1:
        glyphs = [scaled(g, scale) for g in glyphs]
    weight = 2 if symbol == 'phone_ui_clock' else 1 if symbol in ('phone_settings_font', 'phone_ui_title', 'phone_ui_timer') else 0
    if weight:
        glyphs = [embolden(g, weight) for g in glyphs]
    bitmap = bytearray()
    descriptors = ["{.bitmap_index=0,.adv_w=0,.box_w=0,.box_h=0,.ofs_x=0,.ofs_y=0}"]
    for glyph in glyphs:
        descriptors.append("{.bitmap_index=%d,.adv_w=%d,.box_w=%d,.box_h=%d,.ofs_x=%d,.ofs_y=%d}" % (
            len(bitmap), glyph["adv_w"], glyph["box_w"], glyph["box_h"], glyph["ofs_x"], glyph["ofs_y"]))
        bitmap.extend(base64.b64decode(glyph["bitmap"]))
    if len(bitmap) > (256 if symbol == 'phone_ui_content' else 96) * 1024:
        raise ValueError("UI font bitmap exceeds bounded font budget")
    result = [f'namespace {symbol}_data {{',
              'static const uint8_t bitmaps[] = {', ','.join(map(str, bitmap)), '};',
              'static const lv_font_fmt_txt_glyph_dsc_t glyphs[] = {', ',\n'.join(descriptors), '};',
              'static const uint16_t unicode[] = {', ','.join(str(c - 32) for c in codepoints), '};',
              'static const lv_font_fmt_txt_cmap_t cmap[] = {{',
              f'.range_start=32,.range_length={codepoints[-1] - 31},.glyph_id_start=1,',
              f'.unicode_list=unicode,.glyph_id_ofs_list=nullptr,.list_length={len(glyphs)},',
              '.type=LV_FONT_FMT_TXT_CMAP_SPARSE_TINY}};',
              'static const lv_font_fmt_txt_dsc_t descriptor = {',
              '.glyph_bitmap=bitmaps,.glyph_dsc=glyphs,.cmaps=cmap,.kern_dsc=nullptr,',
              f'.kern_scale=0,.cmap_num=1,.bpp={font.bpp},.kern_classes=0,.bitmap_format=0}};', '}',
              f'extern const lv_font_t {symbol} = {{',
              '.get_glyph_dsc=lv_font_get_glyph_dsc_fmt_txt,.get_glyph_bitmap=lv_font_get_bitmap_fmt_txt,',
              f'.line_height={round(font.line_height * scale)},.base_line={round(font.base_line * scale)},',
              '.subpx=LV_FONT_SUBPX_NONE,.underline_position=-2,.underline_thickness=1,',
              f'.dsc=&{symbol}_data::descriptor,.fallback=nullptr,.user_data=nullptr}};', '']
    return '\n'.join(result), len(bitmap)


def generate(fonts, source, output):
    provider = fonts / "scripts/glyph_provider.py"
    spec = importlib.util.spec_from_file_location("pinned_cbin_provider", provider)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    font = module.CbinFont.from_file(fonts / "cbin/font_noto_sans_common_16_4.bin")
    font.assert_wire_compatible()
    text = "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', source.read_text(encoding="utf8")))
    codepoints = sorted(set(range(32, 127)) | {ord(c) for c in text if ord(c) >= 32})
    glyphs = [font.glyph(c) for c in codepoints]
    missing = [chr(c) for c, glyph in zip(codepoints, glyphs) if glyph is None]
    if missing:
        raise ValueError("UI font missing codepoints: " + repr(missing))
    if len(glyphs) > 512 or codepoints[-1] - 32 > 65534:
        raise ValueError("UI font exceeds fixed glyph/cmap budget")
    result = ['// Generated by scripts/generate_phone_ui_font.py; do not edit.', '#include <lvgl.h>']
    total = 0
    for symbol, face, codes, scale in (
        ('phone_settings_font', font, codepoints, 1),
        ('phone_ui_small', font, codepoints, .75),
        ('phone_ui_title', font, codepoints, 1.25),
        ('phone_ui_clock', module.CbinFont.from_file(fonts / 'cbin/font_noto_sans_common_30_4.bin'), sorted(map(ord, ' -0123456789:')), 52/30),
        ('phone_ui_timer', module.CbinFont.from_file(fonts / 'cbin/font_noto_sans_common_30_4.bin'), sorted(map(ord, ' -0123456789:')), 1),
    ):
        face.assert_wire_compatible()
        generated, size = emit(face, codes, symbol, scale)
        result.append(generated)
        total += size
    # Compact full common Chinese face for arbitrary saved summaries. Fixed UI
    # subsets alone cannot cover future caller speech. Uncommon glyphs can use
    # the display's existing dynamic fallback at runtime.
    content = module.CbinFont.from_file(fonts / 'cbin/font_noto_sans_common_14_1.bin')
    content.assert_wire_compatible()
    content_codes = set()
    for cmap in content.cmaps:
        if cmap['kind'] in (1, 3):
            values = struct.unpack_from('<' + str(cmap['count']) + 'H', content.data, cmap['unicode'])
            content_codes.update(cmap['start'] + value for value in values)
        else:
            content_codes.update(range(cmap['start'], cmap['start'] + cmap['length']))
    content_codes = sorted(c for c in content_codes if c >= 32 and content.glyph_id(c))
    if len(content_codes) > 10000 or content_codes[-1]-32 > 65534:
        raise ValueError('Common content font exceeds bounded glyph/cmap budget')
    generated, size = emit(content, content_codes, 'phone_ui_content')
    result.append(generated)
    total += size
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text('\n'.join(result), encoding="utf8")
    print(f"Phone UI fonts: {len(glyphs)} glyphs, {total} bitmap bytes; all UI strings covered")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fonts", required=True, type=Path)
    parser.add_argument("--source", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    generate(args.fonts, args.source, args.output)

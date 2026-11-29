"""Offline settings must cover every rendered character before networking."""
import importlib.util
from pathlib import Path
import tempfile
import unittest
import re
import base64

ROOT = Path(__file__).resolve().parents[2]
FONTS = ROOT / "managed_components/78__xiaozhi-fonts"
SOURCE = ROOT / "main/boards/waveshare/esp32-s3-touch-lcd-3.5b/phone_settings_view.cc"
SPEC = importlib.util.spec_from_file_location("generate_phone_ui_font", ROOT / "scripts/generate_phone_ui_font.py")
MODULE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MODULE)


@unittest.skipUnless(FONTS.is_dir(), "requires pinned font component")
class PhoneUiFontTests(unittest.TestCase):
    def test_all_real_ui_strings_have_offline_glyphs(self):
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / "font.cc"
            MODULE.generate(FONTS, SOURCE, output)
            source = output.read_text(encoding="utf8")
            self.assertIn("phone_settings_font", source)
            self.assertLessEqual(int(re.search(r"\.line_height=(\d+)", source)[1]), 26)
            self.assertIn(".bpp=4", source)
            for name in ("phone_ui_small", "phone_ui_title", "phone_ui_clock", "phone_ui_timer", "phone_ui_content"):
                self.assertIn("extern const lv_font_t " + name + " =", source)
            content = source.split('namespace phone_ui_content_data {')[1]
            codes = {int(c)+32 for c in re.search(r'unicode\[\] = \{\s*([\d,]+)', content)[1].split(',')}
            self.assertTrue(set(map(ord, '预约明天下午送货之前需要电话联系')) <= codes)
            self.assertGreater(len(codes), 6500)
            self.assertIn('.bpp=1', content)

    def test_resampling_keeps_packed_bitmap_and_advance_consistent(self):
        # A non-square odd-sized glyph catches nibble/row-stride errors.
        glyph = dict(adv_w=48, box_w=3, box_h=2, ofs_x=-1, ofs_y=2,
                     bitmap=base64.b64encode(bytes([0x05, 0xFA, 0x30])).decode())
        for scale in (.75, 1.25, 52/30):
            result = MODULE.scaled(glyph, scale)
            self.assertEqual(result["adv_w"], round(48*scale))
            self.assertEqual(result["ofs_x"], round(-scale))
            self.assertEqual(len(base64.b64decode(result["bitmap"])),
                             (result["box_w"]*result["box_h"]+1)//2)

    def test_empty_space_resamples_without_reading_an_empty_bitmap(self):
        glyph = dict(adv_w=64, box_w=0, box_h=0, ofs_x=0, ofs_y=0, bitmap="")
        self.assertEqual(MODULE.scaled(glyph, 1.25)["bitmap"], "")

    def test_weight_expansion_never_bleeds_between_rows(self):
        glyph = dict(adv_w=48, box_w=3, box_h=2, ofs_x=-1, ofs_y=0,
                     bitmap=base64.b64encode(bytes([0x0F, 0x05, 0x00])).decode())
        bold = MODULE.embolden(glyph, 1)
        self.assertEqual(base64.b64decode(bold["bitmap"]), bytes([0x0F, 0xF0, 0x55, 0x00]))
        self.assertEqual(bold["adv_w"], 64)
        self.assertEqual(bold["box_w"], 4)
        self.assertEqual(bold["ofs_x"], -1)

    def test_missing_glyph_fails_build_instead_of_dropping_text(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / "view.cc"
            source.write_text('const char* text = "设置\U0010ffff";', encoding="utf8")
            with self.assertRaisesRegex(ValueError, "missing codepoints"):
                MODULE.generate(FONTS, source, root / "font.cc")
            self.assertFalse((root / "font.cc").exists())


if __name__ == "__main__":
    unittest.main()

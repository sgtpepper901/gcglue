import unittest
import struct

from gcglue.dol import create_sample_dol, parse_dol, validate_dol


class DolTests(unittest.TestCase):
    def test_sample_dol_parses_and_validates(self):
        image = parse_dol(create_sample_dol(), "sample.dol")

        self.assertEqual(image.entrypoint, 0x80003100)
        self.assertEqual(image.bss_address, 0x80003140)
        self.assertEqual(len(image.sections), 2)

        report = validate_dol(image)
        self.assertTrue(report.ok, report.to_dict())

    def test_bss_overlap_with_initialized_data_is_allowed(self):
        data = bytearray(create_sample_dol())
        struct.pack_into(">I", data, 0xD8, 0x80003120)
        struct.pack_into(">I", data, 0xDC, 0x60)
        image = parse_dol(bytes(data), "sample-overlap.dol")

        report = validate_dol(image)

        self.assertTrue(report.ok, report.to_dict())
        self.assertIn((0x80003140, 0x80003180), image.bss_zero_ranges())


if __name__ == "__main__":
    unittest.main()

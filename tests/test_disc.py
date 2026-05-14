import struct
import tempfile
import unittest
from pathlib import Path

from gcglue.disc import GC_DISC_MAGIC, extract_main_dol, load_disc_metadata
from gcglue.dol import create_sample_dol


class DiscTests(unittest.TestCase):
    def test_extract_main_dol_from_raw_gamecube_disc_header(self):
        sample = create_sample_dol()
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "sample.gcm"
            data = bytearray(0x500 + len(sample) + 64)
            data[0:4] = b"GCGP"
            data[4:6] = b"01"
            struct.pack_into(">I", data, 0x1C, GC_DISC_MAGIC)
            struct.pack_into(">I", data, 0x420, 0x500)
            data[0x500 : 0x500 + len(sample)] = sample
            path.write_bytes(data)

            metadata = load_disc_metadata(path)
            image = extract_main_dol(path)

            self.assertTrue(metadata.is_gamecube)
            self.assertEqual(metadata.main_dol_offset, 0x500)
            self.assertEqual(image.raw_size, len(sample))
            self.assertEqual(image.entrypoint, 0x80003100)

    def test_detects_nkit_marker_in_header_area(self):
        sample = create_sample_dol()
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "sample.nkit.iso"
            data = bytearray(0x500 + len(sample))
            data[0:4] = b"GCGP"
            data[4:6] = b"01"
            data[0x200:0x209] = b"NKIT v01."
            struct.pack_into(">I", data, 0x1C, GC_DISC_MAGIC)
            struct.pack_into(">I", data, 0x420, 0x500)
            data[0x500 : 0x500 + len(sample)] = sample
            path.write_bytes(data)

            metadata = load_disc_metadata(path)

            self.assertEqual(metadata.container, "nkit-iso")
            self.assertEqual(metadata.nkit_version, "NKIT v01.")


if __name__ == "__main__":
    unittest.main()

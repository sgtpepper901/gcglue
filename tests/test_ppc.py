import unittest

from gcglue.dol import create_sample_dol, parse_dol
from gcglue.ppc import FLAG_ENTRY, FLAG_PROLOGUE, discover_functions


class PpcDiscoveryTests(unittest.TestCase):
    def test_entry_and_prologue_are_discovered(self):
        image = parse_dol(create_sample_dol(), "sample.dol")
        functions = discover_functions(image)
        by_address = {function.address: function for function in functions}

        self.assertIn(0x80003100, by_address)
        self.assertTrue(by_address[0x80003100].flags & FLAG_ENTRY)
        self.assertTrue(by_address[0x80003100].flags & FLAG_PROLOGUE)


if __name__ == "__main__":
    unittest.main()

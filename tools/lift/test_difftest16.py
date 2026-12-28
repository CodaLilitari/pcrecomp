"""Exercise the full 16-bit memory comparison on a tiny synthetic input."""
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace

sys.path.insert(0, str(Path(__file__).resolve().parent))
import difftest16 as dt


class MemoryComparison(unittest.TestCase):
    def test_unchanged_memory_and_one_store(self):
        with tempfile.TemporaryDirectory() as tmp:
            code = Path(tmp) / 'sample.raw'
            # mov ax,bx leaves memory alone. mov byte [0x101],0x42 changes it.
            code.write_bytes(bytes.fromhex('89d8 c606010142'))
            tests = dt.collect(SimpleNamespace(raw=code, ne=None, offset=0,
                                               length=None, filter=None))
            self.assertEqual(len(tests), 2)
            expected = dt.reference(tests, 2)
            self.assertEqual(set(expected), {(0, 0), (0, 1), (1, 0), (1, 1)})
            self.assertNotEqual(expected[0, 0][2], expected[1, 0][2])
            self.assertEqual(dt.run_lifted(tests, tmp, 2), expected)
            # A dropped write must still be visible to the verifier.
            raw, _, text = tests[1]
            broken = dt.run_lifted([tests[0], (raw, '(void)cpu;', text)], tmp, 2)
            self.assertEqual(broken[1, 0][:2], expected[1, 0][:2])
            self.assertNotEqual(broken[1, 0][2], expected[1, 0][2])


if __name__ == '__main__':
    unittest.main()

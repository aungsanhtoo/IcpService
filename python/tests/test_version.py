import os
import re
import unittest

import icpservice


class VersionTest(unittest.TestCase):
    def test_version_matches_build(self):
        expected = os.environ.get("ICP_EXPECTED_VERSION")
        if expected:
            self.assertEqual(icpservice.version(), expected)
        else:
            self.assertRegex(icpservice.version(), re.compile(r"^\d+\.\d+\.\d+"))

    def test_last_error_is_empty_initially(self):
        self.assertEqual(icpservice.last_error(), "")


if __name__ == "__main__":
    unittest.main()

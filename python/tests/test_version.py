import os
import re
import threading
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
        # Per thread: a new thread has no error, whatever other tests left on theirs.
        seen = []
        thread = threading.Thread(target=lambda: seen.append(icpservice.last_error()))
        thread.start()
        thread.join()
        self.assertEqual(seen, [""])


if __name__ == "__main__":
    unittest.main()

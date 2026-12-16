"""Check the real mixed-format pull dispatcher without an HTTP connection."""
import unittest
from unittest.mock import Mock, patch

import wf_pull_client as pull


class MixedPull(unittest.TestCase):
    def test_native_v7_is_stored_separately_from_the_legacy_stitch(self):
        entries = [
            {"name": "seg_00001.aswf", "idx": 1, "bytes": 13, "format": 6, "finalized": True},
            {"name": "seg_00002.aswf", "idx": 2, "bytes": 17, "format": 7, "finalized": True},
            {"name": "seg_00003.aswf", "idx": 3, "bytes": 11, "format": 7, "finalized": False},
        ]
        stitch = Mock()
        stitch.log_temps.return_value = None
        with (
            patch.object(pull, "get_csrf", return_value="test"),
            patch.object(pull, "list_segments", return_value=entries),
            patch.object(pull, "fetch_one_stitch", return_value=("ok", 1, None, None)) as legacy,
            patch.object(pull, "fetch_one_filemode", return_value="ok") as native,
        ):
            self.assertEqual(pull.one_pass("host", "private", stitch), (2, 0))
        legacy.assert_called_once_with("host", stitch, entries[0], "test")
        native.assert_called_once_with("host", "private", entries[1], "test")


if __name__ == "__main__":
    unittest.main()

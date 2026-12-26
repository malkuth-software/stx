"""check_records agrees when the records agree outside the layout list and fails otherwise.

Each case builds a small stx_skia-shaped tree (tests/corpora.txt, tests/layout_corpora.txt and
recorded/<host>/corpora.json) in a temporary directory and runs the check over it.
"""
import contextlib
import io
import json
import pathlib
import tempfile
import unittest

import check_records


class RecordsTests(unittest.TestCase):
    def setUp(self) -> None:
        self.directory = tempfile.TemporaryDirectory()
        self.root = pathlib.Path(self.directory.name)
        (self.root / "tests").mkdir()
        (self.root / "tests" / "corpora.txt").write_text("# program, files\nprog a.raw b.raw\nlayout c.raw\n")
        (self.root / "tests" / "layout_corpora.txt").write_text("# layout\nc.raw pointer size\n")

    def tearDown(self) -> None:
        self.directory.cleanup()

    def record(self, host: str, files: dict[str, str]) -> None:
        path = self.root / "recorded" / host / "corpora.json"
        path.parent.mkdir(parents=True)
        path.write_text(json.dumps({"host": host, "files": files}))

    def run_check(self) -> tuple[int, str]:
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            status = check_records.main(["--root", str(self.root)])
        return status, output.getvalue()

    def test_layout_files_may_differ(self) -> None:
        self.record("one", {"a.raw": "1", "b.raw": "2", "c.raw": "3"})
        self.record("two", {"a.raw": "1", "b.raw": "2", "c.raw": "4"})
        status, output = self.run_check()
        self.assertEqual(status, 0, output)

    def test_any_other_difference_fails(self) -> None:
        self.record("one", {"a.raw": "1", "b.raw": "2", "c.raw": "3"})
        self.record("two", {"a.raw": "1", "b.raw": "5", "c.raw": "3"})
        status, output = self.run_check()
        self.assertEqual(status, 1)
        self.assertIn("b.raw: 2 digests", output)

    def test_a_missing_file_fails(self) -> None:
        self.record("one", {"a.raw": "1", "b.raw": "2", "c.raw": "3"})
        self.record("two", {"a.raw": "1", "c.raw": "3"})
        status, output = self.run_check()
        self.assertEqual(status, 1)
        self.assertIn("b.raw: not in the two record", output)

    def test_a_listed_file_that_is_not_a_corpus_file_fails(self) -> None:
        (self.root / "tests" / "layout_corpora.txt").write_text("c.raw pointer size\nd.raw gone\n")
        self.record("one", {"a.raw": "1", "b.raw": "2", "c.raw": "3"})
        self.record("two", {"a.raw": "1", "b.raw": "2", "c.raw": "3"})
        status, output = self.run_check()
        self.assertEqual(status, 1)
        self.assertIn("d.raw: listed in tests/layout_corpora.txt but not a corpus file", output)


if __name__ == "__main__":
    unittest.main()

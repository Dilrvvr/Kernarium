#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise restart timeout evidence using only a launcher stand-in."""

import io
import os
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stderr
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "integration" / "support"))
import launcher_sample  # noqa: E402


class LauncherSampleTests(unittest.TestCase):
    def test_live_child_is_sampled_beside_its_log(self) -> None:
        with (
            tempfile.TemporaryDirectory(prefix="launcher-sample-") as temp,
            subprocess.Popen([sys.executable, "-c", "import time; time.sleep(60)"]) as launcher,
        ):
            try:
                report = Path(temp) / "launcher.sample.txt"
                output = io.StringIO()
                with redirect_stderr(output):
                    launcher_sample.sample_launcher(launcher, report)
                self.assertTrue(report.is_file(), output.getvalue())
                text = report.read_text()
                self.assertRegex(text, rf"(?m)^Process:.*\[{launcher.pid}\]")
                self.assertIn("Call graph:", text)
                self.assertIn("Full launcher sample:", output.getvalue())
                self.assertIsNone(launcher.poll())
            finally:
                launcher.terminate()
                launcher.wait(timeout=10)

    def test_exited_child_is_never_sampled(self) -> None:
        with subprocess.Popen([sys.executable, "-c", "pass"]) as launcher:
            launcher.wait(timeout=10)
            with mock.patch.object(launcher_sample.subprocess, "run") as sample:
                launcher_sample.sample_launcher(launcher, Path("launcher.sample.txt"))
            sample.assert_not_called()

    def test_a_sampler_timeout_does_not_replace_the_boot_failure(self) -> None:
        with subprocess.Popen([sys.executable, "-c", "import time; time.sleep(60)"]) as launcher:
            try:
                with (
                    mock.patch.object(
                        launcher_sample.subprocess,
                        "run",
                        side_effect=subprocess.TimeoutExpired("sample", 8),
                    ) as sample,
                    redirect_stderr(io.StringIO()) as output,
                ):
                    launcher_sample.sample_launcher(launcher, Path("launcher.sample.txt"))
                self.assertEqual(sample.call_args.kwargs["timeout"], 8)
                self.assertIn("sample unavailable (TimeoutExpired)", output.getvalue())
                self.assertIsNone(launcher.poll())
            finally:
                launcher.terminate()
                launcher.wait(timeout=10)

    def test_excerpt_is_capped_and_the_report_is_intact(self) -> None:
        content = b"x" * launcher_sample.EXCERPT_BYTES + b"UNPRINTED"
        with tempfile.TemporaryDirectory() as temp:
            report = Path(temp) / "launcher.sample.txt"
            report.write_bytes(content)
            process = mock.Mock(pid=123)
            process.poll.return_value = None
            with (
                mock.patch.object(
                    launcher_sample.subprocess, "run", return_value=mock.Mock(returncode=0)
                ),
                redirect_stderr(io.StringIO()) as output,
            ):
                launcher_sample.sample_launcher(process, report)
            self.assertEqual(report.read_bytes(), content)
            self.assertEqual(output.getvalue().count("x" * launcher_sample.EXCERPT_BYTES), 1)
            self.assertNotIn("UNPRINTED", output.getvalue())
            self.assertIn(str(report), output.getvalue())

    def test_broken_output_does_not_replace_a_row_failure(self) -> None:
        process = mock.Mock(pid=123)
        process.poll.return_value = None
        output = mock.Mock()
        output.write.side_effect = BrokenPipeError()
        with (
            mock.patch.object(
                launcher_sample.subprocess, "run", return_value=mock.Mock(returncode=1)
            ),
            redirect_stderr(output),
        ):
            launcher_sample.sample_launcher(process, Path("launcher.sample.txt"))
        output.write.assert_called_once()

    def test_full_output_pipe_cannot_keep_the_row_waiting(self) -> None:
        reader, writer = os.pipe()
        try:
            with os.fdopen(writer, "w") as sink, redirect_stderr(sink):
                os.set_blocking(writer, False)
                with self.assertRaises(BlockingIOError):
                    for _ in range(256):
                        os.write(writer, b"x" * 4096)
                os.set_blocking(writer, True)
                launcher_sample.emit_sample("the sample must not block the row")
        finally:
            os.close(reader)


if __name__ == "__main__":
    unittest.main()

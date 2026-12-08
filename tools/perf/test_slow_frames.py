# SPDX-License-Identifier: 0BSD
import contextlib
import io
import tempfile
import unittest
from pathlib import Path

import slow_frames


class SlowFramesTest(unittest.TestCase):
    def test_reports_growing_stage_and_audio_event(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            header = "event,frame_id,time_us,duration_us,warmup,uptime_us\n"
            (root / "a.csv").write_text(header +
                "guest_swap,7,90000,0,0,90000\n"
                "guest_swap,8,115000,0,0,115000\n"
                "cpu_frame_us,7,115000,5000,0,115000\n"
                "gpu_cb,7,104000,2000,0,104000\n")
            (root / "b.csv").write_text(header +
                "guest_swap,7,90000,0,0,90000\n"
                "guest_swap,8,115000,0,0,115000\n"
                "cpu_frame_us,7,115000,9000,0,115000\n"
                "gpu_cb,7,104000,5000,0,104000\n"
                "gpu_cb,7,106000,4000,0,106000\n"
                "drawable_wait,7,115000,1500,0,115000\n"
                "shader_compile_us,7,115000,2000,0,115000\n")
            (root / "a.log").write_text("")
            (root / "b.log").write_text(
                "[audio] callbacks=3 wake_uptime_us=110000 starved_uptime_us=\n")
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                slow_frames.compare(root / "a.csv", root / "a.log",
                                    root / "b.csv", root / "b.log", 20)
            self.assertIn("cpu_ms +4.00 ms", out.getvalue())
            self.assertIn("gpu_ms +4.00 ms", out.getvalue())
            self.assertIn("audio_wake_late", out.getvalue())

    def test_frame_zero_stage_events_are_carried_to_first_swap_without_mutating_source(self):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "frames.csv"
            path.write_text("event,frame_id,time_us,duration_us,warmup,uptime_us\n"
                            "cpu_frame_us,0,1000,7000,0,1000\n"
                            "cpu_frame_us,1,1500,8000,0,1500\n"
                            "guest_swap,1,2000,0,0,2000\n"
                            "guest_swap,2,3000,0,0,3000\n")
            metrics = slow_frames.frame_metrics(path)
            self.assertEqual(metrics[1]["cpu_ms"], 7)
            self.assertEqual(metrics[2]["cpu_ms"], 8)


if __name__ == "__main__":
    unittest.main()

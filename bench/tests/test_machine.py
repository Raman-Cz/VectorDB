"""The watch over other programs must see their work, and must not count our own."""
import subprocess
import sys
import time
import unittest

import psutil

from bench.common.machine import OtherPrograms

WORK = "import time\nend = time.monotonic() + 1.5\nwhile time.monotonic() < end: pass"


class Watch(unittest.TestCase):
    def test_the_work_of_an_ended_child_is_ours_and_that_of_a_running_one_is_not(self):
        cores = psutil.cpu_count()
        busy = [sys.executable, "-c", WORK]
        quiet = min(self.percent_during(lambda: time.sleep(1.5)) for _ in range(3))
        ours = min(self.percent_during(lambda: self.run_side_by_side(busy, cores // 2)) for _ in range(3))
        self.assertLess(ours, quiet + 25)  # half of all cores worked, which is 50%

        other = [subprocess.Popen([sys.executable, "-c", "while True: pass"]) for _ in range(cores // 2)]
        try:
            self.assertGreater(self.percent_during(lambda: time.sleep(1.5)), 30)
        finally:
            for program in other:
                program.kill()
                program.wait()

    @staticmethod
    def percent_during(work) -> float:
        others = OtherPrograms()
        work()
        return others.percent()

    @staticmethod
    def run_side_by_side(command: list[str], count: int) -> None:
        for program in [subprocess.Popen(command) for _ in range(count)]:
            program.wait()


if __name__ == "__main__":
    unittest.main()

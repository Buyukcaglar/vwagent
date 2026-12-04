"""The CLI reports connection errors as 'error: ...' with exit 1 (regression: nested ftplib.all_errors
tuples in except clauses raised TypeError instead)."""
import os, socket, subprocess, sys, unittest

HOST = os.path.join(os.path.dirname(__file__), "..", "..", "host")


class CliErrors(unittest.TestCase):
    def test_unreachable_agent_exits_1_cleanly(self):
        probe = socket.socket()                     # the test needs nothing listening on 127.0.0.1:1339
        if probe.connect_ex(("127.0.0.1", 1339)) == 0:
            probe.close()
            self.skipTest("something listens on 127.0.0.1:1339")
        probe.close()
        env = dict(os.environ, VWA_HOST="127.0.0.1")
        p = subprocess.run([sys.executable, os.path.join(HOST, "vwa.py"), "--host", "127.0.0.1", "ping"],
                           capture_output=True, text=True, env=env, timeout=60)
        self.assertEqual(p.returncode, 1, p.stderr)
        self.assertIn("error:", p.stderr)
        self.assertNotIn("TypeError", p.stderr)


if __name__ == "__main__":
    unittest.main()

"""host/vwaldr.py must agree with common/ldrrec.h byte for byte: checked against the vectors the C test writes
(tests/run_c_tests.sh -> out/tests/ldr_vectors.txt), plus round trips and corruption."""
import os, sys, unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "host"))
import vwaldr  # noqa: E402

VECTORS = os.path.join(HERE, "..", "..", "out", "tests", "ldr_vectors.txt")


class Vectors(unittest.TestCase):
    @unittest.skipUnless(os.path.exists(VECTORS), "run tests/run_c_tests.sh first")
    def test_c_vectors(self):
        n = 0
        with open(VECTORS) as f:
            for line in f:
                rec_s, oks, boot, write, reason, after = line.rstrip("\n").split("|")
                r = vwaldr.parse(rec_s.encode())
                self.assertIsNotNone(r, rec_s)
                self.assertEqual(vwaldr.fmt(r).decode().rstrip("\n"), rec_s)
                slot, w, why, new = vwaldr.decide(r, [oks[0] == "1", oks[1] == "1"])
                self.assertEqual((slot or "0", str(int(w)), why), (boot, write, reason), line)
                self.assertEqual(vwaldr.fmt(new).decode().rstrip("\n"), after, line)
                n += 1
        self.assertGreater(n, 50)


class RoundTrip(unittest.TestCase):
    def rec(self):
        return vwaldr.Rec(seq=7, active="a", pending="b", slot=[vwaldr.Sums.of(b"k", b"u"), vwaldr.Sums.of(b"k2", b"u2")])

    def test_round_trip_and_corruption(self):
        b = vwaldr.fmt(self.rec())
        self.assertEqual(vwaldr.parse(b), self.rec())
        for i in range(len(b) - 1):
            bad = bytearray(b)
            bad[i] ^= 0x01
            self.assertIsNone(vwaldr.parse(bytes(bad)), i)
        self.assertIsNone(vwaldr.parse(b[:-5]))
        self.assertIsNone(vwaldr.parse(b""))

    def test_pending_tried_once_then_rolled_back(self):
        r = self.rec()
        slot, w, why, r = vwaldr.decide(r, [True, True])
        self.assertEqual((slot, why, r.tries), ("b", "trying-pending", 1))
        slot, w, why, r = vwaldr.decide(r, [True, True])
        self.assertEqual((slot, why, r.pending, r.failed), ("a", "rollback-unconfirmed", "-", "b"))

    def test_commit_only_what_booted(self):
        r = self.rec()
        self.assertEqual(vwaldr.commit(r.copy(), "a"), -1)
        c = r.copy()
        self.assertEqual(vwaldr.commit(c, "b"), 1)
        self.assertEqual((c.active, c.pending), ("b", "-"))
        self.assertEqual(vwaldr.stage(c, "b", "b", vwaldr.Sums.of(b"x", b"y")), -1)   # never over the running slot

    def test_commit_adopts_running_slot_when_active_damaged(self):
        r = vwaldr.Rec(seq=3, active="a", slot=[vwaldr.Sums.of(b"k", b"u"), vwaldr.Sums.of(b"k2", b"u2")])
        slot, w, why, r = vwaldr.decide(r, [False, True])
        self.assertEqual((slot, why), ("b", "active-damaged-using-other"))
        self.assertEqual(vwaldr.stage(r.copy(), "a", "b", vwaldr.Sums.of(b"x", b"y")), -1)
        self.assertEqual(vwaldr.commit(r, "b"), 1)
        self.assertEqual((r.active, r.pending), ("b", "-"))
        self.assertEqual(vwaldr.stage(r, "a", "b", vwaldr.Sums.of(b"x", b"y")), 1)
        f = vwaldr.Rec(seq=3, active="a", failed="b", slot=[vwaldr.Sums.of(b"k", b"u"), vwaldr.Sums.of(b"k2", b"u2")])
        self.assertEqual(vwaldr.commit(f, "b"), -1)
        self.assertEqual(vwaldr.REASONS[8], "try-not-recorded-using-active")


if __name__ == "__main__":
    unittest.main()

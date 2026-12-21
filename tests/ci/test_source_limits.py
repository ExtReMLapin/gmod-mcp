"""MSVC 2022 (the CI's compiler) refuses a string literal piece over 16380 bytes (error C2026); newer versions accept it, so a
text that grew only failed there. No raw string of the C++ sources may come near that."""
import pathlib, re, unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
LIMIT = 16000


class RawStringSize(unittest.TestCase):
    def test_no_raw_string_is_too_long_for_msvc(self):
        long, seen = [], 0
        for p in [f for d in ("src", "tests/native") for e in ("*.cpp", "*.h") for f in (ROOT / d).rglob(e)]:
            s = p.read_text(encoding="utf-8").replace("\r\n", "\n")
            for m in re.finditer(r'R"(\w*)\((.*?)\)\1"', s, re.S):
                seen += 1
                size = len(m[2].encode("utf-8"))
                if size > LIMIT:
                    long.append("%s:%d: %d bytes, split it" % (p.relative_to(ROOT).as_posix(), s.count("\n", 0, m.start()) + 1, size))
        self.assertGreater(seen, 5)  # the pattern still finds them
        self.assertEqual(long, [])


if __name__ == "__main__":
    unittest.main()

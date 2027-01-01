import ctypes
import os
from pathlib import Path
import resource
import subprocess
import tempfile
import time
import unittest


ROOT = Path(__file__).resolve().parents[1]
CC = os.environ.get("CC", "gcc")
GET_LINE = ctypes.CFUNCTYPE(
    ctypes.c_void_p, ctypes.c_uint, ctypes.POINTER(ctypes.c_uint), ctypes.c_void_p
)


class Location(ctypes.Structure):
    _fields_ = [("line", ctypes.c_uint), ("column", ctypes.c_uint)]


class Capture(ctypes.Structure):
    _fields_ = [("start", Location), ("end", Location)]

    def span(self):
        return (self.start.line, self.start.column), (self.end.line, self.end.column)


class RegexTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temporary = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temporary.cleanup)
        cls.build = Path(temporary.name)
        library = cls.build / "libmandrel.so"
        cls.allocations = cls.build / "allocations"
        subprocess.run(
            [CC, "-std=gnu11", "-O2", "-shared", "-fPIC", "regex.c", "-o", library],
            cwd=ROOT,
            check=True,
        )
        subprocess.run(
            [
                CC, "-std=gnu11", "-I.", "regex.c", "tests/allocations.c",
                "-Wl,--wrap=malloc,--wrap=calloc,--wrap=strdup,--wrap=free",
                "-o", cls.allocations,
            ],
            cwd=ROOT,
            check=True,
        )

        cls.lib = ctypes.CDLL(str(library))
        cls.lib.regex_compile.argtypes = [ctypes.c_char_p]
        cls.lib.regex_compile.restype = ctypes.c_void_p
        cls.lib.regex_search.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_uint]
        cls.lib.regex_search.restype = ctypes.c_int
        cls.lib.regex_search_with_callback.argtypes = [
            ctypes.c_void_p, GET_LINE, ctypes.c_void_p,
        ]
        cls.lib.regex_search_with_callback.restype = ctypes.c_int
        cls.lib.regex_free.argtypes = [ctypes.c_void_p]
        cls.lib.regex_free.restype = None
        cls.lib.regex_get_error.argtypes = []
        cls.lib.regex_get_error.restype = ctypes.c_char_p
        cls.captures = (Capture * 8).in_dll(cls.lib, "g_regexCaptureGroups")
        cls.capture_count = ctypes.c_int.in_dll(cls.lib, "g_regexNumCaptureGroups")

    def compile(self, pattern):
        compiled = self.lib.regex_compile(pattern)
        self.assertTrue(compiled, self.lib.regex_get_error())
        self.addCleanup(self.lib.regex_free, compiled)
        return compiled

    def search(self, pattern, text):
        compiled = self.compile(pattern)
        status = self.lib.regex_search(compiled, text, len(text))
        spans = [capture.span() for capture in self.captures[:self.capture_count.value]]
        return status, spans

    def assert_match(self, pattern, text, *spans):
        status, actual_spans = self.search(pattern, text)
        self.assertEqual(status, 1, self.lib.regex_get_error())
        self.assertEqual(actual_spans, list(spans))

    def test_backtracks_into_grouped_alternation(self):
        self.assert_match(b"(a|ab)c", b"abc", ((1, 1), (1, 4)), ((1, 1), (1, 3)))

    def test_backtracks_quantifier_against_entire_suffix(self):
        self.assert_match(b"a*aab", b"aaab", ((1, 1), (1, 5)))

    def test_greedy_repeat_consumes_more_than_127_characters(self):
        self.assert_match(b"a+", b"a" * 128, ((1, 1), (1, 129)))

    def test_long_repeat_followed_by_literal_keeps_leftmost_start(self):
        self.assert_match(b"a+b", b"a" * 128 + b"b", ((1, 1), (1, 130)))

    def test_capture_of_last_repetition(self):
        self.assert_match(b"(a)+", b"aa", ((1, 1), (1, 3)), ((1, 2), (1, 3)))

    def test_invalid_patterns_are_rejected(self):
        for pattern in (b"a)junk", b"*a"):
            with self.subTest(pattern=pattern):
                compiled = self.lib.regex_compile(pattern)
                if compiled:
                    self.lib.regex_free(compiled)
                self.assertIsNone(compiled)
                self.assertTrue(self.lib.regex_get_error())

    def allocation_run(self, fail_at, pattern, match, miss):
        result = subprocess.run(
            [self.allocations, str(fail_at), pattern, match, miss],
            capture_output=True,
            text=True,
            timeout=5,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        return tuple(map(int, result.stdout.split()))

    def test_compile_free_releases_every_allocation(self):
        _, live, valid = self.allocation_run(0, "abc", "abc", "c")
        self.assertEqual(valid, 1)
        self.assertEqual(live, 0)

    def test_allocation_failure_preserves_compile_contract(self):
        for pattern, match, miss in (
            ("(a)", "a", "b"),
            ("abc", "abc", "c"),
            ("a|b", "b", "c"),
            ("a+", "aaa", "b"),
        ):
            attempts, _, valid = self.allocation_run(0, pattern, match, miss)
            self.assertEqual(valid, 1)
            for fail_at in range(1, attempts + 1):
                with self.subTest(pattern=pattern, fail_at=fail_at):
                    _, live, valid = self.allocation_run(fail_at, pattern, match, miss)
                    self.assertEqual(valid, 1, "expected an error message or equivalent matching")
                    self.assertEqual(live, 0, "allocation left live after compile/free")

    def test_quantifier_preserves_match_or_reports_depth_error(self):
        text = b"a" * 252
        status, spans = self.search(b"(" + text + b")+", text)
        if status == 1:
            self.assertEqual(spans, [((1, 1), (1, 253))] * 2)
        else:
            self.assertLess(status, 0, "a matcher limit must be reported as an error")
            self.assertTrue(self.lib.regex_get_error())

    def test_flat_search_reaches_text_after_lone_carriage_return(self):
        status, _ = self.search(b"b", b"a\rb")
        self.assertEqual(status, 1)

    def test_empty_repeat_stops_and_preserves_capture(self):
        self.assert_match(b"(a?)+b", b"b", ((1, 1), (1, 2)), ((1, 1), (1, 1)))

    def test_callback_can_search_while_outer_match_has_live_choices(self):
        outer = self.compile(rb"(a|ab)\nc")
        inner = self.compile(b"(x)+")
        lines = [ctypes.create_string_buffer(line) for line in (b"ab", b"c")]
        nested_results = []

        @GET_LINE
        def get_line(number, length, _):
            if number == 2:
                nested_results.append(self.lib.regex_search(inner, b"xx", 2))
            if 1 <= number <= len(lines):
                line = lines[number - 1]
                length[0] = ctypes.sizeof(line) - 1
                return ctypes.addressof(line)
            return None

        status = self.lib.regex_search_with_callback(outer, get_line, None)
        self.assertEqual(status, 1)
        self.assertEqual(nested_results, [1])
        self.assertEqual(self.capture_count.value, 2)
        self.assertEqual(self.captures[0].span(), ((1, 1), (2, 2)))
        self.assertEqual(self.captures[1].span(), ((1, 1), (1, 3)))

    def test_flat_crlf_is_one_line_break(self):
        self.assert_match(rb"a\nb", b"a\r\nb", ((1, 1), (2, 2)))

    def test_flat_search_scales_with_line_count(self):
        compiled = self.compile(b"z")

        def cpu_time_per_search(line_count):
            text = b"x\n" * line_count
            start = time.process_time()
            calls = 0
            while True:
                status = self.lib.regex_search(compiled, text, len(text))
                self.assertEqual(status, 0)
                calls += 1
                elapsed = time.process_time() - start
                if elapsed >= 0.03:
                    return elapsed / calls

        small = min(cpu_time_per_search(4096) for _ in range(3))
        large = min(cpu_time_per_search(16384) for _ in range(3))
        # Quadrupling the input should take about 4x the time for a linear scan
        # and about 16x for a quadratic scan. Leave room for measurement noise.
        self.assertLess(large / small, 9, "CPU time ratio for 4x as many lines")

    def assert_compiles(self, *flags):
        result = subprocess.run(
            [CC, *flags, "-c", "regex.c", "-o", self.build / "regex.o"],
            cwd=ROOT,
            capture_output=True,
            text=True,
        )
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_no_function_frame_exceeds_matcher_stack_budget(self):
        self.assert_compiles("-std=gnu11", "-O2", "-Werror=frame-larger-than=16384")

    def test_compiles_as_c11(self):
        self.assert_compiles(
            "-std=c11", "-pedantic-errors",
            "-Werror=implicit-function-declaration", "-Werror=int-conversion",
        )


if __name__ == "__main__":
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    unittest.main()

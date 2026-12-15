#!/usr/bin/env python3

###############################################################
# Copyright 2026 Lawrence Livermore National Security, LLC
# (c.f. AUTHORS, NOTICE.LLNS, COPYING)
#
# This file is part of the Flux resource manager framework.
# For details, see https://github.com/flux-framework.
#
# SPDX-License-Identifier: LGPL-3.0
###############################################################

# Test the TAP output of the vendored pycotap test runner

import os
import re
import subprocess
import sys
import textwrap
import unittest

import subflux  # noqa: F401 - To set up PYTHONPATH
from pycotap import TAPTestRunner

# directory containing the pycotap package under test
TAPDIR = os.path.dirname(os.path.dirname(sys.modules["pycotap"].__file__))

HEADER = """\
import unittest
from pycotap import TAPTestRunner
"""

FOOTER = """
unittest.main(testRunner=TAPTestRunner())
"""

RESULT_RE = re.compile(r"^(ok|not ok) (\d+) (.*)$")


class TAPOutput:
    """Run a unittest script with TAPTestRunner and parse its output"""

    def __init__(self, body):
        env = dict(os.environ)
        path = env.get("PYTHONPATH")
        env["PYTHONPATH"] = TAPDIR + (os.pathsep + path if path else "")
        script = HEADER + textwrap.dedent(body) + FOOTER
        proc = subprocess.run(
            [sys.executable, "-c", script],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            universal_newlines=True,
        )
        self.returncode = proc.returncode
        self.stdout = proc.stdout
        self.stderr = proc.stderr
        self.results = []
        self.plan = None
        for line in self.stdout.splitlines():
            match = RESULT_RE.match(line)
            if match:
                self.results.append(
                    (match.group(1), int(match.group(2)), match.group(3))
                )
            elif line.startswith("1.."):
                self.plan = int(line[3:])

    def __str__(self):
        return "rc={}\nstdout:\n{}\nstderr:\n{}".format(
            self.returncode, self.stdout, self.stderr
        )


class TestPycotap(unittest.TestCase):
    def check(self, body, expected, success):
        """Run body and check its results against expected, a list of
        (result, test name, directive) tuples, and that the output is
        valid TAP: results are numbered from 1 and match the plan.
        """
        out = TAPOutput(body)
        msg = str(out)
        self.assertEqual(out.returncode == 0, success, msg)
        self.assertEqual(out.plan, len(expected), msg)
        numbers = [number for _, number, _ in out.results]
        self.assertEqual(numbers, list(range(1, len(expected) + 1)), msg)
        results = [(result, desc) for result, _, desc in out.results]
        self.assertEqual(results, expected, msg)
        return out

    def test_passing_subtests(self):
        self.check(
            """
            class T(unittest.TestCase):
                def test_a(self):
                    for i in range(3):
                        with self.subTest(i=i):
                            self.assertTrue(True)
            """,
            [("ok", "__main__.T.test_a")],
            success=True,
        )

    def test_failing_subtest(self):
        out = self.check(
            """
            class T(unittest.TestCase):
                def test_a(self):
                    with self.subTest(i=1):
                        self.assertEqual(1, 2)
                def test_b(self):
                    pass
            """,
            [("not ok", "__main__.T.test_a"), ("ok", "__main__.T.test_b")],
            success=False,
        )
        self.assertIn("(i=1)", out.stdout)
        self.assertIn("AssertionError: 1 != 2", out.stdout)

    def test_subtest_error(self):
        out = self.check(
            """
            class T(unittest.TestCase):
                def test_a(self):
                    with self.subTest(x="err"):
                        raise RuntimeError("boom")
            """,
            [("not ok", "__main__.T.test_a")],
            success=False,
        )
        self.assertIn("(x='err')", out.stdout)
        self.assertIn("RuntimeError: boom", out.stdout)

    def test_several_failing_subtests(self):
        out = self.check(
            """
            class T(unittest.TestCase):
                def test_a(self):
                    for i in range(4):
                        with self.subTest(i=i):
                            self.assertEqual(i % 2, 0)
                    self.assertEqual("body", "fails")
            """,
            [("not ok", "__main__.T.test_a")],
            success=False,
        )
        self.assertIn("(i=1)", out.stdout)
        self.assertIn("(i=3)", out.stdout)
        self.assertNotIn("(i=2)", out.stdout)
        self.assertIn("AssertionError: 'body' != 'fails'", out.stdout)

    def test_subtest_skips(self):
        self.check(
            """
            class T(unittest.TestCase):
                def test_a(self):
                    for i in range(2):
                        with self.subTest(i=i):
                            self.skipTest("reason " + str(i))
            """,
            [("ok", "__main__.T.test_a # SKIP (i=0): reason 0; (i=1): reason 1")],
            success=True,
        )

    def test_subtest_skip_and_failure(self):
        self.check(
            """
            class T(unittest.TestCase):
                def test_a(self):
                    with self.subTest(i=0):
                        self.skipTest("skipped")
                    with self.subTest(i=1):
                        self.fail("failed")
            """,
            [("not ok", "__main__.T.test_a")],
            success=False,
        )

    def test_subtest_failure_then_skip(self):
        out = self.check(
            """
            class T(unittest.TestCase):
                def test_a(self):
                    with self.subTest(i=0):
                        self.assertEqual(1, 2)
                    self.skipTest("later")
            """,
            [("not ok", "__main__.T.test_a")],
            success=False,
        )
        self.assertIn("(i=0)", out.stdout)

    def test_subtest_skip_then_skip(self):
        self.check(
            """
            class T(unittest.TestCase):
                def test_a(self):
                    with self.subTest(i=0):
                        self.skipTest("a")
                    self.skipTest("b")
            """,
            [("ok", "__main__.T.test_a # SKIP (i=0): a; b")],
            success=True,
        )

    def test_expected_failure_in_subtest(self):
        self.check(
            """
            class T(unittest.TestCase):
                @unittest.expectedFailure
                def test_a(self):
                    with self.subTest(i=0):
                        self.assertEqual(1, 2)
            """,
            [("ok", "__main__.T.test_a")],
            success=True,
        )

    def test_unexpected_success(self):
        out = self.check(
            """
            class T(unittest.TestCase):
                @unittest.expectedFailure
                def test_a(self):
                    pass
                def test_b(self):
                    pass
            """,
            [("not ok", "__main__.T.test_a"), ("ok", "__main__.T.test_b")],
            success=False,
        )
        self.assertIn("unexpected success", out.stdout)

    def test_class_fixture_errors(self):
        out = self.check(
            """
            class A(unittest.TestCase):
                def test_a(self):
                    pass
            class B(unittest.TestCase):
                @classmethod
                def setUpClass(cls):
                    raise RuntimeError("setUpClass failed")
                def test_b(self):
                    pass
            class C(unittest.TestCase):
                @classmethod
                def tearDownClass(cls):
                    raise RuntimeError("tearDownClass failed")
                def test_c(self):
                    pass
            """,
            [
                ("ok", "__main__.A.test_a"),
                ("not ok", "setUpClass (__main__.B)"),
                ("ok", "__main__.C.test_c"),
                ("not ok", "tearDownClass (__main__.C)"),
            ],
            success=False,
        )
        self.assertIn("RuntimeError: setUpClass failed", out.stderr)
        self.assertIn("RuntimeError: tearDownClass failed", out.stderr)

    def test_class_skip(self):
        self.check(
            """
            class A(unittest.TestCase):
                def test_a(self):
                    pass
            class B(unittest.TestCase):
                @classmethod
                def setUpClass(cls):
                    raise unittest.SkipTest("not supported")
                def test_b(self):
                    pass
            """,
            [
                ("ok", "__main__.A.test_a"),
                ("ok", "setUpClass (__main__.B) # SKIP not supported"),
            ],
            success=True,
        )


if __name__ == "__main__":
    unittest.main(testRunner=TAPTestRunner())

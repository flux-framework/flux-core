#!/usr/bin/env python3

###############################################################
# Copyright 2014 Lawrence Livermore National Security, LLC
# (c.f. AUTHORS, NOTICE.LLNS, COPYING)
#
# This file is part of the Flux resource manager framework.
# For details, see https://github.com/flux-framework.
#
# SPDX-License-Identifier: LGPL-3.0
###############################################################

import gc
import os
import signal
import tempfile
import time
import unittest
from pathlib import Path

import flux
from subflux import rerun_under_flux


def __flux_size():
    return 2


class TestTimer(unittest.TestCase):
    @classmethod
    def setUpClass(self):
        self.f = flux.Flux()

    def test_timer_add_negative(self):
        """Add a negative timer"""
        with self.assertRaises(EnvironmentError):
            self.f.timer_watcher_create(
                -500, lambda x, y: x.fatal_error("timer should not run")
            )

    def test_s1_0_timer_add(self):
        """Add a timer"""
        with self.f.timer_watcher_create(
            10000, lambda x, y, z, w: x.fatal_error("timer should not run")
        ) as tid:
            self.assertIsNotNone(tid)

    def test_s1_1_timer_remove(self):
        """Remove a timer"""
        to = self.f.timer_watcher_create(
            10000, lambda x, y: x.fatal_error("timer should not run")
        )
        to.stop()
        to.destroy()

    def test_timer_with_reactor(self):
        """Register a timer and run the reactor to ensure it can stop it"""
        timer_ran = [False]

        def cb(x, y, z, w):
            timer_ran[0] = True
            x.reactor_stop()

        with self.f.timer_watcher_create(0.1, cb) as timer:
            self.assertIsNotNone(timer, msg="timeout create")
            ret = self.f.reactor_run()
            self.assertEqual(ret, 0, msg="Reactor exit")
            self.assertTrue(timer_ran[0], msg="Timer did not run successfully")

    def test_timer_reset(self):
        called = False

        def cb(handle, watcher, revents, args):
            nonlocal called
            called = True

        with self.f.timer_watcher_create(10, cb) as w:
            w.reset(0.01)
            self.assertTrue(w.is_active())
            t0 = time.time()
            self.f.reactor_run()
            self.assertTrue(called)
            self.assertLess(time.time() - t0, 5)

    def test_timer_reset_stopped(self):
        called = False

        def cb(handle, watcher, revents, args):
            nonlocal called
            called = True

        with self.f.timer_watcher_create(10, cb) as w:
            w.stop()
            w.reset(0.01)
            self.assertTrue(w.is_active())
            t0 = time.time()
            self.f.reactor_run()
            self.assertTrue(called)
            self.assertLess(time.time() - t0, 5)

    def test_timer_reset_invalid(self):
        with self.f.timer_watcher_create(100, lambda *x: None) as w:
            with self.assertRaises(OSError):
                w.reset(0.1, repeat=-1)

    def test_timer_callback_exception(self):
        def cb(x, y, z, w):
            raise RuntimeError("this is a test")

        with self.f.timer_watcher_create(0.01, cb):
            with self.assertRaises(RuntimeError):
                self.f.reactor_run()

    def test_msg_watcher_unicode(self):
        with self.f.msg_watcher_create(
            lambda handle, x, y, z: handle.fatal_error("cb should not run"),
            topic_glob="foo.*",
        ) as mw:
            self.assertIsNotNone(mw)

    def test_msg_watcher_bytes(self):
        with self.f.msg_watcher_create(
            lambda handle, x, y, z: handle.fatal_error("cb should not run"),
            topic_glob=b"foo.*",
        ) as mw:
            self.assertIsNotNone(mw)

    def test_msg_watcher_rolemask(self):
        with self.f.msg_watcher_create(
            lambda handle, x, y, z: handle.fatal_error("cb should not run"),
            topic_glob="foo.*",
            rolemask=flux.constants.FLUX_ROLE_ALL,
        ) as mw:
            self.assertIsNotNone(mw)


class TestSignal(unittest.TestCase):
    @classmethod
    def setUpClass(self):
        self.f = flux.Flux()

    def test_signal_watcher_invalid(self):
        """Add an invalid signal"""
        with self.assertRaises(EnvironmentError):
            self.f.signal_watcher_create(
                -500, lambda x, y: x.fatal_error("signal should not fire")
            )
        with self.assertRaises(EnvironmentError):
            self.f.signal_watcher_create(
                0, lambda x, y: x.fatal_error("signal should not fire")
            )
        with self.assertRaises(EnvironmentError):
            self.f.signal_watcher_create(
                500, lambda x, y: x.fatal_error("signal should not fire")
            )

    def test_s0_signal_watcher_add(self):
        """Add a signal watcher"""
        with self.f.signal_watcher_create(
            2, lambda x, y, z, w: x.fatal_error("signal should not fire")
        ) as sigw:
            self.assertIsNotNone(sigw)

    def test_s1_signal_watcher_remove(self):
        """Remove a timer"""
        sigw = self.f.signal_watcher_create(
            2, lambda x, y: x.fatal_error("signal should not fire")
        )
        sigw.stop()
        sigw.destroy()

    def test_signal_watcher(self):
        cb_called = False

        def cb(handle, watcher, signum, args):
            nonlocal cb_called
            cb_called = True
            handle.reactor_stop()

        def raise_signal(handle, watcher, revents, args):
            os.kill(os.getpid(), signal.SIGUSR1)

        def stop(h, w, r, y):
            h.reactor_stop()

        with self.f.signal_watcher_create(signal.SIGUSR1, cb) as watcher:
            self.assertIsNotNone(watcher, msg="signalWatcher create")
            to1 = self.f.timer_watcher_create(0.10, raise_signal)
            to2 = self.f.timer_watcher_create(0.15, stop)
            to1.start()
            to2.start()
            rc = self.f.reactor_run()
            self.assertTrue(rc >= 0, msg="reactor exit")
            self.assertTrue(cb_called, "Signal Watcher Called")

    def test_signal_watcher_exception(self):
        def signal_cb(handle, watcher, signum, args):
            raise RuntimeError(f"got signal {signum}")

        def raise_signal(handle, watcher, revents, args):
            os.kill(os.getpid(), signal.SIGUSR2)

        #  Create new Flux handle to avoid potential stale state in
        #  self.f handle. (makes test unreliable)
        h = flux.Flux()
        with h.signal_watcher_create(signal.SIGUSR2, signal_cb):
            h.timer_watcher_create(0.05, raise_signal).start()
            with self.assertRaises(RuntimeError):
                rc = h.reactor_run()
                self.assertTrue(rc < 0)


class TestFdWatcher(unittest.TestCase):
    @classmethod
    def setUpClass(self):
        self.f = flux.Flux()

    def test_fd_watcher(self):
        def fd_cb(handle, watcher, fd, revents, _args):
            reader = os.fdopen(fd)
            self.assertEqual(reader.read(), "a")
            handle.reactor_stop()

        def timer_cb(handle, watcher, revents, _args):
            handle.reactor_stop_error()

        tw = self.f.timer_watcher_create(5, timer_cb)
        tw.start()

        fdr, fdw = os.pipe()
        os.set_blocking(fdr, False)
        writer = os.fdopen(fdw, "w")
        with self.f.fd_watcher_create(fdr, fd_cb) as fdw:
            writer.write("a")
            writer.flush()
            rc = self.f.reactor_run()
            self.assertTrue(rc >= 0)

    def test_fd_watcher_exception(self):
        def fd_cb(handle, watcher, fd, revents, _args):
            raise RuntimeError

        def timer_cb(handle, watcher, revents, _args):
            handle.reactor_stop()

        tw = self.f.timer_watcher_create(5, timer_cb)
        tw.start()

        fdr, fdw = os.pipe()
        writer = os.fdopen(fdw, "w")
        with self.f.fd_watcher_create(fdr, fd_cb) as fdw:
            with self.assertRaises(RuntimeError):
                writer.write("a")
                writer.flush()
                rc = self.f.reactor_run()
                self.assertTrue(rc < 0)


class TestWatcherMethods(unittest.TestCase):
    @classmethod
    def setUpClass(self):
        self.f = flux.Flux()

    def test_is_active(self):
        w = self.f.timer_watcher_create(10, lambda *x: None)
        self.assertFalse(w.is_active())
        w.start()
        self.assertTrue(w.is_active())
        w.stop()
        self.assertFalse(w.is_active())
        w.destroy()

    def test_is_referenced(self):
        with self.f.timer_watcher_create(10, lambda *x: None) as w:
            self.assertTrue(w.is_referenced())
            w.unref()
            self.assertFalse(w.is_referenced())
            w.ref()
            self.assertTrue(w.is_referenced())

    def test_next_wakeup_timer(self):
        with self.f.timer_watcher_create(100, lambda *x: None) as w:
            #  next_wakeup is relative to the reactor's cached time, so
            #  only check that it is roughly 100s in the future.
            self.assertAlmostEqual(w.next_wakeup() - time.time(), 100, delta=5)

    def test_next_wakeup_invalid(self):
        with self.f.idle_watcher_create() as w:
            with self.assertRaises(OSError):
                w.next_wakeup()

    def test_timer_again(self):
        count = 0

        def cb(handle, watcher, revents, args):
            nonlocal count
            count += 1
            if count == 3:
                watcher.stop()

        #  again() on a repeating timer starts it
        w = self.f.timer_watcher_create(100, cb, repeat=0.01)
        self.assertFalse(w.is_active())
        self.assertIs(w.again(), w)
        self.assertTrue(w.is_active())
        self.assertLess(w.next_wakeup() - time.time(), 5)
        self.f.reactor_run()
        self.assertEqual(count, 3)
        w.destroy()

    def test_timer_again_no_repeat(self):
        #  again() on a timer with no repeat value stops it
        with self.f.timer_watcher_create(100, lambda *x: None) as w:
            self.assertTrue(w.is_active())
            w.again()
            self.assertFalse(w.is_active())


class TestPeriodicWatcher(unittest.TestCase):
    @classmethod
    def setUpClass(self):
        self.f = flux.Flux()

    def test_periodic_invalid(self):
        with self.assertRaises(OSError):
            self.f.periodic_watcher_create(-1, lambda *x: None)
        with self.assertRaises(OSError):
            self.f.periodic_watcher_create(0, lambda *x: None, interval=-1)

    def test_periodic_oneshot(self):
        result = []

        def cb(handle, watcher, revents, args):
            result.append(args)

        t0 = time.time()
        with self.f.periodic_watcher_create(t0 + 0.1, cb, args="foo") as w:
            self.assertAlmostEqual(w.next_wakeup(), t0 + 0.1, places=3)
            self.f.reactor_run()
            self.assertFalse(w.is_active())
        self.assertEqual(result, ["foo"])
        self.assertGreaterEqual(time.time(), t0 + 0.1)

    def test_periodic_interval(self):
        count = 0

        def cb(handle, watcher, revents, args):
            nonlocal count
            count += 1
            if count == 3:
                watcher.stop()

        with self.f.periodic_watcher_create(0, cb, interval=0.01):
            self.f.reactor_run()
        self.assertEqual(count, 3)

    def test_periodic_reset(self):
        called = False

        def cb(handle, watcher, revents, args):
            nonlocal called
            called = True

        w = self.f.periodic_watcher_create(time.time() + 100, cb)
        next_wakeup = time.time() + 0.1
        self.assertIs(w.reset(next_wakeup), w)
        self.assertTrue(w.is_active())
        self.assertAlmostEqual(w.next_wakeup(), next_wakeup, places=3)
        self.f.reactor_run()
        self.assertTrue(called)
        w.destroy()

    def test_periodic_reset_invalid(self):
        with self.f.periodic_watcher_create(time.time() + 100, lambda *x: None) as w:
            with self.assertRaises(OSError):
                w.reset(time.time() + 100, interval=-1)

    def test_periodic_exception(self):
        def cb(handle, watcher, revents, args):
            raise RuntimeError("periodic watcher test")

        with self.f.periodic_watcher_create(time.time(), cb):
            with self.assertRaises(RuntimeError):
                self.f.reactor_run()


class TestStatWatcher(unittest.TestCase):
    @classmethod
    def setUpClass(self):
        self.f = flux.Flux()

    def setUp(self):
        self.tmpdir = tempfile.TemporaryDirectory()
        self.path = os.path.join(self.tmpdir.name, "testfile")
        #  Fail the test instead of hanging if a stat watcher never fires
        self.timeout = self.f.timer_watcher_create(
            10, lambda h, w, r, a: h.reactor_stop_error()
        ).start()

    def tearDown(self):
        self.timeout.destroy()
        self.tmpdir.cleanup()

    def run_steps(self, steps):
        """Run each step in turn, starting with the first immediately
        and each subsequent step after the stat watcher fires.
        Return the list of sizes seen by the stat watcher callback.
        """
        sizes = []

        def cb(handle, watcher, revents, args):
            try:
                sizes.append(os.stat(watcher.path).st_size)
            except FileNotFoundError:
                sizes.append(None)
            if steps:
                steps.pop(0)()
            else:
                handle.reactor_stop()

        with self.f.stat_watcher_create(self.path, cb, interval=0.1) as w:
            self.assertEqual(w.path, self.path)
            steps.pop(0)()
            rc = self.f.reactor_run()
            self.assertTrue(rc >= 0)
        return sizes

    def append(self, data):
        with open(self.path, "a") as fp:
            fp.write(data)

    def test_stat_watcher_create_modify_remove(self):
        sizes = self.run_steps(
            [
                lambda: self.append(""),
                lambda: self.append("hello\n"),
                lambda: os.truncate(self.path, 0),
                lambda: os.unlink(self.path),
            ]
        )
        self.assertEqual(sizes, [0, 6, 0, None])

    def test_stat_watcher_path_types(self):
        for path in (self.path, Path(self.path), os.fsencode(self.path)):
            with self.f.stat_watcher_create(path, lambda *x: None) as w:
                self.assertIsInstance(w.path, str)
                self.assertEqual(w.path, self.path)

    def test_stat_watcher_path_nul(self):
        for path in ("a\0b", b"a\0b"):
            with self.assertRaises(ValueError):
                self.f.stat_watcher_create(path, lambda *x: None)

    def test_stat_watcher_args(self):
        result = []

        def cb(handle, watcher, revents, args):
            result.append(args)
            handle.reactor_stop()

        with self.f.stat_watcher_create(self.path, cb, interval=0.1, args="foo"):
            self.append("")
            self.f.reactor_run()
        self.assertEqual(result, ["foo"])

    def test_stat_watcher_exception(self):
        def cb(handle, watcher, revents, args):
            raise RuntimeError("stat watcher test")

        with self.f.stat_watcher_create(self.path, cb, interval=0.1):
            self.append("")
            with self.assertRaises(RuntimeError):
                self.f.reactor_run()


class TestIssue3973(unittest.TestCase):
    @classmethod
    def setUpClass(self):
        self.f = flux.Flux()

    def test_watcher_gc(self):
        cb_called = 0

        def cb(handle, watcher, revents, _args):
            nonlocal cb_called
            cb_called = cb_called + 1
            if cb_called == 1:
                gc.collect()
            elif cb_called == 5:
                handle.reactor_stop()

        def cb_abort(handle, watcher, revents, _args):
            raise RuntimeError("cb_abort should not be called")

        #  Create a watcher with no local reference
        self.f.timer_watcher_create(0.0, cb, repeat=0.05).start()

        #  Timeout/abort after 5s
        self.f.timer_watcher_create(5.0, cb_abort).start()
        self.f.reactor_run()

        #  callback should have been called 5 times, not less
        self.assertTrue(cb_called == 5)


if __name__ == "__main__":
    if rerun_under_flux(__flux_size()):
        from pycotap import TAPTestRunner

        unittest.main(testRunner=TAPTestRunner())


# vi: ts=4 sw=4 expandtab

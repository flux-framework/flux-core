#!/usr/bin/env python3
###############################################################
# Copyright 2024 Lawrence Livermore National Security, LLC
# (c.f. AUTHORS, NOTICE.LLNS, COPYING)
#
# This file is part of the Flux resource manager framework.
# For details, see https://github.com/flux-framework.
#
# SPDX-License-Identifier: LGPL-3.0
###############################################################

import errno
import threading
import unittest

import flux
from flux.abc import JournalConsumerBase
from flux.constants import FLUX_MSGTYPE_REQUEST
from flux.future import _THEN_HANDLES
from flux.job import JobspecV1, JournalConsumer
from subflux import rerun_under_flux


def __flux_size():
    return 2


def waitall(flux_handle):
    while True:
        try:
            flux.job.wait(flux_handle)
        except OSError as exc:
            if exc.errno == errno.ECHILD:
                # No more jobs to wait for
                break


def is_sorted(events):
    return all(
        events[index].timestamp <= events[index + 1].timestamp
        for index in range(len(events) - 1)
    )


class ActiveJobs:
    """Context manager which keeps running and held jobs active

    On exit, all jobs are canceled and waited for.
    """

    def __init__(self, handle, nrunning=1, nheld=4):
        self.handle = handle
        self.nrunning = nrunning
        self.nheld = nheld
        self.running = []
        self.held = []

    def __enter__(self):
        jobspec = JobspecV1.from_command(["sleep", "inf"])
        for i in range(self.nrunning):
            self.running.append(flux.job.submit(self.handle, jobspec, waitable=True))
        for i in range(self.nheld):
            self.held.append(
                flux.job.submit(
                    self.handle,
                    jobspec,
                    urgency=flux.constants.FLUX_JOB_URGENCY_HOLD,
                    waitable=True,
                )
            )
        for jobid in self.running:
            flux.job.event_wait(self.handle, jobid, "start")
        for jobid in self.held:
            flux.job.event_wait(self.handle, jobid, "priority")
        return self

    def __exit__(self, *args):
        for jobid in self.running + self.held:
            flux.job.cancel(self.handle, jobid)
        for jobid in self.running + self.held:
            flux.job.wait(self.handle, jobid)


def poll_until_sentinel(consumer, timeout=5.0):
    """Return list of events received before the sentinel"""
    events = []
    while True:
        event = consumer.poll(timeout=timeout)
        if event.is_empty():
            return events
        events.append(event)


class FilteredJournalConsumer(JournalConsumer):
    """JournalConsumer which sends an allow filter in the request"""

    def __init__(self, flux_handle, allow, **kwargs):
        self.allow = allow
        super().__init__(flux_handle, **kwargs)

    @property
    def request_payload(self):
        return {"full": self.full, "allow": self.allow}


class BadJournalConsumer(JournalConsumer):
    """JournalConsumer which sends its request to a nonexistent service"""

    def __init__(self, flux_handle):
        JournalConsumerBase.__init__(self, flux_handle, "job-manager.nonexistent")


def traceback_depth(exc):
    depth = 0
    tb = exc.__traceback__
    while tb is not None:
        depth += 1
        tb = tb.tb_next
    return depth


class FakeJournalService:
    """Fake journal service which sends a canned list of responses

    The service runs a reactor on its own handle in a separate thread.
    After sending all responses it terminates the stream with ENODATA.
    If no request arrives within a timeout, the service exits, so a
    test that fails before sending a request does not hang. The service
    name is always unregistered, so a later test can register it again.
    """

    topic = "fakejournal.journal"

    def __init__(self, responses):
        self.responses = responses
        self.error = None
        self.ready = threading.Event()
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()
        if not self.ready.wait(timeout=10.0):
            raise TimeoutError("fake journal service did not start")
        if self.error is not None:
            raise self.error

    def request_cb(self, handle, watcher, msg, arg):
        for resp in self.responses:
            handle.respond(msg, resp)
        handle.respond_error(msg, errno.ENODATA, None)
        handle.reactor_stop()

    def run(self):
        handle = flux.Flux()
        try:
            handle.service_register("fakejournal").get()
        except OSError as exc:
            self.error = exc
            self.ready.set()
            return
        try:
            watcher = handle.msg_watcher_create(
                self.request_cb, FLUX_MSGTYPE_REQUEST, self.topic
            )
            watcher.start()
            timer = handle.timer_watcher_create(
                10.0, lambda *args: handle.reactor_stop()
            )
            timer.start()
            self.ready.set()
            handle.reactor_run()
            timer.stop()
            watcher.stop()
        finally:
            handle.service_unregister("fakejournal").get()

    def join(self, timeout=15.0):
        self.thread.join(timeout)
        if self.thread.is_alive():
            raise TimeoutError("fake journal service did not exit")


class FakeJournalConsumer(JournalConsumerBase):
    def __init__(self, flux_handle, **kwargs):
        super().__init__(flux_handle, FakeJournalService.topic, **kwargs)

    def is_empty_response(self, resp):
        return len(resp["events"]) == 0

    def process_response(self, resp):
        return {}

    def create_event(self, entry):
        return JournalConsumerBase.create_event(self, entry)


class FakeJobJournalConsumer(JournalConsumer):
    """JournalConsumer which uses the fake journal service"""

    def __init__(self, flux_handle, **kwargs):
        JournalConsumerBase.__init__(
            self, flux_handle, FakeJournalService.topic, **kwargs
        )


class TestJournalConsumer(unittest.TestCase):

    @classmethod
    def setUpClass(self):
        self.fh = flux.Flux()

        # Run a couple jobs for historical data
        jobspec = JobspecV1.from_command(["sleep", "0"])
        for i in range(4):
            flux.job.submit(self.fh, jobspec, waitable=True)
        waitall(self.fh)

    def test_history(self):
        consumer = JournalConsumer(self.fh).start()

        count = 0
        events = []
        while True:
            # Read events until we get 4 clean events
            event = consumer.poll(timeout=5.0)
            events.append(event)
            if event.name == "clean":
                count += 1
                if count == 4:
                    break
        consumer.stop()

        # events are ordered
        self.assertTrue(
            all(
                events[index].timestamp < events[index + 1].timestamp
                for index in range(len(events) - 1)
            )
        )

        # get timestamp of arbitrary event in history:
        seq = 10
        timestamp = events[seq].timestamp

        # new consumer with since timestamp
        consumer = JournalConsumer(self.fh, since=timestamp).start()
        events2 = []
        while True:
            event = consumer.poll(timeout=5.0)
            events2.append(event)
            if event.timestamp == events[-1].timestamp:
                break

        consumer.stop()

        # events2 should be equal to the events[seq+1:]:
        self.assertListEqual(events2, events[seq + 1 :])

        # ensure JournalEvent can be converted to a string:
        print(f"{events[-1]}")

    def test_jobspec_R_placement(self):
        """verify jobspec is only set on submit and R only on alloc events"""
        consumer = JournalConsumer(self.fh).start()

        count = 0
        events = []
        while True:
            event = consumer.poll(timeout=5.0)
            events.append(event)
            if event.name == "clean":
                count += 1
                if count == 4:
                    break
        consumer.stop()

        submit_events = [e for e in events if e.name == "submit"]
        alloc_events = [e for e in events if e.name == "alloc"]

        self.assertGreater(len(submit_events), 0)
        self.assertGreater(len(alloc_events), 0)

        for event in events:
            if event.name == "submit":
                self.assertIsNotNone(event.jobspec)
                self.assertIsNone(event.R)
            elif event.name == "alloc":
                self.assertIsNone(event.jobspec)
                self.assertIsNotNone(event.R)
            else:
                self.assertIsNone(event.jobspec)
                self.assertIsNone(event.R)

        # verify jobspec/R appear in the string representation
        self.assertIn("jobspec=", str(submit_events[0]))
        self.assertIn("R=", str(alloc_events[0]))

    def test_async(self):
        events = []
        test_arg2 = 42
        test_kw_arg = "foo"

        count = [0]

        def test_cb(event, arg2, kw_arg=None):
            events.append(event)
            self.assertEqual(arg2, test_arg2)
            self.assertEqual(kw_arg, test_kw_arg)
            if event.name == "clean":
                count[0] += 1
                if count[0] == 4:
                    self.fh.reactor_stop()

        consumer = JournalConsumer(self.fh).start()
        consumer.set_callback(test_cb, test_arg2, kw_arg=test_kw_arg)

        self.fh.reactor_run()

        self.assertEqual(count[0], 4)

        # historical events are ordered
        self.assertTrue(
            all(
                events[index].timestamp < events[index + 1].timestamp
                for index in range(len(events) - 1)
            )
        )

        new_events = []

        def new_cb(event):
            if event is None:
                # End of stream
                self.fh.reactor_stop()
                return
            new_events.append(event)
            if event.name == "clean":
                consumer.stop()

        # Reset callback to append to new_events
        consumer.set_callback(new_cb)

        jobid = flux.job.submit(self.fh, JobspecV1.from_command(["sleep", "0"]))

        self.fh.reactor_run()

        for event in new_events:
            self.assertTrue(event.jobid == jobid)

    def test_nonfull(self):
        consumer = flux.job.JournalConsumer(self.fh, full=False).start()

        events = []

        def cb(event):
            if event is None:
                self.fh.reactor_stop()
                return
            events.append(event)
            if event.name == "clean":
                consumer.stop()

        consumer.set_callback(cb)

        jobid = flux.job.submit(self.fh, JobspecV1.from_command(["sleep", "0"]))

        self.fh.reactor_run()

        for event in events:
            self.assertTrue(event.jobid == jobid)

    def test_sentinel(self):
        self.assertTrue(flux.job.journal.SENTINEL_EVENT.is_empty())
        # Ensure empty event can be converted to a string:
        print(flux.job.journal.SENTINEL_EVENT)

        consumer = flux.job.JournalConsumer(self.fh, include_sentinel=True)
        consumer.start()
        while True:
            event = consumer.poll(0.1)
            if event == flux.job.journal.SENTINEL_EVENT and event.is_empty():
                break

    def test_sentinel_async(self):

        def cb(event):
            if event is None:
                self.fh.reactor_stop()
            elif event.is_empty():
                consumer.stop()

        consumer = flux.job.JournalConsumer(self.fh, include_sentinel=True)
        consumer.start()
        consumer.set_callback(cb)
        self.fh.reactor_run()

    def test_poll_timeout(self):

        consumer = flux.job.JournalConsumer(self.fh, full=False).start()
        with self.assertRaises(TimeoutError):
            consumer.poll(timeout=0.1)
        consumer.stop()

    def test_poll_ENODATA(self):

        consumer = flux.job.JournalConsumer(self.fh, full=False).start()
        consumer.stop()
        self.assertIsNone(consumer.poll(timeout=5.0))

    def test_poll_RuntimeError(self):

        with self.assertRaises(RuntimeError):
            flux.job.JournalConsumer(self.fh).poll(5.0)

    def test_poll_cb_set_before_start(self):

        def cb(event):
            if event is None:
                self.fh.reactor_stop()
            elif event.is_empty():
                consumer.stop()

        consumer = flux.job.JournalConsumer(self.fh, include_sentinel=True)
        consumer.set_callback(cb)
        consumer.start()
        self.fh.reactor_run()

    def test_poll_cb_reset(self):
        """test that the consumer callback can be reset"""

        def cb(event):
            self.fail("incorrect callback called")

        def cb2(event):
            if event is None:
                self.fh.reactor_stop()
            elif event.is_empty():
                consumer.stop()

        consumer = flux.job.JournalConsumer(self.fh, include_sentinel=True)
        consumer.set_callback(cb)
        consumer.start()
        consumer.set_callback(cb2)
        self.fh.reactor_run()

    def test_empty_backlog_response(self):
        """an empty backlog response is not mistaken for the sentinel"""
        responses = [
            {"id": 1, "events": []},
            {"id": 2, "events": [{"timestamp": 2.0, "name": "alloc"}]},
            {"id": 3, "events": []},
            {"id": 4, "events": [{"timestamp": 1.0, "name": "alloc"}]},
            {"id": -1, "events": []},
            {"id": 5, "events": [{"timestamp": 0.5, "name": "submit"}]},
        ]
        service = FakeJournalService(responses)
        consumer = FakeJobJournalConsumer(self.fh, include_sentinel=True).start()
        events = []
        while True:
            event = consumer.poll(timeout=5.0)
            if event is None:
                break
            events.append(event)
        service.join()
        self.assertTrue(events[2].is_empty())
        self.assertListEqual(
            [(e.jobid, e.name) for e in events[:2] + events[3:]],
            [(4, "alloc"), (2, "alloc"), (5, "submit")],
        )

    def check_filtered_backlog(self, jobs, events, full):
        """Check backlog events from a consumer with allow={"alloc":1}"""
        self.assertTrue(is_sorted(events))
        for event in events:
            self.assertEqual(event.name, "alloc")
        jobids = {event.jobid for event in events}
        # running jobs' alloc events are in the backlog:
        self.assertTrue(set(jobs.running).issubset(jobids))
        # held jobs have no alloc event:
        self.assertTrue(jobids.isdisjoint(jobs.held))
        if not full:
            self.assertSetEqual(jobids, set(jobs.running))

    def test_filtered_backlog(self):
        """backlog responses emptied by a filter are not the sentinel"""
        # Held jobs have no alloc event, so with allow={"alloc":1} each
        # gets an empty backlog response, in both full modes.
        with ActiveJobs(self.fh) as jobs:
            for full in (True, False):
                consumer = FilteredJournalConsumer(
                    self.fh, allow={"alloc": 1}, full=full, include_sentinel=True
                ).start()
                events = poll_until_sentinel(consumer)
                self.check_filtered_backlog(jobs, events, full)
                # No events are pending after the sentinel:
                with self.assertRaises(TimeoutError):
                    consumer.poll(timeout=0.2)
                consumer.stop()
                self.assertIsNone(consumer.poll(timeout=5.0))

    def test_filtered_backlog_async(self):
        """backlog responses emptied by a filter are not the sentinel (async)"""
        for full in (True, False):
            events = []
            after_sentinel = []

            def cb(event):
                if event is None:
                    self.fh.reactor_stop()
                elif event.is_empty():
                    events.append(event)
                    # stop after a short delay to catch events which
                    # are wrongly delivered after the sentinel:
                    self.fh.timer_watcher_create(
                        0.2, lambda *args: consumer.stop()
                    ).start()
                elif events and events[-1].is_empty():
                    after_sentinel.append(event)
                else:
                    events.append(event)

            with ActiveJobs(self.fh) as jobs:
                consumer = FilteredJournalConsumer(
                    self.fh, allow={"alloc": 1}, full=full, include_sentinel=True
                )
                consumer.set_callback(cb).start()
                self.fh.reactor_run()
            self.assertTrue(events[-1].is_empty())
            self.assertListEqual(after_sentinel, [])
            self.check_filtered_backlog(jobs, events[:-1], full)

    def test_nonfull_backlog_sorted(self):
        """full=False backlog of active jobs is sorted and has a sentinel"""
        jobspec = JobspecV1.from_command(["true"])
        urgency = flux.constants.FLUX_JOB_URGENCY_HOLD
        jobids = [
            flux.job.submit(self.fh, jobspec, urgency=urgency, waitable=True)
            for i in range(4)
        ]
        for jobid in jobids:
            flux.job.event_wait(self.fh, jobid, "priority")
        try:
            consumer = JournalConsumer(
                self.fh, full=False, include_sentinel=True
            ).start()
            events = poll_until_sentinel(consumer)
            consumer.stop()
            self.assertTrue(is_sorted(events))
            self.assertSetEqual({e.jobid for e in events}, set(jobids))
        finally:
            for jobid in jobids:
                flux.job.cancel(self.fh, jobid)
            for jobid in jobids:
                flux.job.wait(self.fh, jobid)

    def test_end_of_stream_async(self):
        """callback is called with None at end of stream"""
        events = []

        def cb(event):
            events.append(event)
            if event is None:
                self.fh.reactor_stop()
            elif event.is_empty():
                consumer.stop()

        consumer = JournalConsumer(self.fh, include_sentinel=True)
        consumer.set_callback(cb).start()
        self.fh.reactor_run()
        self.assertIsNone(events[-1])
        self.assertTrue(events[-2].is_empty())

    def test_poll_after_end_of_stream(self):
        """poll() continues to return None after end of stream"""
        consumer = JournalConsumer(self.fh, full=False).start()
        consumer.stop()
        self.assertIsNone(consumer.poll(timeout=5.0))
        self.assertIsNone(consumer.poll(timeout=5.0))

    def test_stop_RuntimeError(self):
        with self.assertRaises(RuntimeError):
            JournalConsumer(self.fh).stop()

    def test_async_error(self):
        """errors other than ENODATA are raised from reactor_run()"""

        def cb(event):
            self.fail("callback should not be called")

        consumer = BadJournalConsumer(self.fh).set_callback(cb).start()
        with self.assertRaises(OSError) as ctx:
            self.fh.reactor_run()
        self.assertEqual(ctx.exception.errno, errno.ENOSYS)

        # The stream is ended and the error is saved:
        self.assertTrue(consumer.eof)
        self.assertEqual(consumer.error.errno, errno.ENOSYS)
        # The future is not held after the terminal response:
        self.assertNotIn(consumer.rpc, _THEN_HANDLES)
        # poll() raises the same error instead of waiting:
        with self.assertRaises(OSError) as ctx:
            consumer.poll(timeout=5.0)
        self.assertEqual(ctx.exception.errno, errno.ENOSYS)
        # stop() is a no-op:
        consumer.stop()

    def test_poll_error(self):
        """errors other than ENODATA are raised from poll() and saved"""
        consumer = BadJournalConsumer(self.fh).start()
        depths = []
        for i in range(3):
            with self.assertRaises(OSError) as ctx:
                consumer.poll(timeout=5.0)
            self.assertEqual(ctx.exception.errno, errno.ENOSYS)
            depths.append(traceback_depth(ctx.exception))
        self.assertTrue(consumer.eof)
        self.assertEqual(consumer.error.errno, errno.ENOSYS)
        # A copy of the error is raised, so the traceback does not grow:
        self.assertEqual(depths[1], depths[2])
        consumer.stop()

    def test_callback_exception(self):
        """an exception in the user callback ends the stream"""
        calls = []

        def cb(event):
            calls.append(event)
            raise ValueError("callback failed")

        consumer = JournalConsumer(self.fh).set_callback(cb).start()
        with self.assertRaises(ValueError):
            self.fh.reactor_run()
        self.assertEqual(len(calls), 1)
        self.assertTrue(consumer.eof)
        self.assertIsInstance(consumer.error, ValueError)
        # Undelivered events are dropped:
        self.assertEqual(len(consumer.backlog), 0)
        with self.assertRaises(ValueError):
            consumer.poll(timeout=5.0)
        consumer.stop()

        # The consumer can be restarted, and the error is cleared:
        events = []

        def cb2(event):
            if event is None:
                self.fh.reactor_stop()
            elif event.is_empty():
                consumer.stop()
            else:
                events.append(event)

        consumer.include_sentinel = True
        consumer.set_callback(cb2)
        consumer.start()
        self.assertIsNone(consumer.error)
        self.fh.reactor_run()
        self.assertGreater(len(events), 0)

    def test_end_of_stream_no_leak(self):
        """the future is not held after end of stream in callback mode"""

        def cb(event):
            if event is None:
                self.fh.reactor_stop()
            elif event.is_empty():
                consumer.stop()

        consumer = JournalConsumer(self.fh, full=False, include_sentinel=True)
        consumer.set_callback(cb).start()
        self.fh.reactor_run()
        self.assertNotIn(consumer.rpc, _THEN_HANDLES)

    def test_restart(self):
        """start() may be called again after end of stream"""
        consumer = JournalConsumer(self.fh, include_sentinel=True).start()
        events = poll_until_sentinel(consumer)
        consumer.stop()
        self.assertIsNone(consumer.poll(timeout=5.0))

        consumer.start()
        events2 = poll_until_sentinel(consumer)
        consumer.stop()
        self.assertIsNone(consumer.poll(timeout=5.0))
        self.assertListEqual(events, events2)

    def test_restart_without_stop(self):
        """start() without stop() replaces the previous stream"""
        consumer = JournalConsumer(self.fh, include_sentinel=True).start()
        events = poll_until_sentinel(consumer)
        consumer.start()
        events2 = poll_until_sentinel(consumer)
        self.assertListEqual(events, events2)
        # No events from the previous stream are pending:
        with self.assertRaises(TimeoutError):
            consumer.poll(timeout=0.2)
        consumer.stop()
        self.assertIsNone(consumer.poll(timeout=5.0))

    def restart_async(self, stop_first):
        backlogs = [[]]
        live = []

        def cb(event):
            if event is None:
                self.fh.reactor_stop()
            elif event.is_empty():
                if len(backlogs) == 1:
                    if stop_first:
                        consumer.stop()
                    consumer.start()
                    backlogs.append([])
                else:
                    backlogs.append(None)
                    jobid = flux.job.submit(
                        self.fh, JobspecV1.from_command(["true"]), waitable=True
                    )
                    live.append(jobid)
            elif backlogs[-1] is None:
                live.append(event)
                if event.name == "clean":
                    consumer.stop()
            else:
                backlogs[-1].append(event)

        consumer = JournalConsumer(self.fh, include_sentinel=True)
        consumer.set_callback(cb).start()
        self.fh.reactor_run()
        flux.job.wait(self.fh, live[0])

        self.assertEqual(len(backlogs), 3)
        self.assertGreater(len(backlogs[0]), 0)
        self.assertListEqual(backlogs[0], backlogs[1][: len(backlogs[0])])
        # live events for the new job are delivered once each:
        names = [event.name for event in live[1:]]
        self.assertEqual(len(names), len(set(names)))
        self.assertEqual(names[0], "submit")
        self.assertEqual(names[-1], "clean")
        for event in live[1:]:
            self.assertEqual(event.jobid, live[0])

    def test_restart_async(self):
        """stop() then start() from a callback restarts the stream"""
        self.restart_async(stop_first=True)

    def test_restart_async_without_stop(self):
        """start() without stop() from a callback restarts the stream"""
        self.restart_async(stop_first=False)

    def test_base_is_empty_response_required(self):
        """subclasses must implement is_empty_response()"""

        class NoSentinelCheck(JournalConsumerBase):
            def process_response(self, resp):
                return {}

            def create_event(self, entry):
                return JournalConsumerBase.create_event(self, entry)

        with self.assertRaises(TypeError):
            NoSentinelCheck(self.fh, "foo.journal")

    def test_base_end_of_stream_before_sentinel(self):
        """backlog is released if the stream ends before the sentinel"""
        responses = [
            {"events": [{"timestamp": 3.0, "name": "c"}]},
            {"events": [{"timestamp": 1.0, "name": "a"}]},
            {"events": [{"timestamp": 2.0, "name": "b"}]},
        ]
        service = FakeJournalService(responses)
        consumer = FakeJournalConsumer(self.fh, include_sentinel=True).start()
        events = []
        while True:
            event = consumer.poll(timeout=5.0)
            if event is None:
                break
            events.append(event)
        service.join()
        # no sentinel was sent, so none is returned:
        self.assertListEqual([e.name for e in events], ["a", "b", "c"])

    def test_base_end_of_stream_before_sentinel_async(self):
        """backlog is released if the stream ends before the sentinel (async)"""
        responses = [
            {"events": [{"timestamp": 2.0, "name": "b"}]},
            {"events": [{"timestamp": 1.0, "name": "a"}]},
        ]
        events = []

        def cb(event):
            events.append(event)
            if event is None:
                self.fh.reactor_stop()

        service = FakeJournalService(responses)
        consumer = FakeJournalConsumer(self.fh, include_sentinel=True)
        consumer.set_callback(cb).start()
        self.fh.reactor_run()
        service.join()
        self.assertListEqual([e and e.name for e in events], ["a", "b", None])


if __name__ == "__main__":
    if rerun_under_flux(__flux_size()):
        from pycotap import TAPTestRunner

        unittest.main(testRunner=TAPTestRunner(), buffer=False)

###############################################################
# Copyright 2025 Lawrence Livermore National Security, LLC
# (c.f. AUTHORS, NOTICE.LLNS, COPYING)
#
# This file is part of the Flux resource manager framework.
# For details, see https://github.com/flux-framework.
#
# SPDX-License-Identifier: LGPL-3.0
###############################################################

"""Abstract classes for journal consumer interfaces"""

import copy
import errno
import time
from abc import ABC, abstractmethod
from collections import deque

from flux.constants import FLUX_RPC_NORESPONSE, FLUX_RPC_STREAMING
from flux.eventlog import EventLogEvent


class JournalEventBase(EventLogEvent):
    """A container for an event from a journal RPC interface

    Attributes:
        name (str): event name (Possible event names will depend on the
            journal service being consumed)
        timestamp (float): event timestamp in seconds since the epoch
            with sub-millisecond precision.
        context (dict): context dictionary
        context_string (str): context dict converted to comma separated
            key=value string.
    """

    def __init__(self, event):
        # If no timestamp, then capture the time now
        if "timestamp" not in event:
            event["timestamp"] = time.time()
        super().__init__(event)

    def is_empty(self):
        """Return True if this event is an empty journal event"""
        return "name" not in self

    def __str__(self):
        if self.is_empty():
            return f"{self.timestamp:<0.5f} End of historical data stream"
        return " ".join(
            [
                f"{self.timestamp:<0.5f}",
                self.name,
                self.context_string,
            ]
        )


class JournalConsumerBase(ABC):
    """Base class for consuming events from a journal-style RPC

    This base class implements a wrapper around journal style RPCs
    which allow clients to obtain a stream of events, possibly including
    historical data.

    Subclasses of :obj:`JournalConsumerBase` should be implemented to more
    completely handle the specifics of a given interface, but all such
    subclasses will follow the interface documented here.

    A journal consumer is created by passing the constructor an open
    :obj:`~flux.Flux` handle, the topic string of the journal service along
    with any other optional parameters described below. The :func:`start`
    method should then be called, which sends the initial RPC. To stop the
    stream of events, call the :func:`stop` method. After all events have
    been processed, :func:`poll` returns None, or the registered callback
    is called with None.

    When the consumer is first started, the journal service may send
    historical data (events in the past), called the backlog, followed by
    a sentinel response. What the backlog contains, and how *full* affects
    it, depends on the journal service. See the documentation for the
    specific subclass.

    If :data:`expect_sentinel` is True, events in the backlog are held
    until the sentinel is received, then sorted by timestamp before they
    are returned via :func:`poll` or passed to the callback registered
    by :func:`set_callback`. If the stream ends before the sentinel is
    received, the held events are released in timestamp order, followed
    by None. Events received after the sentinel are returned as they arrive.

    To avoid processing previously seen events with a new instance of this
    class, the timestamp of the newest processed event can be passed via the
    *since* parameter. Timestamps should be unique so :func:`poll` or the
    callback will start with the newest event after the *since* timestamp.

    The sentinel demarcates the transition between history and current events.
    If *include_sentinel* is set to True, then an empty event will be returned
    by :func:`poll` or passed to the registered callback to represent the
    sentinel. An empty event can be compared to :data:`self.SENTINEL_EVENT`
    or by using the :func:`JournalEventBase.is_empty` method. The default
    behavior is to suppress the sentinel.

    Subclasses of :obj:`JournalConsumerBase` must implement the following
    abstract methods, see method documentation for details:

      * :meth:`flux.abc.JournalConsumerBase.process_response`, in which a
        single response from the journal service is processed and a dictionary
        of kwargs is returned.
      * :meth:`flux.abc.JournalConsumerBase.create_event`, which is passed
        one event entry from the same response and the `**kwargs` obtained
        from above, and should return an object of a class derived from
         :obj:`JournalEventBase`
      * :meth:`flux.abc.JournalConsumerBase.is_empty_response`, which
        returns True if a journal response is the sentinel response.

    Finally, subclasses may optionally override the following properties:

      * :data:`request_payload`, which is the payload of a journal request
        (the default is an empty payload)

      * :data:`SENTINEL_EVENT`, which is a class constant representing the
        sentinel event for this class.

      * :data:`expect_sentinel`, which is True if the journal service
        will send a backlog terminated by a sentinel response (the default
        is the value of *full*).

    """

    SENTINEL_EVENT = JournalEventBase({})

    def __init__(
        self,
        flux_handle,
        topic,
        cancel_topic=None,
        full=True,
        since=0.0,
        include_sentinel=False,
    ):
        """Initialize a :obj:`JournalConsumerBase` instance

        Args:
            flux_handle (:obj:`~flux.Flux`): A Flux handle
            topic (str): The journal RPC topic string
            cancel_topic (:obj:`str`, optional): The RPC topic string to cancel
                an active journal request. If not set, it will default to
                topic + "-cancel".
            full (bool, optional): Request the full backlog from the
                journal service. The meaning depends on the journal
                service. Defaults to True.
            since (float, optional): Return only events that have a timestamp
                greater than ``since``.
            include_sentinel (bool, optional): Return an empty event upon
                receipt of the sentinel from the journal service. The default
                is to suppress this event.
        """
        self.handle = flux_handle
        self.topic = topic
        self.cancel_topic = cancel_topic

        if self.cancel_topic is None:
            self.cancel_topic = f"{self.topic}-cancel"

        self.backlog = deque()
        self.full = full
        self.since = since
        self.rpc = None
        self.cb = None
        self.cb_args = []
        self.cb_kwargs = {}
        self.processing_backlog = False
        self.eof = False
        self.error = None
        self.include_sentinel = include_sentinel

    def __sort_backlog(self, sentinel=True):
        self.processing_backlog = False
        self.backlog = deque(sorted(self.backlog, key=lambda x: x.timestamp))
        if sentinel and self.include_sentinel:
            self.backlog.append(self.SENTINEL_EVENT)

    @abstractmethod
    def process_response(self, resp):
        """Process a journal response.

        This method may return a dictionary which is then passed as
        ``*kwargs`` to :meth:`create_event` below.

        Args:
            resp (dict): The payload of a single journal response (converted
                from json to a dict)
        Returns:
            dict
        """
        return {}

    @abstractmethod
    def create_event(self, entry, **kwargs):
        """Return a journal event object from a response entry

        This method should return an event object given an individual eventlog
        entry and ``**kwargs`` returned from :meth:`process_response`.

        Args:
            entry (dict): An individual event dictionary from the ``events``
                array of a journal response.
            **kwargs : Additional keyword arguments returned from the
                :meth:`process_response` method.

        Returns:
            :obj:`JournalEventBase` or a subclass

        """
        return JournalEventBase(entry)

    def __enqueue_response(self, resp):
        kwargs = self.process_response(resp)
        for entry in resp["events"]:
            event = self.create_event(entry, **kwargs)
            if event.timestamp > self.since:
                self.backlog.append(event)

    def __handle_response(self, resp):
        if resp is None:
            #  End of stream. If the stream ended before the sentinel,
            #  release the backlog anyway (without a sentinel event), then
            #  enqueue None to signal the end of the stream:
            if self.processing_backlog:
                self.__sort_backlog(sentinel=False)
            self.eof = True
            self.backlog.append(None)
        elif self.processing_backlog and self.is_empty_response(resp):
            self.__sort_backlog()
        else:
            self.__enqueue_response(resp)

    def __set_error(self, exc, cancel=False):
        #  The stream has failed. Drop any held events, cancel the
        #  request if it is still active, and save the error so that
        #  later calls to poll() raise it again:
        if cancel and not self.eof:
            self.stop()
        self.backlog.clear()
        self.processing_backlog = False
        self.eof = True
        self.error = exc

    def __raise_error(self):
        #  Raise a copy of the saved error, so that its traceback does
        #  not grow on each call:
        try:
            exc = copy.copy(self.error)
        except Exception:
            exc = self.error
        raise exc from None

    def __next_event(self):
        return self.backlog.popleft()

    def __set_then_cb(self):
        if self.rpc is not None and self.cb is not None:
            try:
                self.rpc.then(self.__cb)
            except OSError as exc:
                if exc.errno == errno.EINVAL:
                    # then callback is already set
                    pass

    @abstractmethod
    def is_empty_response(self, resp):
        """Return True if resp is the sentinel response

        The sentinel marks the end of the backlog. Only the journal
        service protocol defines how to tell it apart from a backlog
        response, which may have an empty ``events`` array, so each
        subclass must implement this method.

        Args:
            resp (dict): The payload of a single journal response.
        Returns:
            bool
        """
        raise NotImplementedError

    @property
    def request_payload(self):
        """Appropriate request payload for this journal RPC"""
        return {}

    @property
    def expect_sentinel(self):
        """True if the journal service sends a backlog and sentinel

        If True, events are held until the sentinel response is received
        (as determined by :meth:`is_empty_response`), then released in
        timestamp order. The default is the value of *full*.
        """
        return self.full

    def start(self):
        """Start the stream of events by sending a request

        This function initiates the stream of events for a journal
        consumer by sending the initial request to the configured journal
        service endpoint.

        .. note::
            If :func:`start` is called more than once the stream of events
            will be restarted using the original options passed to the
            constructor. The previous stream is canceled, and any of its
            events which have not yet been returned are discarded. The new
            backlog may repeat events that were already returned.
        """
        if self.rpc is not None:
            #  Cancel the previous stream and stop its callback, so that
            #  its remaining responses are not mixed with the new stream:
            if not self.eof:
                self.stop()
            self.rpc.stop()
        self.backlog.clear()
        self.processing_backlog = self.expect_sentinel
        self.eof = False
        self.error = None
        self.rpc = self.handle.rpc(
            self.topic, self.request_payload, 0, FLUX_RPC_STREAMING
        )
        #  Need to call self.rpc.then() if a user cb is registered:
        self.__set_then_cb()

        return self

    def stop(self):
        """Cancel the journal RPC

        Cancel the RPC. This will eventually stop the stream of events to
        either :func:`poll` or the defined callback. After all events have
        been processed an *event* of None will be returned by :func:`poll`
        or the defined callback.

        If the stream has already ended, for example after an error,
        this function does nothing.

        Raises:
            RuntimeError:  :func:`stop` was called before :func:`start`.
        """
        if self.rpc is None:
            raise RuntimeError("stop() called before start()")
        if self.eof:
            #  The stream has already ended, nothing to cancel
            return
        self.handle.rpc(
            self.cancel_topic,
            {"matchtag": self.rpc.pimpl.get_matchtag()},
            0,
            FLUX_RPC_NORESPONSE,
        )

    def poll(self, timeout=-1.0):
        """Synchronously get the next journal event

        If :data:`expect_sentinel` is True, then the first call will not
        return until the entire backlog has been received. Backlog events
        are sorted in time order and returned one per :func:`poll` call.

        :func:`start` must be called before this function.

        Args:
            timeout (float): Only wait *timeout* seconds for the next event.
                If the timeout expires then a :exc:`TimeoutError` is raised.
                A *timeout* of -1.0 disables any timeout.
        Returns:
            The next event, or None if the stream has ended. Once None
            is returned, later calls also return None.
        Raises:
            RuntimeError:  :func:`poll` was called before :func:`start`.
            OSError: The journal service responded with an error. The
                stream is ended, and later calls raise the same error.
        """
        if self.rpc is None:
            raise RuntimeError("poll() called before start()")

        #  While processing the backlog, events are accumulated so they
        #  can be sorted in timestamp order once the sentinel is received:
        while self.processing_backlog or not self.backlog:
            if self.error is not None:
                self.__raise_error()
            if self.eof:
                #  End of stream already reached and all events consumed
                return None
            #  A timeout here is not an error in the stream:
            self.rpc.wait_for(timeout)
            try:
                resp = self.rpc.get()
            except OSError as exc:
                if exc.errno != errno.ENODATA:
                    self.__set_error(exc)
                    raise
                resp = None
            else:
                self.rpc.reset()
            self.__handle_response(resp)

        return self.__next_event()

    def __user_cb_flush(self):
        if self.processing_backlog:
            #  all events are accumulated in the backlog while we're still
            #  processing history so that those events can be sorted in
            #  timestamp order:
            return
        while self.backlog:
            self.cb(self.__next_event(), *self.cb_args, **self.cb_kwargs)

    def __cb(self, future):
        try:
            resp = future.get()
        except OSError as exc:
            #  Errors other than ENODATA are raised from the reactor.
            #  Do not reset the future after a terminal response, since
            #  that would keep a reference to it that is never released.
            if exc.errno != errno.ENODATA:
                self.__set_error(exc)
                raise
            resp = None
        else:
            future.reset()
        self.__handle_response(resp)
        try:
            self.__user_cb_flush()
        except Exception as exc:
            #  The exception stops the reactor and the future, so the
            #  callback will not be called again. Cancel the request and
            #  end the stream so the consumer does not appear to be active.
            self.__set_error(exc, cancel=True)
            raise

    def set_callback(self, event_cb, *args, **kwargs):
        """Register callback *event_cb* to be called for each journal event

        If provided, ``*args``, and ``**kwargs`` are passed along to
        *event_cb*, whose only required argument is an *event*, e.g.

        >>> def event_cb(event)
        >>>     # do something with event

        After the consumer is stopped and the final event is received,
        *event_cb* will be called with an *event* of None, which signals
        the end of the event stream. If the journal service responds with
        an error, the reactor is stopped and :exc:`OSError` is raised
        from :func:`~flux.core.handle.Flux.reactor_run`. If *event_cb*
        raises an exception, the reactor is stopped and the exception is
        raised from :func:`~flux.core.handle.Flux.reactor_run`. In both
        cases the stream is then ended, the callback is not called again,
        and :func:`poll` raises the same exception. Call :func:`start` to
        start a new stream.
        """
        self.cb = event_cb
        self.cb_args = args
        self.cb_kwargs = kwargs
        self.__set_then_cb()
        return self


# vi: ts=4 sw=4 expandtab

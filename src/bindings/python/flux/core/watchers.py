###############################################################
# Copyright 2014 Lawrence Livermore National Security, LLC
# (c.f. AUTHORS, NOTICE.LLNS, COPYING)
#
# This file is part of the Flux resource manager framework.
# For details, see https://github.com/flux-framework.
#
# SPDX-License-Identifier: LGPL-3.0
###############################################################

import abc
import errno
import os
import signal

from flux.core.inner import ffi, lib, raw

__all__ = [
    "TimerWatcher",
    "FDWatcher",
    "SignalWatcher",
    "CheckWatcher",
    "IdleWatcher",
    "StatWatcher",
    "PeriodicWatcher",
]


class Watcher(object):
    __metaclass__ = abc.ABCMeta

    def __init__(self, flux_handle, handle=None):
        self.flux_handle = flux_handle
        self.flux_handle.add_watcher(self)
        self.handle = handle

    def __enter__(self):
        """Allow this to be used as a context manager"""
        self.start()
        return self

    def __exit__(self, type_arg, value, _):
        """Allow this to be used as a context manager"""
        self.stop()
        return False

    def __del__(self):
        self.destroy()

    def start(self):
        raw.flux_watcher_start(self.handle)
        return self

    def stop(self):
        raw.flux_watcher_stop(self.handle)
        return self

    def ref(self):
        raw.flux_watcher_ref(self.handle)
        return self

    def unref(self):
        raw.flux_watcher_unref(self.handle)
        return self

    def is_active(self):
        """Return True if the watcher has been started and not stopped."""
        return bool(raw.flux_watcher_is_active(self.handle))

    def is_referenced(self):
        """Return True if the watcher holds a reference on the reactor.

        All watchers are referenced unless :meth:`unref` is called.
        """
        return bool(raw.flux_watcher_is_referenced(self.handle))

    def next_wakeup(self):
        """Return the absolute time that the watcher is next due to fire.

        Only timer and periodic watchers support this method.

        Raises:
            OSError: the watcher is not a timer or periodic watcher
        """
        result = raw.flux_watcher_next_wakeup(self.handle)
        if result < 0:
            raise OSError(errno.EINVAL, "watcher type has no next wakeup")
        return result

    def destroy(self):
        #  Remove this watcher from its owning Flux handle
        #  if the handle is still around. A try/except block
        #  used here in case the Watcher got an exception
        #  before __init__ (e.g. in subclass __init__)
        try:
            self.flux_handle.del_watcher(self)
        except AttributeError:
            pass
        if self.handle is not None:
            raw.flux_watcher_destroy(self.handle)
            self.handle = None


@ffi.def_extern()
def timeout_handler_wrapper(unused1, unused2, revents, opaque_handle):
    del unused1, unused2  # unused arguments
    watcher = ffi.from_handle(opaque_handle)
    try:
        watcher.callback(watcher.flux_handle, watcher, revents, watcher.args)
    # pylint: disable=broad-except
    except Exception as exc:
        type(watcher.flux_handle).set_exception(exc)
        watcher.flux_handle.reactor_stop_error()


class TimerWatcher(Watcher):
    def __init__(self, flux_handle, after, callback, repeat=0, args=None):
        self.after = after
        self.repeat = repeat
        self.callback = callback
        self.args = args
        self.handle = None
        self.wargs = ffi.new_handle(self)
        super(TimerWatcher, self).__init__(
            flux_handle,
            raw.flux_timer_watcher_create(
                raw.flux_get_reactor(flux_handle),
                float(after),
                float(repeat),
                lib.timeout_handler_wrapper,
                self.wargs,
            ),
        )

    def reset(self, after=None, repeat=None):
        """Reset the timer and restart it.

        Updates the timer values and re-arms it from scratch, even if it is
        already running.  Parameters default to the values passed at creation.

        Raises:
            OSError: ``repeat`` is negative
        """
        if after is None:
            after = self.after
        if repeat is None:
            repeat = self.repeat
        #  N.B. flux_timer_watcher_reset() cannot fail, so check here
        #  to avoid a libev assertion on a negative repeat value.
        if repeat < 0:
            raise OSError(errno.EINVAL, "repeat must not be negative")
        raw.flux_timer_watcher_reset(self.handle, float(after), float(repeat))
        self.start()

    def again(self):
        """Restart a repeating timer so that it next fires after ``repeat``.

        If the timer has no repeat value, it is stopped. This is useful
        for an inactivity timeout that is pushed back on each activity.
        """
        raw.flux_timer_watcher_again(self.handle)
        return self


class PeriodicWatcher(Watcher):
    """Watcher that fires at wall clock times.

    With an ``interval`` of zero, the watcher fires once when the wall clock
    reaches the absolute time ``offset`` (in seconds since the epoch), then
    stops. Otherwise it fires at ``offset + N * interval`` for the smallest
    such time in the future, then every ``interval`` seconds thereafter.

    Unlike a :class:`TimerWatcher`, which fires after time has elapsed, a
    periodic watcher follows changes to the system clock. The callback is
    invoked as ``callback(handle, watcher, revents, args)``.
    See :man3:`flux_periodic_watcher_create`.

    Raises:
        OSError: ``offset`` or ``interval`` is negative
    """

    def __init__(self, flux_handle, offset, callback, interval=0.0, args=None):
        self.callback = callback
        self.args = args
        self.handle = None
        self.wargs = ffi.new_handle(self)
        super(PeriodicWatcher, self).__init__(
            flux_handle,
            raw.flux_periodic_watcher_create(
                raw.flux_get_reactor(flux_handle),
                float(offset),
                float(interval),
                ffi.NULL,
                lib.timeout_handler_wrapper,
                self.wargs,
            ),
        )

    def reset(self, next_wakeup, interval=0.0):
        """Reconfigure the watcher to next fire at ``next_wakeup`` and start it.

        The watcher then fires every ``interval`` seconds if ``interval`` is
        nonzero.

        Raises:
            OSError: ``interval`` is negative
        """
        #  N.B. flux_periodic_watcher_reset() cannot fail, so check here
        #  to avoid a libev assertion on a negative interval.
        if interval < 0:
            raise OSError(errno.EINVAL, "interval must not be negative")
        raw.flux_periodic_watcher_reset(
            self.handle, float(next_wakeup), float(interval), ffi.NULL
        )
        self.start()
        return self


@ffi.def_extern()
def fd_handler_wrapper(unused1, unused2, revents, opaque_handle):
    del unused1, unused2  # unused arguments
    watcher = ffi.from_handle(opaque_handle)
    try:
        fd_int = raw.fd_watcher_get_fd(watcher.handle)
        watcher.callback(watcher.flux_handle, watcher, fd_int, revents, watcher.args)
    # pylint: disable=broad-except
    except Exception as exc:
        type(watcher.flux_handle).set_exception(exc)
        watcher.flux_handle.reactor_stop_error()


class FDWatcher(Watcher):
    def __init__(self, flux_handle, fd_int, events, callback, args=None):
        self.fd_int = fd_int
        self.events = events
        self.callback = callback
        self.args = args
        self.handle = None
        self.wargs = ffi.new_handle(self)
        super(FDWatcher, self).__init__(
            flux_handle,
            raw.flux_fd_watcher_create(
                raw.flux_get_reactor(flux_handle),
                self.fd_int,
                self.events,
                lib.fd_handler_wrapper,
                self.wargs,
            ),
        )


@ffi.def_extern()
def signal_handler_wrapper(_unused1, _unused2, _unused3, opaque_handle):
    watcher = ffi.from_handle(opaque_handle)
    try:
        signal_int = raw.signal_watcher_get_signum(watcher.handle)
        watcher.callback(watcher.flux_handle, watcher, signal_int, watcher.args)
    # pylint: disable=broad-except
    except Exception as exc:
        type(watcher.flux_handle).set_exception(exc)
        watcher.flux_handle.reactor_stop_error()


class PrepareWatcher(Watcher):
    """Watcher that fires once per reactor iteration, before blocking.

    Fires just before the event loop calls ``backend_poll``.  Typically
    paired with an :class:`IdleWatcher` (no callback) and a
    :class:`CheckWatcher`: if work is pending, ``prepare_cb`` starts the
    idle watcher to prevent blocking; ``check_cb`` does the work and stops
    the idle watcher.
    """

    def __init__(self, flux_handle, callback, args=None):
        self.callback = callback
        self.args = args
        self.handle = None
        self.wargs = ffi.new_handle(self)
        super(PrepareWatcher, self).__init__(
            flux_handle,
            raw.flux_prepare_watcher_create(
                raw.flux_get_reactor(flux_handle),
                lib.timeout_handler_wrapper,
                self.wargs,
            ),
        )


class CheckWatcher(Watcher):
    """Watcher that fires once per reactor iteration, after blocking.

    Fires just after the event loop returns from ``backend_poll``, before
    I/O callbacks from the current poll are dispatched.  Typically paired
    with a :class:`PrepareWatcher` and an :class:`IdleWatcher`; see
    :class:`PrepareWatcher` for the pattern.
    """

    def __init__(self, flux_handle, callback, args=None):
        self.callback = callback
        self.args = args
        self.handle = None
        self.wargs = ffi.new_handle(self)
        super(CheckWatcher, self).__init__(
            flux_handle,
            raw.flux_check_watcher_create(
                raw.flux_get_reactor(flux_handle),
                lib.timeout_handler_wrapper,
                self.wargs,
            ),
        )


class IdleWatcher(Watcher):
    """Watcher that prevents the event loop from blocking.

    When active, keeps ``backend_poll`` from sleeping so that the loop
    spins without waiting for I/O.  Typically used without a callback (pass
    ``callback=None``) as part of the prepare/idle/check pattern: the
    prepare watcher starts this watcher when there is work pending, and the
    check watcher stops it after the work is done.
    """

    def __init__(self, flux_handle, callback=None, args=None):
        self.callback = callback
        self.args = args
        self.handle = None
        self.wargs = ffi.new_handle(self) if callback is not None else ffi.NULL
        super(IdleWatcher, self).__init__(
            flux_handle,
            raw.flux_idle_watcher_create(
                raw.flux_get_reactor(flux_handle),
                lib.timeout_handler_wrapper if callback is not None else ffi.NULL,
                self.wargs,
            ),
        )


class SignalWatcher(Watcher):
    def __init__(self, flux_handle, signal_int, callback, args=None):
        self.signal_int = signal_int
        self.callback = callback
        self.args = args
        self.handle = None
        self.wargs = ffi.new_handle(self)
        super(SignalWatcher, self).__init__(
            flux_handle,
            raw.flux_signal_watcher_create(
                raw.flux_get_reactor(flux_handle),
                self.signal_int,
                lib.signal_handler_wrapper,
                self.wargs,
            ),
        )
        # N.B.: check for error only after SignalWatcher object fully
        #  initialized to avoid 'no attribute self.handle' in __del__
        #  method.
        if signal_int < 1 or signal_int >= signal.NSIG:
            raise OSError(errno.EINVAL, "invalid signal number")


class StatWatcher(Watcher):
    """Watcher that fires when the status of a file system path changes.

    The callback is invoked as ``callback(handle, watcher, revents, args)``
    when the status of ``path`` changes, including when the path is created
    or removed. The callback may call :func:`os.stat` on ``watcher.path``
    to obtain the current status.

    A change is detected by comparing :func:`os.stat` results, and times
    are compared with a resolution of one second. Therefore, a write that
    does not change the file size may be missed if it occurs within the
    same second as the previous change.

    inotify(7) is used when available, otherwise ``path`` is polled every
    ``interval`` seconds. An interval of zero selects a conservative default.
    See :man3:`flux_stat_watcher_create`.

    Args:
        path (str, bytes, or os.PathLike): path to watch. ``watcher.path``
            is always a str.
        callback: function to call when the status of ``path`` changes
        interval (float): polling interval in seconds, if inotify(7) is not
            used (default: 0)
        args: optional argument passed to ``callback``

    Raises:
        ValueError: ``path`` contains a NUL byte
    """

    def __init__(self, flux_handle, path, callback, interval=0.0, args=None):
        self.path = os.fsdecode(path)
        self.handle = None
        if "\0" in self.path:
            raise ValueError("embedded null byte in path")
        self.interval = interval
        self.callback = callback
        self.args = args
        #  N.B. libev does not copy the path, so keep a reference to
        #  the C string for the lifetime of the watcher.
        self._cpath = ffi.new("char[]", os.fsencode(self.path))
        self.wargs = ffi.new_handle(self)
        super(StatWatcher, self).__init__(
            flux_handle,
            raw.flux_stat_watcher_create(
                raw.flux_get_reactor(flux_handle),
                self._cpath,
                float(interval),
                lib.timeout_handler_wrapper,
                self.wargs,
            ),
        )


# vi: ts=4 sw=4 expandtab

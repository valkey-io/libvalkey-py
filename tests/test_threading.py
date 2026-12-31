import codecs
import sys
import sysconfig
import threading

import pytest

import libvalkey

TIMEOUT = 30


def run_in_threads(*targets):
    """Start all targets together and re-raise the first error."""
    barrier = threading.Barrier(len(targets))
    errors = []

    def run(target):
        try:
            barrier.wait(TIMEOUT)
            target()
        except BaseException as exc:
            errors.append(exc)

    threads = [threading.Thread(target=run, args=(t,), daemon=True) for t in targets]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join(TIMEOUT)
    assert not any(thread.is_alive() for thread in threads)
    if errors:
        raise errors[0]


@pytest.mark.skipif(
    not sysconfig.get_config_var("Py_GIL_DISABLED"),
    reason="requires a free-threaded build",
)
def test_import_keeps_gil_disabled():
    assert not sys._is_gil_enabled()


def test_shared_reader_delivers_each_reply_once():
    reader = libvalkey.Reader()
    count = 2000
    replies = []

    def feed(start):
        for i in range(start, start + count):
            reader.feed(b"*8\r\n" + b":%d\r\n" % i * 8)

    def gets():
        while len(replies) < 2 * count and not stop.is_set():
            reply = reader.gets()
            if reply is not False:
                replies.append(reply)

    stop = threading.Event()
    timer = threading.Timer(TIMEOUT / 2, stop.set)
    timer.start()
    try:
        run_in_threads(lambda: feed(0), lambda: feed(count), gets, gets)
    finally:
        timer.cancel()

    assert sorted(replies) == [[i] * 8 for i in range(2 * count)]


def test_shared_reader_can_be_reconfigured():
    reader = libvalkey.Reader(encoding="utf-8")
    count = 5000
    reader.feed(b"$5\r\nhello\r\n" * 2 * count)

    def gets():
        for _ in range(count):
            assert reader.gets() == "hello"

    def reconfigure():
        for _ in range(count):
            reader.set_encoding("latin-1", "replace")
            reader.setmaxbuf(1024)
            reader.__init__(encoding="utf-8", replyError=ValueError)

    def inspect():
        for _ in range(count):
            reader.len()
            reader.has_data()
            reader.getmaxbuf()
            reader.convertSetsToLists

    run_in_threads(gets, gets, reconfigure, inspect)


@pytest.mark.parametrize("from_thread", [False, True])
def test_reader_use_while_a_callback_runs(from_thread):
    done = []

    def use_reader():
        for method in (reader.gets, reader.__init__):
            with pytest.raises(RuntimeError, match="already in use"):
                method()
        reader.set_encoding("utf-8")
        # Large enough to make the parser move its buffer.
        reader.feed(b"$100000\r\n" + b"x" * 100000 + b"\r\n")
        done.append(True)

    def reply_error(message):
        if from_thread:
            run_in_threads(use_reader)
        else:
            use_reader()
        return ValueError(message)

    reader = libvalkey.Reader(replyError=reply_error)
    reader.feed(b"*2\r\n-ERR\r\n+OK\r\n")
    error, ok = reader.gets()
    assert done
    assert isinstance(error, ValueError)
    assert ok == "OK"
    assert reader.gets() == "x" * 100000
    assert reader.gets() is False


@pytest.mark.parametrize("from_thread", [False, True])
def test_reader_use_while_a_string_is_decoded(from_thread):
    refused = []

    def use_reader():
        for method, args in (
            (reader.feed, (b"+OK\r\n",)),
            (reader.gets, ()),
            (reader.set_encoding, ("latin-1",)),
            (reader.__init__, ()),
        ):
            with pytest.raises(RuntimeError):
                method(*args)
            refused.append(method)

    def handler(exc):
        if from_thread:
            run_in_threads(use_reader)
        else:
            use_reader()
        return "?", exc.end

    codecs.register_error("test_threading", handler)
    reader = libvalkey.Reader(encoding="ascii", errors="test_threading")
    reader.feed(b"$3\r\na\xffb\r\n")
    assert reader.gets() == "a?b"
    assert len(refused) == 4

    # The refused calls changed nothing, and the reader is usable again.
    assert reader.gets() is False
    reader.feed(b"+OK\r\n")
    assert reader.gets() == "OK"

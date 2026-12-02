#!/usr/bin/env python3
"""Stub tests for android_all.jar()'s bounded retry (F43).

No network: urlopen is replaced with scripted responses/errors and
time.sleep is recorded instead of slept. Run directly; exits nonzero
on the first failed case.
"""

import hashlib
import io
import os
import sys
import tempfile
import urllib.error
from email.message import Message
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import android_all

PAYLOAD = b'fake android-all jar bytes'
android_all.SHA256 = hashlib.sha256(PAYLOAD).hexdigest()

calls = []
sleeps = []


class FakeResponse(io.BytesIO):
    def __enter__(self):
        return self

    def __exit__(self, *args):
        self.close()
        return False


def http_error(code, retry_after=None):
    headers = Message()
    if retry_after is not None:
        headers['Retry-After'] = str(retry_after)
    return urllib.error.HTTPError(android_all.URL, code, 'stub', headers, None)


def script(*steps):
    """Each step: bytes (200 body) or an exception instance to raise."""
    calls.clear()
    sleeps.clear()
    queue = list(steps)

    def fake_urlopen(url, timeout=None):
        calls.append(url)
        step = queue.pop(0)
        if isinstance(step, BaseException):
            raise step
        return FakeResponse(step)

    android_all.urllib.request.urlopen = fake_urlopen
    android_all.time.sleep = sleeps.append


def fresh_cache():
    tmp = tempfile.mkdtemp(prefix='android-all-test-')
    os.environ['GESHER_ANDROID_ALL_CACHE'] = tmp
    return Path(tmp)


def expect_system_exit(fn, what):
    try:
        fn()
    except SystemExit:
        return
    raise AssertionError(f'{what}: expected SystemExit')


def case_429_then_success():
    cache = fresh_cache()
    script(http_error(429), PAYLOAD)
    path = android_all.jar()
    assert len(calls) == 2, f'expected 2 calls, got {len(calls)}'
    assert path.read_bytes() == PAYLOAD
    assert len(sleeps) == 1 and 1 <= sleeps[0] <= 2, sleeps
    print('PASS 429-then-success retries once')


def case_cache_hit_no_calls():
    cache = fresh_cache()
    jar_path = cache / ('android-all-' + android_all.VERSION + '.jar')
    jar_path.write_bytes(PAYLOAD)
    script()  # any call would pop from an empty queue and fail
    assert android_all.jar() == jar_path
    assert calls == [], calls
    print('PASS verified cache hit makes no calls')


def case_404_fails_at_once():
    fresh_cache()
    script(http_error(404), PAYLOAD)
    expect_system_exit(android_all.jar, '404')
    assert len(calls) == 1, calls
    assert sleeps == [], sleeps
    print('PASS 404 fails at once, no retry')


def case_retry_after_beyond_cap_fails_at_once():
    fresh_cache()
    script(http_error(429, retry_after=3600), PAYLOAD)
    expect_system_exit(android_all.jar, 'Retry-After 3600')
    assert len(calls) == 1, calls
    print('PASS Retry-After beyond the 60s cap fails at once')


def case_connection_errors_exhaust_attempts():
    fresh_cache()
    script(urllib.error.URLError('down'), ConnectionError('reset'),
           TimeoutError('slow'), PAYLOAD)
    expect_system_exit(android_all.jar, 'connection errors')
    assert len(calls) == 3, calls
    assert len(sleeps) == 2, sleeps
    print('PASS connection errors stop after 3 attempts')


def case_sha_mismatch_never_accepted():
    cache = fresh_cache()
    script(b'wrong bytes entirely', PAYLOAD)
    expect_system_exit(android_all.jar, 'SHA mismatch')
    assert len(calls) == 1, calls
    assert not (cache / ('android-all-' + android_all.VERSION + '.jar')).exists()
    assert not list(cache.glob('*.part')), list(cache.iterdir())
    print('PASS SHA-256 mismatch fails loudly and leaves no file')


def case_negative_retry_after_clamped():
    fresh_cache()
    script(http_error(429, retry_after=-5), PAYLOAD)
    android_all.jar()
    assert sleeps == [0.0], sleeps
    print('PASS negative Retry-After clamps to zero instead of crashing')


def main():
    case_429_then_success()
    case_cache_hit_no_calls()
    case_404_fails_at_once()
    case_retry_after_beyond_cap_fails_at_once()
    case_connection_errors_exhaust_attempts()
    case_sha_mismatch_never_accepted()
    case_negative_retry_after_clamped()
    print('ANDROID_ALL_RETRY_TEST_PASS')


if __name__ == '__main__':
    main()

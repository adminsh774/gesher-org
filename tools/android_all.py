# Copyright (C) 2026 The Gesher Authors
# SPDX-License-Identifier: Apache-2.0
"""Robolectric's android-all 16 jar from Maven Central, pinned by SHA-256.

Host contracts compile unchanged production classes against AOSP's own
android.content/android.net value classes (Intent, IntentFilter, Uri, Bundle,
ResolveInfo, ...) from this jar: android-16 framework bytecode, run on JDK 21.
Only pure-Java classes are usable; anything reaching a native method is not.
"""
from __future__ import annotations

import hashlib
import os
from pathlib import Path
import random
import time
import urllib.error
import urllib.request

VERSION = '16-robolectric-13921718'
URL = ('https://repo1.maven.org/maven2/org/robolectric/android-all/' + VERSION
       + '/android-all-' + VERSION + '.jar')
SHA256 = '8b74a0a137330658d2f33f0dc715d42734f74ba8b2d7014fc2e95aa40d3f682d'


def _sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open('rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''):
            digest.update(block)
    return digest.hexdigest()


def jar(explicit: Path | None = None) -> Path:
    """The verified jar: `explicit`, else the cache, else a fresh download."""
    if explicit is not None:
        if _sha256(explicit) != SHA256:
            raise SystemExit(f'{explicit}: SHA-256 is not android-all {VERSION}')
        return explicit
    cache = Path(os.environ.get('GESHER_ANDROID_ALL_CACHE',
                                Path.home() / '.cache' / 'gesher'))
    path = cache / ('android-all-' + VERSION + '.jar')
    if path.exists() and _sha256(path) == SHA256:
        return path
    cache.mkdir(parents=True, exist_ok=True)
    partial = path.with_suffix('.part')
    _download(partial)
    if _sha256(partial) != SHA256:
        partial.unlink()
        raise SystemExit(f'{URL}: SHA-256 mismatch')
    partial.replace(path)
    return path


def _download(partial: Path) -> None:
    """Download URL into `partial`, retrying only transient failures.

    Maven Central rate-limits (HTTP 429) often enough that one attempt
    flakes CI. Retry 429/5xx and connection errors a bounded number of
    times; anything else (other 4xx, a Retry-After beyond the cap) fails
    loudly at once. The SHA-256 check in jar() is the correctness
    guarantee, so a retry simply restarts into the same .part file.
    """
    attempts = 3
    for attempt in range(1, attempts + 1):
        try:
            with urllib.request.urlopen(URL, timeout=300) as response, partial.open('wb') as out:
                while True:
                    block = response.read(1 << 20)
                    if not block:
                        break
                    out.write(block)
            return
        except urllib.error.HTTPError as error:
            delay = _retry_delay(error, attempt)
            if delay is None or attempt == attempts:
                raise SystemExit(f'{URL}: HTTP {error.code}') from error
        except (urllib.error.URLError, TimeoutError, ConnectionError) as error:
            if attempt == attempts:
                raise SystemExit(f'{URL}: {error}') from error
            delay = _backoff(attempt)
        time.sleep(delay)


def _backoff(attempt: int) -> float:
    return (1 << (attempt - 1)) + random.uniform(0, 1)


def _retry_delay(error: urllib.error.HTTPError, attempt: int) -> float | None:
    if error.code == 429:
        retry_after = error.headers.get('Retry-After') if error.headers else None
        if retry_after is not None:
            try:
                seconds = float(retry_after)
            except ValueError:
                return None
            return max(0.0, seconds) if seconds <= 60 else None
        return _backoff(attempt)
    if 500 <= error.code < 600:
        return _backoff(attempt)
    return None

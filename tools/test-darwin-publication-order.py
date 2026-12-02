#!/usr/bin/env python3
"""F34 (B5 R16/R20): the Darwin code publication sequence in ART patch 0815 keeps its order:
dc cvau -> dsb ish -> sys_icache_invalidate -> dsb ish -> isb, and the flush happens in
CommitCode before the entry point can be published (ScopedCodeCacheWrite flips to EXEC on scope
exit). Static check of the patch text: the runtime itself is only testable on a Mac (T-04)."""
import pathlib
import re
import sys

patch = pathlib.Path(__file__).resolve().parent.parent / 'patches/art/0815-macos-sigbus-and-code-publication.patch'
added = [l[1:] for l in patch.read_text().splitlines() if l.startswith('+') and not l.startswith('+++')]
text = '\n'.join(added)
m = re.search(r'static bool DarwinPublishCode.*?\n\}\n', text, re.S)
if not m:
    sys.exit('FAIL: DarwinPublishCode missing from 0815')
body = m.group(0)
order = ['dc cvau', 'dsb ish', 'sys_icache_invalidate', 'dsb ish', 'isb']
pos = -1
for token in order:
    i = body.find(token, pos + 1)
    if i < 0:
        sys.exit('FAIL: %r not found after position %d in DarwinPublishCode' % (token, pos))
    pos = i
if body.count('dsb ish') != 2:
    sys.exit('FAIL: expected exactly two dsb ish')
call = text.find('DarwinPublishCode(x_memory, total_size)')
if call < 0:
    sys.exit('FAIL: CommitCode does not call DarwinPublishCode on the executable address')
if 'if (cache_flush_success && !IsMapJit())' not in text:
    sys.exit('FAIL: the generic i-cache flush is not skipped for the MAP_JIT view')
for needle in ('art_darwin_sigbus_handler', 'AddSpecialSignalHandlerFn(SIGBUS', 'RemoveSpecialSignalHandlerFn(SIGBUS, art_darwin_sigbus_handler'):
    if needle not in text:
        sys.exit('FAIL: SIGBUS wiring %r missing' % needle)
print('ok: publication order dc cvau < dsb < sys_icache_invalidate < dsb < isb; SIGBUS wired')

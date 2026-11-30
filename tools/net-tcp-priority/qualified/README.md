# Qualified source transitions

`../test-selected-policy.py` pins the exact bytes of the sources that the
selected TCP component was reviewed against. A later change to one of those
sources is admitted only as a pinned, reversible transition: a `*.patch` here
holds its exact delta, a `*.json` receipt holds the baseline commit and the
digests of both endpoints, and the policy reverses the patch before it runs
every older check on the bytes that check reviewed. These files are source
identity only; none of them qualifies native or Windows execution.

## arm64 libc.so image transition (`arm64-libc-image-source.*`)

#683 gives arm64 guest code an arm64 libc.so image and the main program's
headers: `shim.cc` lists its core table for the image, and `procfs.cc` gives
AT_PHDR/AT_PHENT/AT_PHNUM in `/proc/self/auxv` and names the image in
`/proc/self/maps`. It is the newest transition, listed and reversed first.
After a reviewed change to these sources run

    python3 tools/net-tcp-priority/qualified/regenerate-arm64-libc-image-source.py
    python3 tools/net-tcp-priority/test-selected-policy.py --selftest

## Robust-walk exit status transition (`robust-exit-status-source.*`)

The N29 follow-up to #752 passes each bionic exit path's own exit status
(`shim.cc`, `extra_bionic.cc`, `process_bionic.cc`) to the robust walk, whose
watchdog ends a process still alive after the walk with that status. It is
listed and reversed right after the arm64 libc.so image transition. After a reviewed change to
these sources run

    python3 tools/net-tcp-priority/qualified/regenerate-robust-exit-status-source.py
    python3 tools/net-tcp-priority/test-selected-policy.py --selftest

## Process-shared futex transition (`pshared-futex-source.*`)

Issue #56 N29 changes four pinned sources: `posix.cmake` builds
`robust_list.cc`, and the bionic exit paths in `shim.cc`, `extra_bionic.cc`
and `process_bionic.cc` walk the robust futex lists (and `shim.cc` restarts
an interrupted `FUTEX_LOCK_PI`). It is listed and reversed right after the
robust-walk exit status transition. After a reviewed change to these sources run

    python3 tools/net-tcp-priority/qualified/regenerate-pshared-futex-source.py
    python3 tools/net-tcp-priority/test-selected-policy.py --selftest

with the same baseline rules as the native P0 transition below.

## Native P0 transition (`native-p0-source.*`)

The sources listed in `native-p0-source.json` differ from their baseline on
main by `native-p0-source.patch`; the policy lists the transition first in
`SOURCE_TRANSITIONS`, because it is the newest. After a reviewed change to any
of them, regenerate the patch and receipt and update the policy's pin:

    python3 tools/net-tcp-priority/qualified/regenerate-native-p0-source.py
    python3 tools/net-tcp-priority/test-selected-policy.py --selftest

Pass a commit as the first argument to move the baseline, which is needed
when main itself changed one of these sources and was merged into the branch;
paths after it join the transition.
The script computes digests; it does not review anything. Read the regenerated
patch as the source change it is. `test-vector-policy.py`, which CI runs, also
runs the negative controls of this transition.

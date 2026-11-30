# 0088: AF_UNIX credentials and descriptor passing

Status: accepted, 2026-11-20 (the maintainer accepted the credentials' trust
boundary in section 2). Phases 1, 2 and 3 are implemented for socketpairs;
section 5 records where the implementation differs from sections 1 and 3.

## Context

Gesher's `AF_UNIX` sockets are loopback TCP (stream) and connected UDP
(`SOCK_SEQPACKET`, `SOCK_DGRAM`) pairs (`SOCK_SEQPACKET` is TCP since N44,
section 5) ([0009](0009-socket-fds.md),
[0027](0027-input-channel-and-win32-translation.md)). They carry bytes only:
`sendmsg` with control data fails with `EOPNOTSUPP`, `recvmsg` returns no
control data, and `SO_PASSCRED` and `SO_PEERCRED` fail with `ENOPROTOOPT`
(0009 "Known gaps", [network.md](../network.md) "ADR 0009 socket gap audit").
Binder carries file descriptors backed by a Windows handle (files, pipes,
memfds) but not sockets (`compat/posix/src/binder.cc`, `SendFds`).

Both multi-process browsers stop on this, after the fixes for their earlier
failures (#201, #203–#207):

- **Firefox** (GeckoView): `GeckoCrashHelper` creates
  `socketpair(AF_UNIX, SOCK_SEQPACKET)` and sets `SO_PASSCRED` on its server
  end. That fails with `ENOPROTOOPT`, so the helper's sockets are -1, and
  Gecko's Rust IPC connector aborts in `OwnedFd::from_raw_fd(-1)`
  (`toolkit/crashreporter/crash_helper_common/src/ipc_connector/unix.rs`):
  a deliberate `MOZ_CRASH` in `runGecko`.
- **Opera** (Chromium): `setsockopt(fd, SOL_SOCKET, SO_PASSCRED, 1)` on its
  IPC socket (`base::UnixDomainSocket::EnableReceiveProcessId`) fails, and a
  `CHECK` traps (`0x80000003`) right after the first window.

Beyond these first calls, both pass descriptors between processes:

- Chromium's Mojo and Gecko's IPC send handles (shared memory, sockets) with
  `SCM_RIGHTS` on `AF_UNIX` sockets.
- Both start their content/renderer/GPU processes as Android services and give
  them their IPC sockets through Binder (`ParcelFileDescriptor`).

On Android all three are kernel features: `SCM_CREDENTIALS` carries the
sender's pid, uid and gid, checked by the kernel; `SCM_RIGHTS` installs new
fds for the same open files in the receiver; Binder's `BINDER_TYPE_FD` does
the same for any fd.

Making `setsockopt(SO_PASSCRED)` succeed without delivering credentials
would report a capability Gesher does not have, and the next call
(`SCM_RIGHTS`) would fail anyway. It is not an option.

## Decision

### 1. A framed transport for Gesher's AF_UNIX sockets

Both ends of every Gesher `AF_UNIX` socket are Gesher's, so each message can
carry a small header. The header is internal; applications see Linux
semantics.

- **`SOCK_SEQPACKET` / `SOCK_DGRAM`** (datagrams): each datagram starts with
  a header:
  - a magic value and a version;
  - the sender's credentials (`pid`, `uid`, `gid`);
  - the number of descriptor tokens, followed by the tokens.

  `recvmsg`/`recv`/`read` strip the header. `MSG_TRUNC` and `MSG_CTRUNC`
  report as on Linux.
- **`SOCK_STREAM`**: the byte stream is cut into records, each with a header
  and a payload length. Linux attaches ancillary data to the first byte of
  the `sendmsg` that sent it, and a `recvmsg` does not read across that
  boundary. Records give the same boundary: a read stops at a record that
  carries control data. Plain `read`/`recv` of a record without control data
  behaves as now.
- **`poll`/`epoll` readiness** counts payload bytes, not header bytes. A
  stream socket is readable once a full header and at least one payload byte
  have arrived.
- **Compatibility:** the change switches every Gesher `AF_UNIX` socket at once
  (same version on both ends: one installed Gesher). The input channel (0027)
  and `LocalSocket` (`compat/framework/local_socket.cc`) use the same layer
  and are re-validated.

### 2. Credentials: `SO_PASSCRED`, `SO_PEERCRED`, `SCM_CREDENTIALS`

- **`setsockopt(SO_PASSCRED)`** is recorded per open file description.
  `getsockopt(SO_PASSCRED)` reports it.
- **`recvmsg` on a socket with `SO_PASSCRED`** returns `SCM_CREDENTIALS` with
  the credentials from the message's header. An explicit `SCM_CREDENTIALS`
  that a sender passes is accepted only with its own pid/uid/gid, as Linux
  allows an unprivileged process.
- **`SO_PEERCRED`** returns the peer's credentials, exchanged when the
  connection is made: `socketpair`, `connect`/`accept`.
- **Trust boundary (decided):** Linux's kernel guarantees the credentials.
  Here they are the sender's claim, exactly as trustworthy as the loopback
  transport itself: any local process can already connect to the loopback
  ports that back Gesher's `AF_UNIX` sockets (a pre-existing property of
  0009). A datagram without Gesher's header is dropped, so a foreign sender
  cannot make a message appear without credentials. Broker attestation per
  message was not required. Verifying the claimed pid against the source
  port's owner (`GetExtendedUdpTable`) is possible where the sending socket
  was created by its sender, and is not done in phase 1.
- **Phase 1 as implemented:**
  - socketpair datagram pairs (`SOCK_SEQPACKET`, `SOCK_DGRAM`) are framed,
    with `SO_PASSCRED`, `SCM_CREDENTIALS` and `MSG_CTRUNC`;
  - `SO_PEERCRED` works on every socketpair;
  - `SO_PASSCRED` on stream pairs still fails with `ENOPROTOOPT`, until stream
    framing.

### 3. Descriptors: a broker for `SCM_RIGHTS` (and Binder)

`binderd` already opens Gesher processes with `PROCESS_DUP_HANDLE` and
duplicates handles between them for Binder (`DuplicateRemoteHandle`). It
becomes the descriptor broker:

- **Send:** for each fd in `SCM_RIGHTS`, the sender:
  1. registers the descriptor with the broker. The broker duplicates the
     Windows handle into itself; for a socket, it duplicates the `SOCKET`
     with the descriptor's Gesher state: type, family, `O_NONBLOCK`, options.
  2. receives a random 128-bit token;
  3. puts the token in the message header.

  An fd that cannot travel (an eventfd, an epoll fd, an inotify fd, the
  binder fd) fails the `sendmsg` with `EINVAL`. Nothing is sent.
- **Receive:** for each token, the receiver asks the broker. The broker
  duplicates the handle into the receiver; for a socket, it uses
  `WSADuplicateSocketW` for the receiver's pid, and the receiver creates the
  socket with `WSASocketW(FROM_PROTOCOL_INFO)` and registers it. The new fd
  number is put in the `SCM_RIGHTS` data. `MSG_CMSG_CLOEXEC` applies.
- **Lifetime:** as on Linux, in-flight descriptors stay valid until they are
  received or the message is discarded. The broker drops a token when it is
  claimed, when the receiving end discards a message (close of the last
  reference to the socket that held it), or when the sending process group is
  gone. Per-sender limits mirror Linux's: `SCM_MAX_FD` (253) per message and
  an in-flight limit (`ETOOMANYREFS`).
- **Binder:** `BINDER_TYPE_FD` objects for sockets use the same tokens, so a
  socket in a `ParcelFileDescriptor` reaches a service in another process.

### 4. Phases

1. Framing and credentials (sections 1 and 2): Firefox's and Opera's first
   calls succeed honestly.
2. The broker and `SCM_RIGHTS` for handle-backed fds and sockets (section 3).
3. Binder `BINDER_TYPE_FD` for sockets through the broker.

Each phase is a PR with contract tests:

- NDK programs on the installed Gesher, for sockets across processes:
  fork/exec children, sockets passed through Binder;
- byte-level stream/datagram boundary tests;
- the browsers as e2e evidence.

### 5. As implemented

- **Binder (phase 3)** does not use broker tokens. binderd already duplicates
  each `BINDER_TYPE_FD` handle into the receiver; a socket's fd sends its
  `SOCKET` handle, and its description's state (datagram or stream pair,
  `SO_PASSCRED`, `O_NONBLOCK`, `SO_PEERCRED`'s pid) travels in the fd object's
  `pad_flags`, which the kernel ABI leaves unused, and `SO_PEERCRED`'s uid in
  the high 32 bits of its `cookie`, whose low bits keep libbinder's value
  (`TransferSocket`, `AdoptSocket` in `socket.cc`). Through the broker the
  same 64-bit metadata travels with each handle. The received end reports the
  pair's creator, not the receiver, which may run as another uid. The receiver registers the duplicated handle as
  a socket. Sockets are duplicated with `DuplicateHandle`, as inherited
  sockets are, not `WSADuplicateSocketW`: the broker does not know the
  receiver when the descriptor is deposited.
- **Unix socketpair identity** travels in Binder wire version 5 and rights
  protocol 7. `SO_TYPE` retains `SOCK_SEQPACKET` even with the existing UDP
  backing, `SO_DOMAIN` reports `AF_UNIX`, and `SO_PROTOCOL` reports zero.
  Both ends of an anonymous pair report unnamed Unix addresses. An incoming
  message from an unnamed peer has no source address. This retains the same
  logical type and endpoint after duplication and transfer. Datagram
  backpressure and last-peer shutdown still follow the existing transport.
- **The broker (phase 2)** is a third kind of binderd connection
  (`binder_wire.h`, `kHelloRights`). binderd knows the caller by the pipe's
  client process id. Tokens are 128 bits from `BCryptGenRandom`. Datagram pairs
  carry the token after the header (`descriptors` is the count, `size` 40).
  With rights protocol 6, `MSG_PEEK` duplicates the group's handles into
  fresh receiver descriptors and leaves the group queued for the next read,
  as Linux does: on datagram pairs and on `SOCK_SEQPACKET` records alike.
- **Open file descriptions** travel with ordinary files and pipes through both
  Binder and `SCM_RIGHTS`. The sender pins the file and its shared description
  until the broker duplicates both; the receiver adopts that pair atomically.
  Shared status and revocation therefore survive forwarding a BlobStore
  descriptor from Binder through an AF_UNIX socket. Socket records use their
  distinct socket metadata and never acquire a file-description section.
  Binder protocol 4 and rights protocol 5 introduced these records.
  The broker rejects older peers that cannot carry
  these ownership records. Ordinary Binder files retain all cookie bits.
  Memfd I/O checks seals on the pinned native file, including stream writes
  and append's actual EOF, so descriptor-number reuse cannot redirect policy
  checks to a different file.
- **Stream pairs are not framed.** A record header cannot keep a nonblocking
  stream `send`'s partial-write result without buffering bytes Gesher would
  then have to flush by itself. Instead, a stream pair's descriptors wait in
  a queue at the broker, keyed by the connection's two loopback ports, and are
  queued before the bytes sent with them are written, at the position of
  their first byte in the stream. Each end's positions (bytes sent from it and
  read at it) are kept in a section the broker owns, by the end's loopback
  port, by every process that holds the end, so they follow it through
  Binder, `SCM_RIGHTS` and `exec`. A read takes the groups whose first byte it
  returned, when the broker's doorbell (the lowest waiting position per
  receiving port) says one is due: into the control buffer, as many as fit,
  with `MSG_CTRUNC` for the rest; a read without control data (`read`,
  `recv`, `recvmsg` without room) discards them, as on Linux. Descriptors
  therefore never arrive with bytes sent before them. That is a contract
  Gecko's IPC checks: a channel that holds descriptors when its input ends at
  a message boundary is closed as a rogue sender (`ipc_channel_posix.cc`).
  When descriptors arrived early, Firefox's content-to-GPU channel was closed
  that way under load, and the page stayed white.
  Stream boundaries (N43): as Linux's `unix_stream_read_generic`, a read
  ends after the bytes of a `sendmsg` that carried descriptors (bytes sent
  before them without descriptors join it): it returns neither bytes sent
  after them nor a second message's descriptors, also with `MSG_WAITALL`
  and for `read`/`recv` without control data. A group records how many bytes
  were sent with it; when the doorbell shows a group beginning among the
  bytes a read could return, the read asks the broker where that chunk ends
  (`kRightsBound`: its bytes, cut at the next group's first byte) and stops
  there. A read takes only bytes already queued (`FIONREAD`, after a
  one-byte peek when none are), so that every group that begins among them
  was deposited, and is in the doorbell, before the read is cut. Differences
  from Linux:
  - the chunk is the whole `sendmsg`: Linux cuts a large one into buffers
    of about half `SO_SNDBUF` and ends the read after the first; a
    `sendmsg` that Windows took only in part leaves the rest of its
    recorded length to the bytes sent after it;
  - `MSG_PEEK` stops at the same boundary but installs no descriptors on a
    stream pair (Linux's `unix_peek_fds` does);
  - two threads or processes writing on one end at once can make a group's
    position precede bytes written concurrently with it.
- **SOCK_SEQPACKET pairs are TCP (roadmap N44).** A loopback UDP pair drops
  a datagram when the receiver is full and has no hangup. A SOCK_SEQPACKET
  pair is now a loopback TCP connection carrying records: each starts with a
  32-byte header (`winsock.cc`'s `UnixRecordHeader`: magic, version, the
  sender's credentials, the descriptor count followed by the broker token,
  the payload length, and a kind), and a read takes exactly one record. The
  pair keeps `SOCK_DGRAM`'s credentials and `SCM_RIGHTS` handling (the token
  travels in the record header; a read without control data discards the
  record's descriptors). What it gives that UDP did not:
  - backpressure: the native socket stays nonblocking; Windows takes a
    nonblocking send whole or not at all while its send buffer is below
    `SO_SNDBUF` (measured, including sends larger than the buffer), so a
    record is never split, a full peer fails `O_NONBLOCK` writers with
    `EAGAIN` and blocks the others until the reader drains. `SO_SNDBUF`
    and `SO_RCVBUF` keep Linux's doubled values; the native receive buffer
    stays at 512 KiB so that a record at the head of the queue always
    arrives whole without the reader;
  - end of file: the peer's close is a FIN: queued records are read, then 0,
    `POLLHUP`, and writes fail with `EPIPE`. `shutdown(SHUT_WR)` sends an
    in-band end marker instead of a FIN (the peer reads 0 after the records
    before it, and can still write); `SHUT_RDWR` sends both; `SHUT_RD`
    makes an empty queue read 0;
  - a peer closed with records unread resets the connection: the next read
    is `ECONNRESET`, later reads 0 and writes `EPIPE`, as on Linux.
  A read that reaches the end marker consumes it and remembers it (later
  reads 0, `POLLRDHUP`), so closing afterwards is a FIN, not a reset; a
  record Windows takes only in part (never observed) keeps its tail in the
  description, sent before anything else, and the end is not writable
  meanwhile. `EMSGSIZE` follows the current `SO_SNDBUF` (payload larger than
  `SO_SNDBUF` - 32). Differences from Linux: capacity follows `SO_SNDBUF` in
  payload bytes, where Linux also counts per-record overhead. A close over
  unread records is a reset in band: the last holder of the end takes the
  unread records off its queue (releasing their descriptors), sends a reset
  marker and closes in order. Once the closer's end has arrived (its FIN,
  `POLLHUP`; it can follow `close()` by a moment, and a read before it takes
  a queued record first), the survivor reports `ECONNRESET` first (with
  `POLLERR`), as Linux reports the pending error, then reads the records
  queued for it, then 0. Records queued for the survivor are lost only when
  another process still holds a duplicate of the closing end (nothing is
  taken from the queue then, and Windows' reset discards them) or when
  records arrive in the short window between the last drain and
  `closesocket`. The close is never made abortive, which would discard them.
  After the closer's own `shutdown(SHUT_RDWR)` its sending side is ended and
  carries no marker: the survivor reads its records, then 0, and gets no
  `ECONNRESET` (Linux reports one). A marker that cannot leave within the
  close's bound (behind a record tail Windows has not taken) arrives cut,
  which reads as `ECONNRESET`, or not at all, which reads as 0. After the
  closer's `SHUT_WR` the reset marker follows its end marker, and the
  survivor reports `ECONNRESET` before that end. `SHUT_RD` does not make the
  peer's writes fail; a write is not refused with a pending `ECONNRESET`
  first (it is `EPIPE`); Gesher raises
  no `SIGPIPE` for sockets (nor pipes), so `EPIPE` is the only report; two
  processes reading the same end at once can interleave a record (one
  process's readers are serialized).
- **Receiver close (N43, rights protocol 8).** As Linux purges a closed
  socket's queue (`unix_release_sock`), descriptors waiting for an end are
  released when the last handle of that end closes, in whatever process
  (`NtQueryObject`'s handle count; a handle the broker holds for an end in
  flight counts, so an end in transit keeps its queue). A stream end sets
  `retired` in its positions slot and retires its queue at the broker
  (`kRightsRetire`) before the native close; deposits for a retired queue
  fail with `EPIPE`. A datagram end takes its unread datagrams and releases
  their groups; a `SOCK_SEQPACKET` end already took its unread records
  (above). Released groups come back to the closing process, which closes
  them as a receiver without control data would: an `AF_UNIX` end among
  them that was in flight runs the same release in turn (from a work list,
  so a long chain of ends in flight does not deepen the stack). A pipe whose
  only writer waited for a closed receiver therefore reaches end of file
  (`tools/unix-rights-retirement`, #639). An end whose last holder exits
  without closing it releases nothing itself; the broker then releases the
  stream queues whose receiving connection has no row at all left in
  Windows' TCP table (a queue waits behind unread bytes, so a killed
  receiver's connection was reset; any row, `TIME_WAIT` included, counts as
  alive, as an open end reaches it after both sides' `shutdown(SHUT_WR)`).
  It does so when a rights connection ends (at most once a second) and
  before it refuses a sender over its quota; the table is read outside the
  broker's lock and applied only to groups deposited before the read. Not released: such queues' sockets in
  flight do not release their own queues in turn (the broker closes their
  handles), the groups of datagrams queued for an end whose holder died,
  and a datagram that arrives between a datagram end's drain and its native
  close.
- **Per-sender quota (N43).** Each deposit carries the sender's
  `RLIMIT_NOFILE`, and the broker counts descriptors in flight per sending
  process, by its rights connection (a number of the broker's own, not the
  pid, which Windows reuses; the count ends with the connection): as Linux's
  `too_many_unix_fds`, a sender that already has more than its limit in
  flight gets `ETOOMANYREFS`. Linux counts per user; Gesher's senders are
  processes. The broker's total limit (65536) remains.
- **SO_LINGER on pair ends (N43).** Linux records it and an `AF_UNIX` close
  neither lingers nor resets. Gesher keeps it in the open description, never
  on the loopback socket: there the close of any one handle of the end (in
  another process, or the broker's while it checks a stream end) would
  linger, or reset the connection for every holder with linger 0. A socket
  presented to the broker as a stream end with linger on is not a pair end:
  it is refused, and its linger is turned off before the broker's copy
  closes.
- **Authenticated stream queues (N43).** A deposit into, take from, bound or
  retire of a stream connection's queue names the caller's handle of its end
  of that connection; the broker duplicates it and checks its loopback ports
  against the queue's key (Winsock `getsockname`/`getpeername`), and refuses
  others with `EPERM`. A broker without Winsock answers `EOPNOTSUPP` to
  them all, deposits included, so no stream group waits for a check it
  cannot make. A process that holds no end of a connection cannot take its
  descriptors or put descriptors before its reader. Datagram groups are
  claimed by their 128-bit token, which only the datagram carries. What
  stays a claim: the stream positions section, including each end's
  `retired` flag, is writable by every Gesher process, so a process could
  move another connection's positions (and make its descriptors arrive
  early or late, never to it) or mark an end retired (its senders' later
  descriptors then fail with `EPIPE`); credentials remain the sender's
  claim (section 2). As section 2 records, Gesher's processes run as one
  Windows user without an AppContainer (the AppContainer mode of ADR 0090
  is experimental), so a process could reach another's handles anyway;
  these checks keep the broker from handing them out.
- **Protocol 8 sections.** The doorbell and stream positions sections are
  named for the rights version (`...-v8-`): processes and a broker of
  different versions refuse each other's hello and never share them, so a
  process of an older install reads its stream pairs without descriptors
  rather than misreading this broker's. Gesher's processes and binderd come
  from one install and restart together.
- **Not done:** `SCM_RIGHTS` on named `AF_UNIX` sockets (native Windows
  `AF_UNIX`, which has no ancillary data and no per-connection identity the
  broker could key a queue by) and on `AF_INET` sockets still fails with
  `EOPNOTSUPP`; so does `SCM_RIGHTS` without a broker (`$GESHER_BINDER`).
  Linux's garbage collection of sockets in flight that only reach
  themselves is not done either.

## Consequences

- Every `AF_UNIX` message pays a small header and, for descriptors, broker
  round trips. Throughput is measured against the input channel's needs
  (0027) before phase 1 is merged.
- Apps that check `SO_PEERCRED`/`SCM_CREDENTIALS` get the real pid, uid and
  gid of a Gesher sender. The trust boundary in section 2 is documented, and
  not silently equated with the kernel's.
- Descriptor kinds outside section 3's list keep failing explicitly. Each
  added kind needs its own transfer.

## Rejected

- **Accepting `SO_PASSCRED` without delivering credentials:** a fabricated
  capability. The browsers would fail one call later.
- **Pushing handles from the sender into the receiver:** the sender does not
  know which process holds the other end now. Sockets move through `exec`,
  Binder and `SCM_RIGHTS` itself.
- **Pulling handles straight from the sender's process with a claimed
  pid/handle pair:** a forged message could make the receiver duplicate, or
  close with `DUPLICATE_CLOSE_SOURCE`, arbitrary handles of another Gesher
  process. Tokens issued by the broker cannot be forged that way.

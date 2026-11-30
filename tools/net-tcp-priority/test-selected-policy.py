"""Pure selected-consumer source/DAG preservation checks; no native execution."""
from pathlib import Path
import ast,hashlib,json,subprocess,tempfile
ROOT=Path(__file__).resolve().parents[2]
# Exact source transitions layered over the receipts below. Every check keeps
# running on its original inputs: reading a source a transition covers yields
# its bytes before that exact, separately pinned delta (the newest transition
# is reversed first). Each step verifies the current bytes, the reverse and
# forward reconstruction and the predecessor at the transition's baseline on
# main. A transition grants no runtime or supplier authorization.
# - #671 makes AF_UNIX SOCK_SEQPACKET pairs framed records over loopback TCP.
# - #695 opens libraries stored in an APK ("base.apk!/<entry>") from dlopen.
# - #683 maps only the main thread's Linux TID to the process ID.
# - #692 counts and lists this process's threads without a system-wide snapshot.
# - #691 presents arm64-v8a ABI properties to arm64-only app processes.
# - #683 gives arm64 guest code a vDSO (AT_SYSINFO_EHDR, [vdso]) and the
#   translated CPU's AT_HWCAP/AT_HWCAP2/AT_PLATFORM in /proc/self/auxv.
# - #683 (#725) makes mprotect of an unaligned start EINVAL before the
#   zero-length success, as Linux's do_mprotect_pkey does.
# - N06 (#738) makes guest dlclose reference counted: the last one unloads the
#   library, RTLD_NOLOAD is honoured for every path, and GESHER_TRACE_DL
#   prints dlopen flags.
SOURCE_TRANSITIONS=(
 ('tools/net-tcp-priority/qualified/elf-unload-source','c632bf8f5fa6454077e5020c24cd7e5d5d8690f585df66c942ca76561bd7fa9a'),
 ('tools/net-tcp-priority/qualified/arm64-vdso-auxv-source','de59d446a283074906121fd022858c7b690e2a0f04c69faadeb3915be58b051a'),
 ('tools/net-tcp-priority/qualified/seqpacket-source','adbd1d27a67dc69dff7c4888d31ae65cc1a251b6438110860e166ea526eb8d9f'),
 ('tools/net-tcp-priority/qualified/mprotect-alignment-source','0a207dec5295a27a0bfd90178c997702cff1e4d37129895efa1406d50a94b45f'),
 ('tools/net-tcp-priority/qualified/apk-zip-dlopen-source','151e46faad01a5397e8cf5c6295855898cb0bb2f1cd5cd4b3f28dd3ddd69b054'),
 ('tools/net-tcp-priority/qualified/procfs-perf-source','dbdf5cd8c33df76348a2bbc3428d8079c39f5d3f33b0b23dd032f6bfd088f932'),
 ('tools/net-tcp-priority/qualified/arm64-abi-source','e0fb001fbc6287003ceb6c007e10f02bb16abebab537e702682f98fc9e44f92c'),
 ('tools/net-tcp-priority/qualified/gettid-source','5947113f7c240ece50ac307432332f30de065f5a38d10bcb90798f3024b35f65'),
)
# Loading this module again (sibling policies import it) must not stack readers.
_SOURCE_BYTES=getattr(Path.read_bytes,'gesher_source_bytes',Path.read_bytes)

def transition_paths(stem):
 return tuple(sorted(json.loads(_SOURCE_BYTES(ROOT/(stem+'.json')))['after_sha256']))

def preceding_transition_source(stem,receipt_sha256,path,current):
 raw=(ROOT/(stem+'.json')).read_bytes()
 assert hashlib.sha256(raw).hexdigest()==receipt_sha256,stem+'.json'
 receipt=json.loads(raw)
 patch=(ROOT/(stem+'.patch')).read_bytes()
 assert hashlib.sha256(patch).hexdigest()==receipt['patch_sha256'],stem+'.patch'
 paths=sorted(receipt['after_sha256'])
 assert sorted(receipt['before_sha256'])==paths and path in paths,('transition paths changed',stem)
 sections=patch.split(b'diff --git ')
 assert sections[0]==b'' and [s.split(b'\n',1)[0].decode().split(' b/',1)[1] for s in sections[1:]]==paths,('transition patch paths changed',stem)
 section=b'diff --git '+sections[1+paths.index(path)]
 assert hashlib.sha256(current).hexdigest()==receipt['after_sha256'][path],('reviewed endpoint changed',stem,path)
 with tempfile.TemporaryDirectory(prefix='gesher-source-transition-') as temporary:
  work=Path(temporary)
  (work/path).parent.mkdir(parents=True,exist_ok=True)
  (work/path).write_bytes(current)
  subprocess.run(['git','apply','--reverse','--unidiff-zero','--check','-'],input=section,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','--reverse','--unidiff-zero','-'],input=section,cwd=work,check=True,capture_output=True)
  before=_SOURCE_BYTES(work/path)
  assert before!=current,('empty transition',stem,path)
  assert hashlib.sha256(before).hexdigest()==receipt['before_sha256'][path],('predecessor changed',stem,path)
  assert before==subprocess.check_output(['git','-C',str(ROOT),'show',receipt['baseline']+':'+path]),('baseline changed',stem,path)
  subprocess.run(['git','apply','--unidiff-zero','-'],input=section,cwd=work,check=True,capture_output=True)
  assert _SOURCE_BYTES(work/path)==current,('forward endpoint changed',stem,path)
 return before

_TRANSITION_TARGETS={}
for _stem,_sha in SOURCE_TRANSITIONS:
 for _path in transition_paths(_stem):_TRANSITION_TARGETS.setdefault(ROOT/_path,[]).append((_stem,_sha,_path))
# Transitions cut after ADR 0098's private-maps additions (baseline at or after
# them): reversed before those additions.
_NEWER_THAN_PRIVATE_MAPS=('tools/net-tcp-priority/qualified/arm64-vdso-auxv-source',
                          'tools/net-tcp-priority/qualified/mprotect-alignment-source')
def _source_before_newer_than_private_maps(self):
 data=_SOURCE_BYTES(self)
 for stem,sha,path in _TRANSITION_TARGETS.get(self,()):
  if stem in _NEWER_THAN_PRIVATE_MAPS:data=preceding_transition_source(stem,sha,path,data)
 return data
def _read_source_before_transitions(self):
 data=_source_before_newer_than_private_maps(self)
 targets=_TRANSITION_TARGETS.get(self,())
 # ADR 0098's private-maps additions are newer than every other transition.
 for path in globals().get('PRIVATE_MAPS_SHA256',()):
  if self==ROOT/path:data=preceding_private_maps_source(path,data)
 for stem,sha,path in targets:
  if stem not in _NEWER_THAN_PRIVATE_MAPS:data=preceding_transition_source(stem,sha,path,data)
 return data
_read_source_before_transitions.gesher_source_bytes=_SOURCE_BYTES
Path.read_bytes=_read_source_before_transitions
BASE='657fb27a63c8171d540d6890ad47aa5fba5d26b2'
# fd.cc gained reviewed nested-epoll readiness and waiter wakeups. Keep those
# exact bytes pinned independently from the original TCP snapshot.
FD_BASE='0aafccec6d7c2cfdd88d73e721a3e1ce523edf2b'
# Positioned I/O exposes the existing logical-device lookup. Stream close and
# reopen additionally retire device metadata before descriptor reuse. Pin both
# exact additions at their original namespace boundary; retain every other
# registry, epoll and TCP byte against FD_BASE except the poll storage changes below.
# tools/test_stream_device_lifetime.py covers production-adapter cleanup,
# descriptor reuse, aliases, failed closes/reopens and errno preservation.
FD_DEVICE_LOOKUP=b'bool DeviceFromFd(int fd, Device* device) { return LookupDevice(fd, device); }\n\n'
FD_STREAM_DEVICE_RETIREMENT=b'''void ForgetStreamDevice(int fd, bool closed_or_replaced) {
  Device device;
  if (!LookupDevice(fd, &device)) return;
  int saved = errno;
  if (closed_or_replaced || HandleFromFd(fd) == INVALID_HANDLE_VALUE) ForgetOfd(fd);
  errno = saved;
}

'''
# Reversing the exact OFD transition restores main's prior separate-device cleanup.
FD_PRECEDING_STREAM_DEVICE_RETIREMENT=FD_STREAM_DEVICE_RETIREMENT.replace(b'ForgetOfd(fd);', b'ForgetDevice(fd);')
FD_DEVICE_INSERTION=b'}  // namespace gesher\n\nusing gesher::Device;\n'
# Outer poll reuses bounded working storage. Pin the helper as well as the
# complete fd.cc and allow only the exact storage substitutions at the call
# site. The event-loop fixture covers reentry, references and capacity release.
FD_SHA256='2467a04d74956dbac19e851434cb19450a315f638cbc2e28f015799de5ad8d9c'
FD_POLL_SCRATCH_HEADER='compat/posix/src/poll_scratch.h'
FD_POLL_SCRATCH_SHA256='669038c41eb20231d58c371f1ad38ff2e340525a938c476635481d68e7e0d393'
FD_POLL_SCRATCH_REPLACEMENTS=(
 (b'#include "internal.h"\n#include "record_lock_descriptors.h"\n',
  b'#include "internal.h"\n#include "poll_scratch.h"\n#include "record_lock_descriptors.h"\n'),
 (b'''constexpr short kOut = POLLOUT | POLLWRNORM;

// Readiness of a non-socket fd:''',
  b'''constexpr short kOut = POLLOUT | POLLWRNORM;

struct FdPollScratch {
  std::vector<gesher::ws::PollEntry> sockets;
  std::vector<nfds_t> socket_index;
  std::vector<std::shared_ptr<gesher::EventFd>> eventfds;
  std::vector<nfds_t> eventfd_index;
  std::vector<HANDLE> handles;

  void Reset() {
    gesher::ClearPollScratch(handles);
    gesher::ClearPollScratch(eventfd_index);
    gesher::ClearPollScratch(eventfds);
    gesher::ClearPollScratch(socket_index);
    gesher::ClearPollScratch(sockets);
  }
};

// Readiness of a non-socket fd:'''),
 (b'''  std::vector<ws::PollEntry> sockets;
  std::vector<nfds_t> socket_index;
  // Held so that their events stay open while waited on.
  std::vector<std::shared_ptr<EventFd>> eventfds;
  std::vector<nfds_t> eventfd_index;
''',
  b'''  PollScratchLease<FdPollScratch> lease(nfds <= kPollScratchLimit);
  auto& scratch = lease.get();
  auto& sockets = scratch.sockets;
  auto& socket_index = scratch.socket_index;
  // Held so that their events stay open while waited on.
  auto& eventfds = scratch.eventfds;
  auto& eventfd_index = scratch.eventfd_index;
'''),
 (b'''  bool look_first = waiter != nullptr;
  std::vector<HANDLE> handles;
''',
  b'''  bool look_first = waiter != nullptr;
  auto& handles = scratch.handles;
'''),
)
# socket.cc gained the reviewed sendmsg ancillary-data rejection. Pin the
# published checkpoint independently; all other socket bytes and supplier
# inputs remain exact. Use the published commit, not local recovery history.
SOCKET_BASE='d5ad9aa318583ae3c3cca2d062ee964680e99e32'
# Independently reviewed bounded Poll scratch, with no descriptor/completion
# transport changes. Pin the published checkpoint and full bytes; additionally
# keep every byte outside the exact native-Poll region at the original epoch.
# tools/test_native_poll_allocations.py covers reentry, retirement, UDP retry,
# pending flags, wake sockets, bounded retention and thread-exit destruction.
WINSOCK_BASE='eb652ece90f327622d1971867ab1730ae71ea786'
WINSOCK_SHA256='190b659777f3df317e4dc90f9df322a95bd2c840ea00ad2976f9dbf56935b02d'
# One zero-time native sample confirms a waited OOB notification before it
# becomes Linux POLLPRI. Undo only this exact reviewed replacement before the
# unchanged checkpoint, hunk and full-byte validations below. The original
# shared TCP contract, including its immediate select before sender join, stays
# byte-identical. The native Poll fixture covers early wake, timeout, error,
# mixed readiness and real delayed data at the production boundary.
TCP_PRIORITY_WAKE_BEFORE=b'''      if (result != SOCKET_ERROR) break;
'''
TCP_PRIORITY_WAKE_AFTER=b'''      if (result != SOCKET_ERROR) {
        // A waited Winsock OOB notification can precede the readable byte.
        // Confirm the current level once without waiting before publishing
        // POLLPRI. The outer poll keeps its original deadline if it is absent.
        bool confirm_priority = false;
        if (sample_wait != 0 && result > 0) {
          for (const auto& fd : active)
            confirm_priority |= (fd.revents & fd.events & POLLRDBAND) != 0;
        }
        if (confirm_priority) { sample_wait = 0; continue; }
        break;
      }
'''
# The reviewed file repairs change only statvfs/fstatvfs volume queries,
# sched_getaffinity capacity validation, posix_fallocate, its limits header and
# memfd_create, the virtual-descriptor writev route and fcntl argument selection.
# Pin the complete reviewed file, then independently retain every byte outside
# the exact substitutions and regions below.
# TCP/socket gather and read/pread/pwrite-vector suppliers stay at BASE.
# Only the two exact fcntl preamble fragments below differ from BASE.
# writev routing is covered by tools/test_host_event_loop_contracts.py and the
# shared Windows host/guest event-loop fixture. Affinity behavior is covered by
# tools/test_ordinary_os_contracts.py; filesystem statistics by
# tools/test_statvfs_contracts.py, the Windows POSIX probe and both ELF fixtures.
SYSTEM_SHA256='3e6fc1241b54dbe11a203b01e208f2dba372101e4a54ea96d839da89f6e1c2b0'
# These exact fcntl preamble substitutions preserve the lock-pointer path
# and every other fcntl/socket byte. Getters consume no operand; only supported
# integer commands consume a promoted int. No function-sized exclusion is added.
FCNTL_REPLACEMENTS=(
 (b'''  // Win64 long is32bits. Consume Linux lock pointers BEFORE entering the
  // unchanged integer-command varargs path.
''',
  b'''  // Win64 integer operands are 32 bits; lock operands retain pointer width.
  // Consume lock pointers before the integer-command varargs path.
'''),
 (b'''  va_list args;
  va_start(args, cmd);
  long arg = va_arg(args, long);
  va_end(args);
''',
  b'''  int arg = 0;
  // Getter commands have no third argument; other supported commands take an int.
  if (cmd == F_SETFD || cmd == F_SETFL || cmd == F_DUPFD ||
      cmd == F_DUPFD_CLOEXEC || cmd == F_ADD_SEALS) {
    va_list args;
    va_start(args, cmd);
    arg = va_arg(args, int);
    va_end(args);
  }
'''),
)
# Pin reviewed select diagnostics and the calibrated Windows owner census.
# Derive the complete expected fixture from BASE using only these exact
# replacements. Every other assertion, deadline and byte stays pinned.
TCP_DIAGNOSTIC_REPLACEMENTS=(
 (br'''static void ready(int fd, bool urgent, int timeout = 0) {
  pollfd p{fd, POLLPRI, 0};
  require(poll(&p, 1, timeout) == (urgent ? 1 : 0), urgent ? "poll urgent" : "poll no urgent");
  require(p.revents == (urgent ? POLLPRI : 0), "priority mask");
  fd_set exceptions; FD_ZERO(&exceptions); FD_SET(fd, &exceptions);
  timeval zero{};
  require(select(fd + 1, nullptr, nullptr, &exceptions, &zero) == (urgent ? 1 : 0), "select exception count");
  require((FD_ISSET(fd, &exceptions) != 0) == urgent, "select exception membership");
}
''',
  br'''static void ready(int fd, bool urgent, int timeout = 0,
                  const char* phase = "scenario", int call_line = __builtin_LINE()) {
  pollfd p{fd, POLLPRI, 0};
  const int polled = poll(&p, 1, timeout);
  require(polled == (urgent ? 1 : 0), urgent ? "poll urgent" : "poll no urgent");
  require(p.revents == (urgent ? POLLPRI : 0), "priority mask");
  const short poll_revents = p.revents;
  fd_set exceptions; FD_ZERO(&exceptions); FD_SET(fd, &exceptions);
  timeval zero{};
  const int errno_before = errno;
  const int selected = select(fd + 1, nullptr, nullptr, &exceptions, &zero);
  const int errno_after = errno;
  auto diagnose = [&](bool member) {
    fprintf(stderr, "TCP_PRIORITY_SELECT_DIAGNOSTIC phase=%s line=%d fd=%d expected_urgent=%d "
            "poll_timeout_ms=%d poll_rc=%d poll_revents=%d select_rc=%d "
            "errno_before=%d errno_after=%d member=%d\n",
            phase, call_line, fd, urgent, timeout, polled, poll_revents, selected,
            errno_before, errno_after, member);
    errno = errno_after;  // Diagnostic I/O must not replace the assertion's errno.
  };
  if (selected != (urgent ? 1 : 0)) diagnose(FD_ISSET(fd, &exceptions) != 0);
  require(selected == (urgent ? 1 : 0), "select exception count");
  const bool member = FD_ISSET(fd, &exceptions) != 0;
  if (member != urgent) diagnose(member);
  require(member == urgent, "select exception membership");
}
'''),
 (b'''  require(pthread_create(&thread, nullptr, delayed, &a.sender) == 0, "sender thread");
  ready(a.receiver, true, 2000);
''',
  b'''  require(pthread_create(&thread, nullptr, delayed, &a.sender) == 0, "sender thread");
  ready(a.receiver, true, 2000, "delayed-arrival");
'''),
 (b'''  char byte{}; require(recv(a.receiver, &byte, 1, MSG_OOB) == 1 && byte == '?', "concurrent byte preserved");
  ready(a.receiver, false, 30);
''',
  b'''  char byte{}; require(recv(a.receiver, &byte, 1, MSG_OOB) == 1 && byte == '?', "concurrent byte preserved");
  ready(a.receiver, false, 30, "delayed-consumed");
'''),
)
TCP_OWNER_DIAGNOSTIC_REPLACEMENTS=(
 (b'''namespace gesher::test { int NativeUdpErrorControl(bool blocking); void NativeSupplierRetirement(); void DumpOwnHandleTypes(int mode, uintptr_t caller = 0, uintptr_t observer = 0); }
''',
  b'''namespace gesher::test { int NativeUdpErrorControl(bool blocking); void NativeSupplierRetirement(); void DumpOwnHandleTypes(int mode, uintptr_t caller = 0, uintptr_t observer = 0); }
namespace gesher::test {
void ObserveOwnerThreads(int mode, bool failed);
bool CalibrateOwnerThreads();
bool QualifiedOwnerThreadsMatch(int mode);
}
'''),
 (b'''static void owned_wait_controls() {
''',
  b'''static void owned_wait_controls() {
  require(gesher::test::CalibrateOwnerThreads(), "classify the actual Windows pool and reject a retained ordinary thread");
'''),
 (b'''    gesher::ws::OwnerCensus actual{}; require(gesher::ws::ReadConnectOwnerCensus(&actual), "actual production owner handle/thread census");
''',
  b'''    require(retired_operation.expired() && retired_description.expired(), "all product owner references retire after last close");
    gesher::ws::OwnerCensus actual{}; require(gesher::ws::ReadConnectOwnerCensus(&actual), "actual production owner handle/thread census");
'''),
 (b'''    require(actual.handles == baseline.handles && actual.threads == baseline.threads, "repeated real ownership returns to warm handle and thread baseline");
''',
  b'''    const bool owners_match = gesher::test::QualifiedOwnerThreadsMatch(mode);
    gesher::test::ObserveOwnerThreads(mode, actual.handles != baseline.handles || !owners_match);
    require(actual.handles == baseline.handles && owners_match, "repeated real ownership returns to warm handles and exact non-pool thread identities");
'''),
)
# The HOST-only observer calibrates the exact system entry address and pins
# product thread identities. Every production POSIX byte stays pinned.
OWNER_THREAD_DIAGNOSTIC_PATH='tests/net-tcp-priority/owner_thread_diagnostics.h'
OWNER_THREAD_DIAGNOSTIC_SHA256='dfa3b44ce619a6d1eb053bc43ac978f30172ff73ddc30342f6fe75a5ba6e63a3'
OWNER_THREAD_DIAGNOSTIC_INCLUDE=b'#include "owner_thread_diagnostics.h"\n'
OWNER_THREAD_CONTROLLER_BEFORE=r'''  if ($Context -eq 'host-posix') {
    foreach ($mode in 0..3) {
      if ($text -notmatch "(?m)^TCP_PRIORITY_OWNED_WAIT mode=$mode .*native_retired=1\r?$") { throw "Missing HOST actual mode/cancel/deadline context $mode" }
      if ($text -notmatch "(?m)^TCP_PRIORITY_OWNER_CENSUS mode=$mode handles=([0-9]+)/\1 threads=([0-9]+)/\2\r?$") { throw "Missing HOST repeated physical owner census $mode" }
'''
OWNER_THREAD_CONTROLLER_AFTER=r'''  if ($Context -eq 'host-posix') {
    if ($text -notmatch '(?m)^TCP_PRIORITY_OWNER_CLASSIFIER default_pool=1 ordinary_thread_rejected=1 exact_retirement=1\r?$') { throw 'Missing HOST calibrated pool and ordinary-thread negative control' }
    foreach ($mode in 0..3) {
      if ($text -notmatch "(?m)^TCP_PRIORITY_OWNED_WAIT mode=$mode .*native_retired=1\r?$") { throw "Missing HOST actual mode/cancel/deadline context $mode" }
      if ($text -notmatch "(?m)^TCP_PRIORITY_OWNER_CENSUS mode=$mode handles=([0-9]+)/\1 threads=[0-9]+/[0-9]+\r?$") { throw "Missing HOST exact process handle census $mode" }
      if ($text -notmatch "(?m)^TCP_PRIORITY_OWNER_IDENTITIES mode=$mode entries=([1-9][0-9]*)/\1 pool=[0-9]+/[0-9]+ matched=1\r?$") { throw "Missing HOST exact non-pool thread identities $mode" }
      if ($text -notmatch "(?m)^TCP_PRIORITY_OWNED_REFS mode=$mode operation=0 description=0\r?$") { throw "Missing HOST expired product owner references $mode" }
'''
# Only the successful protocol fixture's startup budget changed. Pin its exact
# reviewed bytes separately; controller, worker and execution gates retain BASE.
CONTROL_BASE='c62c0ea4f88447c64608851ecf661f630e259442'
# Reviewed fork-PR diagnostics add only optional source identity observations.
# Keep the original diagnostics byte-for-byte after removing these exact
# additions, and pin the complete new file independently. Acceptance remains
# in the callers; the helper still does not accept, reject or retry inputs.
RECEIPT_DIAGNOSTICS_SHA256='6f9c75a7042b6777893cddfaf000498414ad192f2d006cd6a41d429a51d39b77'
RECEIPT_SOURCE_PARAMETER=b'[Collections.IDictionary] $Expected = $null, [object] $SourceIdentity = $null)'
RECEIPT_SOURCE_BLOCK=b'''  if ($null -ne $SourceIdentity) {
    $Expected['source'] = $SourceIdentity.api_head_sha
    $Expected['checkout'] = $SourceIdentity.checkout_sha
    $Expected['head_repository_id'] = $SourceIdentity.head_repository_id
  }
'''
# This exact transition is applied in reverse to the current OFD and SCM_RIGHTS bytes,
# then EVERY earlier preservation assertion below still runs on its result.
# Coupled OFD/stdio/pipe source files are pinned by the same qualification.
# No supplier, socket core, fixture predicate, deadline or DAG is exempted.
OFD_QUALIFICATION_SHA256 = '0dc7b44ac7b546636b3be2ffa6f93489d47d9b6bd724354e4da07e84a034481e'
# Shared line input changes only these five complete sources. Reverse their
# exact pinned transition before the original OFD preservation checks below;
# retain that earlier manifest, all its digests and its runtime approval state.
# This source admission does not stand in for the Windows/native CI gates.
STDIO_LINE_QUALIFICATION_SHA256='83c559c6a16a1088013af39dc8938b61d2fb8a66ba9a5cc946956b7622735b31'
STDIO_LINE_PATHS=['compat/bionic/stdio_bionic.cc','compat/posix/include/gesher/stdio.h',
                  'compat/posix/src/misc.cc','compat/posix/src/stdio_output.cc',
                  'compat/posix/src/stdio_stream_buffer.h']
def preceding_stdio_line_sources(current):
 folder=ROOT/'tools/net-tcp-priority/qualified'
 raw=(folder/'stdio-line-source.json').read_bytes()
 assert hashlib.sha256(raw).hexdigest()==STDIO_LINE_QUALIFICATION_SHA256,'stdio line source qualification changed'
 qualification=json.loads(raw)
 assert qualification['baseline']=='6afcb6e671fc4f2d08a4a98220f9d9a906a327bf'
 assert qualification['native_runtime_approval'] is False
 assert qualification['paths']==STDIO_LINE_PATHS
 assert list(qualification['source_sha256'])==list(qualification['previous_sha256'])==STDIO_LINE_PATHS
 patch=(folder/'stdio-line-source.patch').read_bytes()
 assert hashlib.sha256(patch).hexdigest()==qualification['patch_sha256'],'stdio line transition patch changed'
 assert [line.decode().split(' b/',1)[1] for line in patch.splitlines() if line.startswith(b'diff --git ')]==STDIO_LINE_PATHS
 assert list(current)==STDIO_LINE_PATHS,'stdio line historical paths changed'
 for path,actual in current.items():
  assert hashlib.sha256(actual).hexdigest()==qualification['source_sha256'][path],path
 with tempfile.TemporaryDirectory(prefix='gesher-stdio-line-qualification-') as temporary:
  work=Path(temporary)
  for path,actual in current.items():
   (work/path).parent.mkdir(parents=True,exist_ok=True)
   (work/path).write_bytes(actual)
  subprocess.run(['git','apply','--reverse','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','--reverse','-'],input=patch,cwd=work,check=True,capture_output=True)
  previous={path:(work/path).read_bytes() for path in STDIO_LINE_PATHS}
  for path,actual in previous.items():
   expected=subprocess.check_output(['git','-C',str(ROOT),'show',qualification['baseline']+':'+path])
   assert actual==expected and hashlib.sha256(actual).hexdigest()==qualification['previous_sha256'][path],path
  subprocess.run(['git','apply','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','-'],input=patch,cwd=work,check=True,capture_output=True)
  assert all((work/path).read_bytes()==actual for path,actual in current.items()),'stdio line forward reconstruction changed'
 return previous

# Reverse only the pinned scanner adapter transition before all original OFD
# checks. This source proof grants no supplier, controller or runtime approval.
STDIO_SCAN_QUALIFICATION_SHA256='3c08f7f0ea996532377f7d4930ce2d0e84320f3339bd26eed8f7a4b89aad36d0'
def preceding_stdio_scan_source(current):
 folder=ROOT/'tools/net-tcp-priority/qualified'
 raw=(folder/'stdio-scan-source.json').read_bytes()
 assert hashlib.sha256(raw).hexdigest()==STDIO_SCAN_QUALIFICATION_SHA256,'stdio scan source qualification changed'
 qualification=json.loads(raw)
 path='compat/posix/src/stdio_output.cc'
 assert qualification['baseline']=='d38b5549dc3963f8d491e9205f9b2743bb6d3745'
 assert qualification['native_runtime_approval'] is False
 assert qualification['paths']==[path]
 assert list(qualification['source_sha256'])==list(qualification['previous_sha256'])==[path]
 patch=(folder/'stdio-scan-source.patch').read_bytes()
 assert hashlib.sha256(patch).hexdigest()==qualification['patch_sha256'],'stdio scan transition patch changed'
 assert [line.decode().split(' b/',1)[1] for line in patch.splitlines() if line.startswith(b'diff --git ')]==[path]
 assert hashlib.sha256(current).hexdigest()==qualification['source_sha256'][path],path
 with tempfile.TemporaryDirectory(prefix='gesher-stdio-scan-qualification-') as temporary:
  work=Path(temporary)
  (work/path).parent.mkdir(parents=True)
  (work/path).write_bytes(current)
  subprocess.run(['git','apply','--reverse','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','--reverse','-'],input=patch,cwd=work,check=True,capture_output=True)
  previous=(work/path).read_bytes()
  expected=subprocess.check_output(['git','-C',str(ROOT),'show',qualification['baseline']+':'+path])
  assert previous==expected and hashlib.sha256(previous).hexdigest()==qualification['previous_sha256'][path],('stdio scan reverse endpoint',path)
  subprocess.run(['git','apply','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','-'],input=patch,cwd=work,check=True,capture_output=True)
  assert (work/path).read_bytes()==current,'stdio scan forward reconstruction changed'
 return previous

# Reverse only the exact broker output transition, including its separately
# reviewed zero-length input-copy prerequisite, before all original OFD checks.
# This source proof grants no supplier, controller or native runtime approval.
BINDER_OUTPUT_QUALIFICATION_SHA256='c221504d110bf48da4dab9577a0fc50f9bd0867a553e3bb9042a2eda82cafe64'
def preceding_binder_output_source(current=None):
 folder=ROOT/'tools/net-tcp-priority/qualified'
 raw=(folder/'binder-output-source.json').read_bytes()
 assert hashlib.sha256(raw).hexdigest()==BINDER_OUTPUT_QUALIFICATION_SHA256,'Binder output source qualification changed'
 qualification=json.loads(raw)
 path='compat/binder/binderd.cc'
 assert qualification['baseline']=='5aa6b39027e9c38de2781ff9cda066418d25b1ba'
 assert qualification['native_runtime_approval'] is False
 assert qualification['paths']==[path]
 assert list(qualification['source_sha256'])==list(qualification['previous_sha256'])==[path]
 patch=(folder/'binder-output-source.patch').read_bytes()
 assert hashlib.sha256(patch).hexdigest()==qualification['patch_sha256'],'Binder output transition patch changed'
 assert [line.decode().split(' b/',1)[1] for line in patch.splitlines() if line.startswith(b'diff --git ')]==[path]
 if current is None:current=source_bytes(path)
 assert hashlib.sha256(current).hexdigest()==qualification['source_sha256'][path],path
 with tempfile.TemporaryDirectory(prefix='gesher-binder-output-qualification-') as temporary:
  work=Path(temporary)
  (work/path).parent.mkdir(parents=True)
  (work/path).write_bytes(current)
  subprocess.run(['git','apply','--reverse','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','--reverse','-'],input=patch,cwd=work,check=True,capture_output=True)
  previous=(work/path).read_bytes()
  expected=subprocess.check_output(['git','-C',str(ROOT),'show',qualification['baseline']+':'+path])
  assert previous==expected and hashlib.sha256(previous).hexdigest()==qualification['previous_sha256'][path],path
  subprocess.run(['git','apply','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','-'],input=patch,cwd=work,check=True,capture_output=True)
  assert (work/path).read_bytes()==current,'Binder output forward reconstruction changed'
 return previous


# Main's AppContainer admission changes are outside the original output delta.
# Keep the original receipt/patch and validate its historical published source,
# then apply that SAME immutable patch to the separately pinned current-main
# endpoint. Reverse and forward must reproduce every byte at both endpoints;
# the new main OFD ledger remains authoritative for the other coupled sources.
COMPOSED_BINDER_OUTPUT_BASELINE='98215dd7e798090fb5ab6160490ae78f1793ab3a'
COMPOSED_BINDER_OUTPUT_PRIOR_FEATURE='c61fa022341e38ca2c7e88ce229b0e08ac2170d6'
COMPOSED_BINDER_OUTPUT_SHA256='1adfde0ff9fa29299333bc674d2b002f6b2f19d9da450daeb659ae5b391d6f5c'
COMPOSED_BINDER_OUTPUT_PREVIOUS_SHA256='bf09a9ae3dc590806f27951dc8f9d7df3aa468be958cac1ee47e4467e4fef79c'
COMPOSED_BINDER_OUTPUT_PATCH_SHA256='1864085a254a4aaee67b3c6fa3fe4f8c3a8012596b5c1fac7fb3d953bcce6d36'
def preceding_composed_binder_output_source():
 path='compat/binder/binderd.cc'
 historical=subprocess.check_output(['git','-C',str(ROOT),'show',COMPOSED_BINDER_OUTPUT_PRIOR_FEATURE+':'+path])
 preceding_binder_output_source(historical)
 current=source_bytes(path)
 assert hashlib.sha256(current).hexdigest()==COMPOSED_BINDER_OUTPUT_SHA256,'composed Binder source changed'
 expected=subprocess.check_output(['git','-C',str(ROOT),'show',COMPOSED_BINDER_OUTPUT_BASELINE+':'+path])
 assert hashlib.sha256(expected).hexdigest()==COMPOSED_BINDER_OUTPUT_PREVIOUS_SHA256,'composed Binder baseline changed'
 patch=(ROOT/'tools/net-tcp-priority/qualified/binder-output-source.patch').read_bytes()
 assert hashlib.sha256(patch).hexdigest()==COMPOSED_BINDER_OUTPUT_PATCH_SHA256,'composed Binder original patch changed'
 with tempfile.TemporaryDirectory(prefix='gesher-composed-binder-output-qualification-') as temporary:
  work=Path(temporary)
  (work/path).parent.mkdir(parents=True)
  (work/path).write_bytes(current)
  subprocess.run(['git','apply','--reverse','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','--reverse','-'],input=patch,cwd=work,check=True,capture_output=True)
  previous=(work/path).read_bytes()
  assert previous==expected,'composed Binder reverse endpoint changed'
  subprocess.run(['git','apply','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','-'],input=patch,cwd=work,check=True,capture_output=True)
  assert (work/path).read_bytes()==current,'composed Binder forward endpoint changed'
 return previous


# PR73 unifies Bionic conversion metadata with the existing shared stream
# owner. Keep the original OFD receipt and all of its 71 source digests intact.
# Only this separately pinned four-file transition may be reversed to main's
# exact bytes before the unchanged OFD and supplier checks run. It neither
# qualifies Windows execution nor replaces review of the production delta.
SHARED_STDIO_BASE = '6d7638b789e21cba6270c1dbfabe5091680c4100'
SHARED_STDIO_FEATURE_HEAD = 'de1e43c391275137c7b7b25dc170892684d55b5e'
SHARED_STDIO_TRANSITION_SHA256 = '8e28669c6d0d077f330d00191846c9b73e40afa12bde0da6ad0bbabd6203f013'
SHARED_STDIO_PATHS = (
 'compat/bionic/stdio_bionic.cc',
 'compat/posix/include/gesher/stdio.h',
 'compat/posix/include/stdio.h',
 'compat/posix/src/stdio_output.cc',
)

def preceding_shared_stdio_sources(qualification,current_sources):
 folder=ROOT/'tools/net-tcp-priority/qualified'
 raw=(folder/'shared-stdio-source.json').read_bytes()
 assert hashlib.sha256(raw).hexdigest()==SHARED_STDIO_TRANSITION_SHA256,'shared-stdio source transition changed'
 transition=json.loads(raw)
 assert set(transition)=={'baseline','feature_head','baseline_policy_sha256','paths',
                         'before_sha256','after_sha256','patch_sha256'},'shared-stdio transition schema changed'
 assert transition['baseline']==SHARED_STDIO_BASE,'shared-stdio baseline changed'
 assert transition['feature_head']==SHARED_STDIO_FEATURE_HEAD,'shared-stdio feature checkpoint changed'
 paths=list(SHARED_STDIO_PATHS)
 assert transition['paths']==paths,'shared-stdio transition paths changed'
 assert sorted(transition['before_sha256'])==sorted(transition['after_sha256'])==paths,'shared-stdio endpoint paths changed'
 baseline_policy=subprocess.check_output(['git','-C',str(ROOT),'show',SHARED_STDIO_BASE+':tools/net-tcp-priority/test-selected-policy.py'])
 assert hashlib.sha256(baseline_policy).hexdigest()==transition['baseline_policy_sha256'],'shared-stdio baseline policy changed'
 patch=(folder/'shared-stdio-source.patch').read_bytes()
 assert hashlib.sha256(patch).hexdigest()==transition['patch_sha256'],'shared-stdio transition patch changed'
 assert [line for line in patch.splitlines() if line.startswith(b'diff --git ')]==[
     ('diff --git a/'+path+' b/'+path).encode() for path in paths],'shared-stdio patch paths changed'
 assert sorted(current_sources)==paths,'shared-stdio input paths changed'
 current={};baseline={}
 for path in paths:
  current[path]=current_sources[path]
  assert hashlib.sha256(current[path]).hexdigest()==transition['after_sha256'][path],path
  baseline[path]=subprocess.check_output(['git','-C',str(ROOT),'show',SHARED_STDIO_BASE+':'+path])
  assert hashlib.sha256(baseline[path]).hexdigest()==transition['before_sha256'][path],path
  assert transition['before_sha256'][path]==qualification['source_sha256'][path],path
  assert current[path]!=baseline[path],('empty shared-stdio transition',path)
 with tempfile.TemporaryDirectory(prefix='gesher-shared-stdio-qualification-') as temporary:
  work=Path(temporary)
  for path in paths:
   (work/path).parent.mkdir(parents=True,exist_ok=True)
   (work/path).write_bytes(current[path])
  subprocess.run(['git','apply','--reverse','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','--reverse','-'],input=patch,cwd=work,check=True,capture_output=True)
  for path in paths:
   assert (work/path).read_bytes()==baseline[path],('shared-stdio reverse endpoint',path)
  subprocess.run(['git','apply','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','-'],input=patch,cwd=work,check=True,capture_output=True)
  for path in paths:
   assert (work/path).read_bytes()==current[path],('shared-stdio forward endpoint',path)
 return baseline



# Compose this leaf with PR73 through a separately pinned current-main delta.
# The original leaf manifest/patch is still checked against its immutable
# published ancestor; neither that receipt nor PR73/OFD approval is broadened.
# Current bytes first reconstruct exact main, then the unchanged PR73 proof
# reconstructs the original OFD sources. Both historical routes must agree.
COMPOSED_STDIO_BASELINE='93c32f6f02521790eaf8936f2ff1fa1a650653f2'
COMPOSED_STDIO_PRIOR_FEATURE='4328a34d04e63f6f3881b34c7dca09ef1fa8ec0b'
COMPOSED_STDIO_PATHS=['compat/bionic/stdio_bionic.cc', 'compat/posix/include/gesher/stdio.h', 'compat/posix/src/misc.cc', 'compat/posix/src/stdio_output.cc', 'compat/posix/src/stdio_stream_buffer.h']
COMPOSED_STDIO_SHA256={'compat/bionic/stdio_bionic.cc': '5bb5e959e3a32cbc2ce0ab594724b7207b6fd921c6310e8c28766faf34bad13a', 'compat/posix/include/gesher/stdio.h': '721085722d4253cfdb4c54bce03c79de5815417b05905316589a22a7d076fdc2', 'compat/posix/src/misc.cc': '5b65a38b98964f89a5f9224c4db5ed4655d5a0e22fce5b0c3cd68138f54ffdfa', 'compat/posix/src/stdio_output.cc': '4a82b1d38908aee96ab6e058ac8a4131705f37045e76781a8ef47de328ffb4e2', 'compat/posix/src/stdio_stream_buffer.h': '8f508a1fe0a389cfdb83d54f90690cedf30fbe1112e31526bf5fb5264deeca8d'}
COMPOSED_STDIO_PREVIOUS_SHA256={'compat/bionic/stdio_bionic.cc': '2ff4ba736e9943b07a555e532682ae2e6ddcaffd115e15f3b1be201c4660b15e', 'compat/posix/include/gesher/stdio.h': '20e0b97b5333daae70d28bb90190e9e4c4f12921561596bdc94cfee38ee47cd7', 'compat/posix/src/misc.cc': '982ff45060b56d1f43cc1580909f9b17ac66889eddf3772f1af52ec763e3648b', 'compat/posix/src/stdio_output.cc': 'b777210b565d8eee802539c2e47c52138159fabe16ca4fdd9fd0c2679118d04f', 'compat/posix/src/stdio_stream_buffer.h': 'f1a990222b0cf289d45c3ee747623368394647d19a221ed1f85ec706b04ce62d'}
COMPOSED_STDIO_PATCH_SHA256='f2c5d659b406965aaaf65c0f69e03f62a5d09deb140f6db1514cd760164cf9af'
def preceding_composed_stdio_sources(current_sources=None):
 current=({path:source_bytes(path) for path in COMPOSED_STDIO_PATHS}
          if current_sources is None else dict(current_sources))
 assert list(current)==COMPOSED_STDIO_PATHS,'composed stdio input paths changed'
 assert list(COMPOSED_STDIO_SHA256)==list(COMPOSED_STDIO_PREVIOUS_SHA256)==COMPOSED_STDIO_PATHS,'composed stdio endpoint paths changed'
 for path,actual in current.items():
  assert hashlib.sha256(actual).hexdigest()==COMPOSED_STDIO_SHA256[path],path
 patch=(ROOT/'tools/net-tcp-priority/qualified/stdio-line-shared-source.patch').read_bytes()
 assert hashlib.sha256(patch).hexdigest()==COMPOSED_STDIO_PATCH_SHA256,'composed stdio transition changed'
 assert [line.decode().split(' b/',1)[1] for line in patch.splitlines() if line.startswith(b'diff --git ')]==COMPOSED_STDIO_PATHS,'composed stdio patch paths changed'
 with tempfile.TemporaryDirectory(prefix='gesher-composed-stdio-qualification-') as temporary:
  work=Path(temporary)
  for path,actual in current.items():
   (work/path).parent.mkdir(parents=True,exist_ok=True)
   (work/path).write_bytes(actual)
  subprocess.run(['git','apply','--reverse','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','--reverse','-'],input=patch,cwd=work,check=True,capture_output=True)
  previous={path:(work/path).read_bytes() for path in COMPOSED_STDIO_PATHS}
  for path,actual in previous.items():
   expected=subprocess.check_output(['git','-C',str(ROOT),'show',COMPOSED_STDIO_BASELINE+':'+path])
   assert actual==expected and hashlib.sha256(actual).hexdigest()==COMPOSED_STDIO_PREVIOUS_SHA256[path],('composed stdio reverse endpoint',path)
  subprocess.run(['git','apply','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','-'],input=patch,cwd=work,check=True,capture_output=True)
  assert all((work/path).read_bytes()==actual for path,actual in current.items()),'composed stdio forward endpoint'
 return previous

# Compose the scanner with the reviewed line-input integration checkpoint.
# The original scanner manifest/patch remains checked against its immutable
# published ancestor, retaining its source proof and runtime approval state.
# Current bytes reconstruct the exact line-input checkpoint; line/shared-stdio
# normalization then restores every original OFD source endpoint below.
COMPOSED_SCAN_BASELINE='dec85ab146a0b95994efa9abd65910693d0019fb'
COMPOSED_SCAN_PRIOR_FEATURE='d38246cb583b669167909902529cb00f4f63e5eb'
COMPOSED_SCAN_PATHS=['compat/posix/src/stdio_output.cc']
COMPOSED_SCAN_SHA256={'compat/posix/src/stdio_output.cc': 'b19de754ba6bf99c122c2ce66418777111ffa3a4e19062a21a3da2145c7d2979'}
COMPOSED_SCAN_PREVIOUS_SHA256={'compat/posix/src/stdio_output.cc': '4a82b1d38908aee96ab6e058ac8a4131705f37045e76781a8ef47de328ffb4e2'}
COMPOSED_SCAN_PATCH_SHA256='ac3844172066ad228ec93f5f33c5874ecbc51ca0de9d1486b807eca46d323d00'
def preceding_composed_scan_sources(current_sources=None):
 current=({path:source_bytes(path) for path in COMPOSED_SCAN_PATHS}
          if current_sources is None else dict(current_sources))
 assert list(current)==COMPOSED_SCAN_PATHS,'composed scan input paths changed'
 assert list(COMPOSED_SCAN_SHA256)==list(COMPOSED_SCAN_PREVIOUS_SHA256)==COMPOSED_SCAN_PATHS,'composed scan endpoint paths changed'
 for path,actual in current.items():
  assert hashlib.sha256(actual).hexdigest()==COMPOSED_SCAN_SHA256[path],path
 patch=(ROOT/'tools/net-tcp-priority/qualified/stdio-scan-shared-source.patch').read_bytes()
 assert hashlib.sha256(patch).hexdigest()==COMPOSED_SCAN_PATCH_SHA256,'composed scan transition changed'
 assert [line.decode().split(' b/',1)[1] for line in patch.splitlines() if line.startswith(b'diff --git ')]==COMPOSED_SCAN_PATHS,'composed scan patch paths changed'
 with tempfile.TemporaryDirectory(prefix='gesher-composed-stdio-qualification-') as temporary:
  work=Path(temporary)
  for path,actual in current.items():
   (work/path).parent.mkdir(parents=True,exist_ok=True)
   (work/path).write_bytes(actual)
  subprocess.run(['git','apply','--reverse','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','--reverse','-'],input=patch,cwd=work,check=True,capture_output=True)
  previous={path:(work/path).read_bytes() for path in COMPOSED_SCAN_PATHS}
  for path,actual in previous.items():
   expected=subprocess.check_output(['git','-C',str(ROOT),'show',COMPOSED_SCAN_BASELINE+':'+path])
   assert actual==expected and hashlib.sha256(actual).hexdigest()==COMPOSED_SCAN_PREVIOUS_SHA256[path],('composed scan reverse endpoint',path)
  subprocess.run(['git','apply','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','-'],input=patch,cwd=work,check=True,capture_output=True)
  assert all((work/path).read_bytes()==actual for path,actual in current.items()),'composed scan forward endpoint'
 return previous

# Normalize the scanner before line input; shared-stdio then receives its
# unchanged complete inputs. Every stage is independently reversible and pinned.
def current_stdio_line_inputs():
 scan=preceding_composed_scan_sources()
 assert SNPRINTF_BOUNDS_SOURCE not in scan,'formatter/scanner source qualifications overlap'
 current={path:scan[path] if path in scan else source_bytes(path) for path in COMPOSED_STDIO_PATHS}
 current[SNPRINTF_BOUNDS_SOURCE]=preceding_snprintf_bounds_source()
 return current

def preceding_stdio_feature_sources():
 return preceding_composed_stdio_sources(current_stdio_line_inputs())

# The guest snprintf prefix accumulator changes only this formatter source.
# Reverse its exact transition to the reviewed line-input integration checkpoint.
# The line-input and original shared-stdio transitions then restore every OFD
# digest. This grants no supplier, controller or native runtime approval.
SNPRINTF_BOUNDS_SOURCE='compat/bionic/stdio_bionic.cc'
SNPRINTF_BOUNDS_BASELINE='dec85ab146a0b95994efa9abd65910693d0019fb'
SNPRINTF_BOUNDS_SHA256='96a90eb52ad6e4b91e1ee0e16c526894e5426a16f3a65e61e11e001a1caed75f'
SNPRINTF_BOUNDS_PREVIOUS_SHA256='5bb5e959e3a32cbc2ce0ab594724b7207b6fd921c6310e8c28766faf34bad13a'
SNPRINTF_BOUNDS_PATCH_SHA256='416b44106f476ea5c4dcd519bb8b0c100cb3d614e0afdcef0be334cfd4ec7208'
def preceding_snprintf_bounds_source():
 path=SNPRINTF_BOUNDS_SOURCE
 current=source_bytes(path)
 assert hashlib.sha256(current).hexdigest()==SNPRINTF_BOUNDS_SHA256,path
 patch=(ROOT/'tools/net-tcp-priority/qualified/snprintf-bounds-source.patch').read_bytes()
 assert hashlib.sha256(patch).hexdigest()==SNPRINTF_BOUNDS_PATCH_SHA256,'snprintf bounds transition changed'
 assert [line.decode().split(' b/',1)[1] for line in patch.splitlines() if line.startswith(b'diff --git ')]==[path]
 with tempfile.TemporaryDirectory(prefix='gesher-snprintf-qualification-') as temporary:
  work=Path(temporary)
  (work/path).parent.mkdir(parents=True)
  (work/path).write_bytes(current)
  subprocess.run(['git','apply','--reverse','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','--reverse','-'],input=patch,cwd=work,check=True,capture_output=True)
  previous=(work/path).read_bytes()
  expected=subprocess.check_output(['git','-C',str(ROOT),'show',SNPRINTF_BOUNDS_BASELINE+':'+path])
  assert previous==expected and hashlib.sha256(previous).hexdigest()==SNPRINTF_BOUNDS_PREVIOUS_SHA256,('snprintf bounds reverse endpoint',path)
  subprocess.run(['git','apply','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','-'],input=patch,cwd=work,check=True,capture_output=True)
  assert (work/path).read_bytes()==current,'snprintf bounds forward reconstruction changed'
 return previous
# NATIVE-13 adds a revision snapshot and allocation-free area lookup to the
# property file already qualified with #118's shared environment owner. Reverse
# only that exact transition to main 1a3a5c244d643c7c93b621326857c6b8c858d5bb;
# the original OFD receipt and every one of its hashes remain unchanged below.
# This source qualification grants no supplier, controller or runtime approval.
PROPERTY_REVISION_SHA256 = '2a4fd531e6609b7705710c212d7772e1e94c41d3618323f5641852fb62fe4c24'
PROPERTY_REVISION_HEADER_SHA256 = '9832b7d1282efb24bf0cf621b3dc8cb1c1279e0988b7895add146e3193364ac3'
PROPERTY_REVISION_PATCH_SHA256 = '5bb1443e1964494445e1818a9d6116979e095b23856fcf7a96f0850f865eab27'
# #421 makes the property area's build.prop loader keep ro.opengles.version only
# as a version Gesher serves (gesher/gles_version_property.h): one include and
# one filter line in Initial(). Reverse only that exact transition to the bytes
# PROPERTY_REVISION_SHA256 pins, then the NATIVE-13 transition below as before.
# This source qualification grants no supplier, controller or runtime approval.
GLES_PROPERTY_SHA256 = '4d7926dd316851b91bd45620a967da119b54e2408c44e351303ab937866f440c'
GLES_PROPERTY_PATCH = 'tools/net-tcp-priority/qualified/gles-property-source.patch'
GLES_PROPERTY_PATCH_SHA256 = '72a6c1c9ba827072ba13c9aac32774e4dcda74260d54f8853e25ae7971be06f6'
def preceding_gles_property_source():
 path='compat/posix/src/system_properties.cc'
 source=source_bytes(path)
 assert hashlib.sha256(source).hexdigest()==GLES_PROPERTY_SHA256,path
 patch=(ROOT/GLES_PROPERTY_PATCH).read_bytes()
 assert hashlib.sha256(patch).hexdigest()==GLES_PROPERTY_PATCH_SHA256,'gles property transition changed'
 assert [line.decode().split(' b/',1)[1] for line in patch.splitlines() if line.startswith(b'diff --git ')]==[path]
 with tempfile.TemporaryDirectory(prefix='gesher-gles-property-qualification-') as temporary:
  work=Path(temporary)
  (work/path).parent.mkdir(parents=True)
  (work/path).write_bytes(source)
  subprocess.run(['git','apply','--reverse','--unidiff-zero','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','--reverse','--unidiff-zero','-'],input=patch,cwd=work,check=True,capture_output=True)
  previous=(work/path).read_bytes()
  # The transition applied forward to the reversed bytes reproduces every current byte.
  subprocess.run(['git','apply','--unidiff-zero','-'],input=patch,cwd=work,check=True,capture_output=True)
  assert (work/path).read_bytes()==source,'gles property transition does not reproduce: '+path
 return previous
def preceding_logging_property_source():
 path='compat/posix/src/system_properties.cc'
 source=preceding_gles_property_source()
 assert hashlib.sha256(source).hexdigest()==PROPERTY_REVISION_SHA256,path
 header='compat/posix/include/gesher/system_properties.h'
 assert hashlib.sha256((ROOT/header).read_bytes()).hexdigest()==PROPERTY_REVISION_HEADER_SHA256,header
 patch=(ROOT/'tools/net-tcp-priority/qualified/native13-property-source.patch').read_bytes()
 assert hashlib.sha256(patch).hexdigest()==PROPERTY_REVISION_PATCH_SHA256,'property revision transition changed'
 assert [line.decode().split(' b/',1)[1] for line in patch.splitlines() if line.startswith(b'diff --git ')]==[path]
 with tempfile.TemporaryDirectory(prefix='gesher-property-qualification-') as temporary:
  work=Path(temporary)
  (work/path).parent.mkdir(parents=True)
  (work/path).write_bytes(source)
  subprocess.run(['git','apply','--reverse','--unidiff-zero','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','--reverse','--unidiff-zero','-'],input=patch,cwd=work,check=True,capture_output=True)
  return (work/path).read_bytes()
# Releasing a memfd's writable-mapping claim (a LockFileEx lease that lives as
# long as the writable shared mapping) changes three sources the OFD receipt
# pins. Reverse only that exact transition to main's bytes at its baseline; the
# original OFD receipt and every one of its hashes remain unchanged below.
# This source qualification grants no supplier, controller or runtime approval.
MEMFD_LEASE_QUALIFICATION='tools/net-tcp-priority/qualified/memfd-lease-source.json'
MEMFD_LEASE_PATCH='tools/net-tcp-priority/qualified/memfd-lease-source.patch'
MEMFD_LEASE_QUALIFICATION_SHA256 = '6cf8d4bbad04834885426b63c468f0f7f4b1b64784190ed8cab523bbf082ae8c'
MEMFD_LEASE_BASELINE='e074b67b2f83ce9128c11713171329e9fbbf6739'
MEMFD_LEASE_PATHS=['compat/posix/src/internal.h','compat/posix/src/memfd_seals.cc','compat/posix/src/mman.cc']
def preceding_memfd_lease_sources():
 raw=(ROOT/MEMFD_LEASE_QUALIFICATION).read_bytes()
 assert hashlib.sha256(raw).hexdigest()==MEMFD_LEASE_QUALIFICATION_SHA256,'memfd lease source qualification changed'
 qualification=json.loads(raw)
 assert qualification['baseline']==MEMFD_LEASE_BASELINE and qualification['native_runtime_approval'] is False
 assert qualification['paths']==MEMFD_LEASE_PATHS
 assert sorted(qualification['previous_sha256'])==sorted(qualification['source_sha256'])==sorted(MEMFD_LEASE_PATHS)
 patch=(ROOT/MEMFD_LEASE_PATCH).read_bytes()
 assert hashlib.sha256(patch).hexdigest()==qualification['patch_sha256'],'memfd lease transition patch changed'
 assert [line.decode().split(' b/',1)[1] for line in patch.splitlines() if line.startswith(b'diff --git ')]==MEMFD_LEASE_PATHS
 # Reading a source reverses the private-maps additions (ADR 0098) first:
 # below, exactly the reviewed lease transition.
 current={path:source_bytes(path) for path in MEMFD_LEASE_PATHS}
 for path in MEMFD_LEASE_PATHS:
  assert hashlib.sha256(current[path]).hexdigest()==qualification['source_sha256'][path],path
 with tempfile.TemporaryDirectory(prefix='gesher-memfd-lease-qualification-') as temporary:
  work=Path(temporary)
  for path in MEMFD_LEASE_PATHS:
   (work/path).parent.mkdir(parents=True,exist_ok=True)
   (work/path).write_bytes(current[path])
  subprocess.run(['git','apply','--reverse','--unidiff-zero','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','--reverse','--unidiff-zero','-'],input=patch,cwd=work,check=True,capture_output=True)
  previous={path:(work/path).read_bytes() for path in MEMFD_LEASE_PATHS}
  # The reversed bytes are exactly the baseline's, and the transition applied
  # forward to them reproduces every current byte.
  for path in MEMFD_LEASE_PATHS:
   assert hashlib.sha256(previous[path]).hexdigest()==qualification['previous_sha256'][path],'memfd lease reverse transition is not the baseline: '+path
   assert previous[path]==subprocess.check_output(['git','-C',str(ROOT),'show',MEMFD_LEASE_BASELINE+':'+path]),'memfd lease reverse transition is not the baseline: '+path
  subprocess.run(['git','apply','--unidiff-zero','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','--unidiff-zero','-'],input=patch,cwd=work,check=True,capture_output=True)
  for path in MEMFD_LEASE_PATHS:assert (work/path).read_bytes()==current[path],'memfd lease transition does not reproduce: '+path
 return previous
# Bionic's independently reviewed memmem search changes only this include and
# complete wrapper. Restore those exact bytes before applying the UNCHANGED
# OFD qualification digest. Pin the new pure-search helper separately: no other
# shim byte, supplier, fixture, deadline or runtime gate is exempted.
MEMMEM_HEADER='compat/bionic/memmem_search.h'
MEMMEM_HEADER_SHA256='ae673530674a38f0fc9a0752ef138c8f9d22a2ba08cdf29a0032f6a622f3cdf0'
MEMMEM_REPLACEMENTS=(
 (b'#include "extra_bionic.h"\n\n#include <gesher/bionic_shim.h>\n',
  b'#include "extra_bionic.h"\n#include "memmem_search.h"\n\n#include <gesher/bionic_shim.h>\n'),
 (b'''void* BIONIC_SYSV Memmem(const void* h, size_t hn, const void* n, size_t nn) {
  if (nn == 0) return const_cast<void*>(h);
  auto hp = static_cast<const uint8_t*>(h);
  for (size_t i = 0; i + nn <= hn; ++i) {
    if (std::memcmp(hp + i, n, nn) == 0) return const_cast<uint8_t*>(hp + i);
  }
  return nullptr;
}
''',
  b'''void* BIONIC_SYSV Memmem(const void* h, size_t hn, const void* n, size_t nn) {
  if (nn == 0) return const_cast<void*>(h);
  return const_cast<void*>(search::FindBytes(h, hn, n, nn));
}
'''),
)
def preceding_memmem_source(actual):
 assert hashlib.sha256((ROOT/MEMMEM_HEADER).read_bytes()).hexdigest()==MEMMEM_HEADER_SHA256,MEMMEM_HEADER
 for before,after in MEMMEM_REPLACEMENTS:
  assert actual.count(after)==1 and before not in actual,'exact reviewed memmem substitution changed'
  actual=actual.replace(after,before,1)
 return actual
# Valid pipes can now fail a control operation explicitly. These two exact
# non-socket dispatch substitutions are the only PollFdsImpl changes allowed;
# normalize them before comparing every byte of the original native poll core.
PIPE_POLL_ERROR_REPLACEMENTS = (
 (b'''    } else if (!PollFile(p)) {
      waiting_files = true;
''', b'''    } else {
      int result = PollFile(p);
      if (result < 0) return -1;
      if (!result) waiting_files = true;
'''),
 (b'''        if (!PollFile(p)) waiting_files = true;
''', b'''        int result = PollFile(p);
        if (result < 0) return -1;
        if (!result) waiting_files = true;
'''),
)
# Storage policy adds file-path checks and launch initialization to files also
# covered by the OFD receipt. Reverse this separately pinned transition to the
# exact main checkpoint before running EVERY original receipt and TCP check.
# The helper pins bind the new references to their reviewed source bytes only:
# neither this transition nor a passing source check qualifies native execution.
# Issue #56's media P0 work (PR #637: NDK camera manager and devices) changes
# the platform-library probe that the receipts below pin: libcamera2ndk is
# offered by dlopen only once its capture sessions exist. Its exact delta from
# the main checkpoint is one pinned patch: reverse it first, so that every
# older receipt and TCP check still runs on the bytes it reviewed. A current
# file must be the checkpoint's file with exactly that patch applied; nothing
# else is admitted. This is source identity only and qualifies no native or
# Windows execution.
MEDIA_P0_PATCH='tools/net-tcp-priority/qualified/media-p0-source.patch'
MEDIA_P0_RECEIPT='tools/net-tcp-priority/qualified/media-p0-source.json'
MEDIA_P0_RECEIPT_SHA256='b94af94e0ecbedda20c33ed4ad86b2c5f5beb3d987c0f2e387939d7f3d736c50'
MEDIA_P0_PATHS=[
 'compat/bionic/extra_bionic.cc',
]
MEDIA_P0_CACHE={}
def media_p0_sections(patch):
 sections={};path=None
 for line in patch.splitlines(keepends=True):
  if line.startswith(b'diff --git '):
   path=line.decode().rstrip('\n').split(' b/',1)[1]
   assert path not in sections,('media P0 patch repeats a path',path)
   sections[path]=b''
  assert path is not None,'media P0 patch has bytes before its first file'
  sections[path]+=line
 return sections
def preceding_media_p0_sources():
 raw=(ROOT/MEDIA_P0_RECEIPT).read_bytes()
 patch=(ROOT/MEDIA_P0_PATCH).read_bytes()
 current={path:(ROOT/path).read_bytes() for path in MEDIA_P0_PATHS}
 key=hashlib.sha256(b'\0'.join([MEDIA_P0_RECEIPT_SHA256.encode(),hashlib.sha256(raw).digest(),hashlib.sha256(patch).digest()]+
                               [hashlib.sha256(current[path]).digest() for path in MEDIA_P0_PATHS])).hexdigest()
 if key in MEDIA_P0_CACHE:return dict(MEDIA_P0_CACHE[key])
 assert hashlib.sha256(raw).hexdigest()==MEDIA_P0_RECEIPT_SHA256,'media P0 source receipt changed'
 receipt=json.loads(raw)
 assert set(receipt)=={'baseline','before_sha256','after_sha256','patch_sha256','media_runtime_approval'},'media P0 receipt schema changed'
 assert receipt['media_runtime_approval'] is False,'media P0 receipt claims runtime approval'
 assert hashlib.sha256(patch).hexdigest()==receipt['patch_sha256'],'media P0 reviewed patch changed'
 assert sorted(receipt['before_sha256'])==sorted(receipt['after_sha256'])==MEDIA_P0_PATHS,'media P0 receipt paths changed'
 sections=media_p0_sections(patch)
 assert list(sections)==MEDIA_P0_PATHS,'media P0 patch paths changed'
 baseline={path:subprocess.check_output(['git','-C',str(ROOT),'show',receipt['baseline']+':'+path]) for path in MEDIA_P0_PATHS}
 with tempfile.TemporaryDirectory(prefix='gesher-media-p0-qualification-') as temporary:
  work=Path(temporary)
  for path,source in current.items():
   (work/path).parent.mkdir(parents=True,exist_ok=True)
   (work/path).write_bytes(source)
  # Name each file whose bytes are not the reviewed patch's result.
  refused=[path for path in MEDIA_P0_PATHS if subprocess.run(['git','apply','--reverse','--check','-'],input=sections[path],cwd=work,capture_output=True).returncode]
  # The first detail is the path, as the other receipts report a refused source.
  assert not refused,(refused[0],'media P0 reverse patch does not apply',refused)
  subprocess.run(['git','apply','--reverse','-'],input=patch,cwd=work,check=True,capture_output=True)
  for path in MEDIA_P0_PATHS:
   assert (work/path).read_bytes()==baseline[path],(path,'media P0 reverse endpoint')
  subprocess.run(['git','apply','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','-'],input=patch,cwd=work,check=True,capture_output=True)
  for path in MEDIA_P0_PATHS:
   assert (work/path).read_bytes()==current[path],(path,'media P0 forward endpoint')
 for path in MEDIA_P0_PATHS:
  assert current[path]!=baseline[path],(path,'empty media P0 transition')
  assert hashlib.sha256(baseline[path]).hexdigest()==receipt['before_sha256'][path],(path,'media P0 predecessor digest')
  assert hashlib.sha256(current[path]).hexdigest()==receipt['after_sha256'][path],(path,'media P0 reviewed digest')
 MEDIA_P0_CACHE[key]=dict(baseline)
 return baseline
# Every receipt below reads a selected source through this: the file's bytes,
# or its checkpoint bytes when the media P0 transition above changed it.
def source_bytes(path):
 if path in MEDIA_P0_PATHS:return preceding_media_p0_sources()[path]
 return (ROOT/path).read_bytes()

# Route netlink extends the socket path covered by the existing receipts.
# Reverse its exact delta before running those checks on their original inputs.
NETLINK_PATCH='tools/net-tcp-priority/qualified/netlink-source.patch'
NETLINK_RECEIPT='tools/net-tcp-priority/qualified/netlink-source.json'
NETLINK_RECEIPT_SHA256='585c1908cd44fb873cf65f24f70c8b78f68ae15e170aae3134e7e4ae5b152ed1'
# Blocking record locks (roadmap N36) route F_SETLKW/F_OFD_SETLKW in system.cc's
# fcntl and the bionic fcntl adapter. Each file's exact delta is reversed when,
# and only when, the file is byte-identical to its qualified endpoint; any other
# bytes reach the earlier transitions unchanged and fail there. Source identity
# only: tests/native/record_lock_wait_test.c runs the behaviour.
RECORD_WAIT_RECEIPT='tools/net-tcp-priority/qualified/record-wait-source.json'
RECORD_WAIT_RECEIPT_SHA256='92b2cb4f198af96fcd1c4a3a79f811a0e977e2c133047a3fe87295072d01327a'

def preceding_record_wait_source(path,current):
 raw=(ROOT/RECORD_WAIT_RECEIPT).read_bytes()
 assert hashlib.sha256(raw).hexdigest()==RECORD_WAIT_RECEIPT_SHA256,RECORD_WAIT_RECEIPT
 receipt=json.loads(raw)
 assert sorted(receipt)==['baseline','files'] and sorted(receipt['files'])==['compat/bionic/posix_bionic.cc','compat/posix/src/system.cc'],RECORD_WAIT_RECEIPT
 entry=receipt.get('files',{}).get(path)
 if entry is None or hashlib.sha256(current).hexdigest()!=entry['after_sha256']:return current
 patch=(ROOT/'tools/net-tcp-priority/qualified'/entry['patch']).read_bytes()
 assert hashlib.sha256(patch).hexdigest()==entry['patch_sha256'],entry['patch']
 assert [line.decode().split(' b/',1)[1] for line in patch.splitlines() if line.startswith(b'diff --git ')]==[path],entry['patch']
 with tempfile.TemporaryDirectory(prefix='gesher-record-wait-qualification-') as temporary:
  work=Path(temporary)
  (work/path).parent.mkdir(parents=True,exist_ok=True)
  (work/path).write_bytes(current)
  subprocess.run(['git','apply','--reverse','--unidiff-zero','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','--reverse','--unidiff-zero','-'],input=patch,cwd=work,check=True,capture_output=True)
  before=(work/path).read_bytes()
  assert hashlib.sha256(before).hexdigest()==entry['before_sha256'],path
  assert before==subprocess.check_output(['git','-C',str(ROOT),'show',receipt['baseline']+':'+path]),path
  subprocess.run(['git','apply','--unidiff-zero','-'],input=patch,cwd=work,check=True,capture_output=True)
  assert (work/path).read_bytes()==current,path
 return before

def preceding_netlink_sources():
 raw=(ROOT/NETLINK_RECEIPT).read_bytes()
 assert hashlib.sha256(raw).hexdigest()==NETLINK_RECEIPT_SHA256,NETLINK_RECEIPT
 receipt=json.loads(raw)
 patch=(ROOT/NETLINK_PATCH).read_bytes()
 assert hashlib.sha256(patch).hexdigest()==receipt['patch_sha256'],NETLINK_PATCH
 paths=sorted(receipt['after_sha256'])
 assert paths==sorted(receipt['before_sha256'])
 assert [line.decode().split(' b/',1)[1] for line in patch.splitlines() if line.startswith(b'diff --git ')]==paths
 current={path:preceding_record_wait_source(path,source_bytes(path)) for path in paths}
 with tempfile.TemporaryDirectory(prefix='gesher-netlink-qualification-') as temporary:
  work=Path(temporary)
  for path,source in current.items():
   assert hashlib.sha256(source).hexdigest()==receipt['after_sha256'][path],path
   (work/path).parent.mkdir(parents=True,exist_ok=True)
   (work/path).write_bytes(source)
  subprocess.run(['git','apply','--reverse','--unidiff-zero','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','--reverse','--unidiff-zero','-'],input=patch,cwd=work,check=True,capture_output=True)
  before={path:(work/path).read_bytes() for path in paths}
  for path,source in before.items():
   assert hashlib.sha256(source).hexdigest()==receipt['before_sha256'][path],path
   assert source==subprocess.check_output(['git','-C',str(ROOT),'show',receipt['baseline']+':'+path]),path
  subprocess.run(['git','apply','--unidiff-zero','-'],input=patch,cwd=work,check=True,capture_output=True)
  for path,source in current.items():
   assert (work/path).read_bytes()==source,path
 return before

STORAGE_POLICY_QUALIFICATION='tools/net-tcp-priority/qualified/storage-policy-source.json'
STORAGE_POLICY_PATCH='tools/net-tcp-priority/qualified/storage-policy-source.patch'
STORAGE_POLICY_QUALIFICATION_SHA256='36b9c4e1dcf9b8b5b49d8b19001aea49a4ab6cf8e5bfbb37af22d399d03d3664'
STORAGE_POLICY_BASELINE='43e210f4eb7505b8e118044e28d4870433bbb23f'
STORAGE_POLICY_PATHS=[
 'compat/art/dalvikvm_main.cc',
 'compat/elf/exec/exec_spawn.cc',
 'compat/elf/exec/gesher_exec.cc',
 'compat/posix/posix.cmake',
 'compat/posix/src/fsops.cc',
 'compat/posix/src/socket.cc',
 'compat/posix/src/system.cc',
 'compat/posix/src/unistd.cc',
 'tests/art-temp/entry_test.cc',
 'tests/native/ofd_transfer_host_test.cc.in',
 'tools/test_temp_directory.py',
]
STORAGE_POLICY_HELPERS=[
 'compat/posix/include/gesher/storage_policy.h',
 'compat/posix/src/storage_policy.cc',
 'compat/posix/src/storage_policy.h',
]
def preceding_storage_policy_sources(before_netlink):
 raw=(ROOT/STORAGE_POLICY_QUALIFICATION).read_bytes()
 assert hashlib.sha256(raw).hexdigest()==STORAGE_POLICY_QUALIFICATION_SHA256,'storage policy source qualification changed'
 qualification=json.loads(raw)
 assert set(qualification)=={'baseline','baseline_policy_sha256','paths','previous_sha256',
                             'source_sha256','helper_sha256','patch_sha256','native_runtime_approval'},'storage policy transition schema changed'
 assert qualification['baseline']==STORAGE_POLICY_BASELINE and qualification['native_runtime_approval'] is False
 assert qualification['paths']==STORAGE_POLICY_PATHS
 assert sorted(qualification['previous_sha256'])==sorted(qualification['source_sha256'])==STORAGE_POLICY_PATHS
 assert sorted(qualification['helper_sha256'])==STORAGE_POLICY_HELPERS
 baseline_policy=subprocess.check_output(['git','-C',str(ROOT),'show',STORAGE_POLICY_BASELINE+':tools/net-tcp-priority/test-selected-policy.py'])
 assert hashlib.sha256(baseline_policy).hexdigest()==qualification['baseline_policy_sha256'],'storage policy baseline policy changed'
 for path in STORAGE_POLICY_HELPERS:
  assert hashlib.sha256(source_bytes(path)).hexdigest()==qualification['helper_sha256'][path],path
 patch=(ROOT/STORAGE_POLICY_PATCH).read_bytes()
 assert hashlib.sha256(patch).hexdigest()==qualification['patch_sha256'],'storage policy transition patch changed'
 assert [line.decode().split(' b/',1)[1] for line in patch.splitlines() if line.startswith(b'diff --git ')]==STORAGE_POLICY_PATHS
 current={path:before_netlink[path] if path in before_netlink else source_bytes(path)
          for path in STORAGE_POLICY_PATHS}
 baseline={path:subprocess.check_output(['git','-C',str(ROOT),'show',STORAGE_POLICY_BASELINE+':'+path]) for path in STORAGE_POLICY_PATHS}
 for path in STORAGE_POLICY_PATHS:
  assert hashlib.sha256(current[path]).hexdigest()==qualification['source_sha256'][path],path
  assert hashlib.sha256(baseline[path]).hexdigest()==qualification['previous_sha256'][path],path
  assert current[path]!=baseline[path],('empty storage policy transition',path)
 with tempfile.TemporaryDirectory(prefix='gesher-storage-policy-qualification-') as temporary:
  work=Path(temporary)
  for path in STORAGE_POLICY_PATHS:
   (work/path).parent.mkdir(parents=True,exist_ok=True)
   (work/path).write_bytes(current[path])
  subprocess.run(['git','apply','--reverse','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','--reverse','-'],input=patch,cwd=work,check=True,capture_output=True)
  for path in STORAGE_POLICY_PATHS:
   assert (work/path).read_bytes()==baseline[path],('storage policy reverse endpoint',path)
  subprocess.run(['git','apply','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','-'],input=patch,cwd=work,check=True,capture_output=True)
  for path in STORAGE_POLICY_PATHS:
   assert (work/path).read_bytes()==current[path],('storage policy forward endpoint',path)
 return baseline

# Reverse the one process collector transition to the unchanged OFD digest.
# This source check does not qualify Windows execution.
CHILD_WAIT_PATH='compat/bionic/process_bionic.cc'
CHILD_WAIT_PATCH='tools/net-tcp-priority/qualified/child-wait-source.patch'
CHILD_WAIT_PATCH_SHA256='21e1fd07837c8ca2ca903e1aa437e9fe96377c27134e2bca765b5cf20fa508c4'
CHILD_WAIT_SOURCE_SHA256='b557f72250f68c134162595ff5fbafdaf0a48f11ecc7e51f71e9aae7ef9950ca'

def preceding_child_wait_source():
 current=(ROOT/CHILD_WAIT_PATH).read_bytes()
 patch=(ROOT/CHILD_WAIT_PATCH).read_bytes()
 assert hashlib.sha256(current).hexdigest()==CHILD_WAIT_SOURCE_SHA256,CHILD_WAIT_PATH
 assert hashlib.sha256(patch).hexdigest()==CHILD_WAIT_PATCH_SHA256,CHILD_WAIT_PATCH
 assert [line.decode().split(' b/',1)[1] for line in patch.splitlines() if line.startswith(b'diff --git ')]==[CHILD_WAIT_PATH]
 with tempfile.TemporaryDirectory(prefix='gesher-child-wait-qualification-') as temporary:
  work=Path(temporary)
  source=work/CHILD_WAIT_PATH
  source.parent.mkdir(parents=True)
  source.write_bytes(current)
  subprocess.run(['git','apply','--reverse','--unidiff-zero','-'],input=patch,cwd=work,check=True,capture_output=True)
  baseline=source.read_bytes()
  subprocess.run(['git','apply','--unidiff-zero','-'],input=patch,cwd=work,check=True,capture_output=True)
  assert source.read_bytes()==current,CHILD_WAIT_PATH
 return baseline

# Reverse only the reviewed adaptive stable-directory sort before the exact
# Memrchr transition and all original OFD checks. It grants no supplier,
# controller or runtime approval and admits no other POSIX source change.
SCANDIR_BASE = '5894cea6c2bc35d1ae316f8bb401181689a85424'
SCANDIR_SOURCE = 'compat/bionic/posix_bionic.cc'
SCANDIR_TRANSITION_SHA256 = '30447f7968242481142d2b4ac7cabff7231560210c1be8a5fd67393cef1b8758'
def preceding_scandir_source(current):
 current=preceding_record_wait_source(SCANDIR_SOURCE,current)
 folder=ROOT/'tools/net-tcp-priority/qualified'
 raw=(folder/'scandir-source.json').read_bytes()
 assert hashlib.sha256(raw).hexdigest()==SCANDIR_TRANSITION_SHA256,'scandir source transition changed'
 transition=json.loads(raw)
 assert set(transition)=={'baseline','baseline_policy_sha256','paths','before_sha256',
                         'after_sha256','patch_sha256'},'scandir transition schema changed'
 assert transition['baseline']==SCANDIR_BASE,'scandir baseline changed'
 paths=[SCANDIR_SOURCE]
 assert transition['paths']==paths,'scandir transition paths changed'
 assert sorted(transition['before_sha256'])==sorted(transition['after_sha256'])==paths,'scandir endpoint paths changed'
 policy=subprocess.check_output(['git','-C',str(ROOT),'show',SCANDIR_BASE+':tools/net-tcp-priority/test-selected-policy.py'])
 assert hashlib.sha256(policy).hexdigest()==transition['baseline_policy_sha256'],'scandir baseline policy changed'
 patch=(folder/'scandir-source.patch').read_bytes()
 assert hashlib.sha256(patch).hexdigest()==transition['patch_sha256'],'scandir transition patch changed'
 assert [line for line in patch.splitlines() if line.startswith(b'diff --git ')]==[
     ('diff --git a/'+SCANDIR_SOURCE+' b/'+SCANDIR_SOURCE).encode()],'scandir patch paths changed'
 assert hashlib.sha256(current).hexdigest()==transition['after_sha256'][SCANDIR_SOURCE],SCANDIR_SOURCE
 baseline=subprocess.check_output(['git','-C',str(ROOT),'show',SCANDIR_BASE+':'+SCANDIR_SOURCE])
 assert hashlib.sha256(baseline).hexdigest()==transition['before_sha256'][SCANDIR_SOURCE],SCANDIR_SOURCE
 assert current!=baseline,'empty scandir transition'
 with tempfile.TemporaryDirectory(prefix='gesher-scandir-qualification-') as temporary:
  work=Path(temporary)
  (work/SCANDIR_SOURCE).parent.mkdir(parents=True)
  (work/SCANDIR_SOURCE).write_bytes(current)
  subprocess.run(['git','apply','--reverse','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','--reverse','-'],input=patch,cwd=work,check=True,capture_output=True)
  assert (work/SCANDIR_SOURCE).read_bytes()==baseline,'scandir reverse endpoint'
  subprocess.run(['git','apply','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','-'],input=patch,cwd=work,check=True,capture_output=True)
  assert (work/SCANDIR_SOURCE).read_bytes()==current,'scandir forward endpoint'
 return baseline

# Reverse only the reviewed bounded memrchr word-search delta to the exact
# public main source before the unchanged OFD digest is checked. This admits
# no other POSIX byte and grants no supplier, controller or runtime approval.
MEMRCHR_BASE = '93c32f6f02521790eaf8936f2ff1fa1a650653f2'
MEMRCHR_SOURCE = 'compat/bionic/posix_bionic.cc'
MEMRCHR_TRANSITION_SHA256 = 'f814eed0ce7bee4fe49c0a36415e1fb4343db1930ef18115c5eb3693bd7f2c13'
def preceding_memrchr_source(qualification):
 folder=ROOT/'tools/net-tcp-priority/qualified'
 raw=(folder/'memrchr-source.json').read_bytes()
 assert hashlib.sha256(raw).hexdigest()==MEMRCHR_TRANSITION_SHA256,'memrchr source transition changed'
 transition=json.loads(raw)
 assert set(transition)=={'baseline','baseline_policy_sha256','paths','before_sha256',
                         'after_sha256','patch_sha256'},'memrchr transition schema changed'
 assert transition['baseline']==MEMRCHR_BASE,'memrchr baseline changed'
 paths=[MEMRCHR_SOURCE]
 assert transition['paths']==paths,'memrchr transition paths changed'
 assert sorted(transition['before_sha256'])==sorted(transition['after_sha256'])==paths,'memrchr endpoint paths changed'
 baseline_policy=subprocess.check_output(['git','-C',str(ROOT),'show',MEMRCHR_BASE+':tools/net-tcp-priority/test-selected-policy.py'])
 assert hashlib.sha256(baseline_policy).hexdigest()==transition['baseline_policy_sha256'],'memrchr baseline policy changed'
 patch=(folder/'memrchr-source.patch').read_bytes()
 assert hashlib.sha256(patch).hexdigest()==transition['patch_sha256'],'memrchr transition patch changed'
 assert [line for line in patch.splitlines() if line.startswith(b'diff --git ')]==[
     ('diff --git a/'+MEMRCHR_SOURCE+' b/'+MEMRCHR_SOURCE).encode()],'memrchr patch paths changed'
 current=preceding_scandir_source((ROOT/MEMRCHR_SOURCE).read_bytes())
 assert hashlib.sha256(current).hexdigest()==transition['after_sha256'][MEMRCHR_SOURCE],MEMRCHR_SOURCE
 baseline=subprocess.check_output(['git','-C',str(ROOT),'show',MEMRCHR_BASE+':'+MEMRCHR_SOURCE])
 assert hashlib.sha256(baseline).hexdigest()==transition['before_sha256'][MEMRCHR_SOURCE],MEMRCHR_SOURCE
 assert transition['before_sha256'][MEMRCHR_SOURCE]==qualification['source_sha256'][MEMRCHR_SOURCE],MEMRCHR_SOURCE
 assert current!=baseline,'empty memrchr transition'
 with tempfile.TemporaryDirectory(prefix='gesher-memrchr-qualification-') as temporary:
  work=Path(temporary)
  (work/MEMRCHR_SOURCE).parent.mkdir(parents=True)
  (work/MEMRCHR_SOURCE).write_bytes(current)
  subprocess.run(['git','apply','--reverse','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','--reverse','-'],input=patch,cwd=work,check=True,capture_output=True)
  assert (work/MEMRCHR_SOURCE).read_bytes()==baseline,'memrchr reverse endpoint'
  subprocess.run(['git','apply','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','-'],input=patch,cwd=work,check=True,capture_output=True)
  assert (work/MEMRCHR_SOURCE).read_bytes()==current,'memrchr forward endpoint'
 return baseline

# Issue #649 changes only mapped-file directory spelling. Keep the complete
# reviewed source endpoints immutable; do not repin or omit any OFD source bytes.
# This normalization grants no runtime or supplier authorization.
MAPPED_PATH_BASE='20a3836c68388cc617ea9dc12d2af2e0b8a9b198'
MAPPED_PATH_SHA256='526af75490819e8e746d420832ddad15f3b85709de68ad2bd29d0f0d235ef877'
MAPPED_PATH_SOURCE='compat/posix/src/procfs.cc'
MAPPED_PATH_BEFORE=br'''      const std::wstring windows = dm.drive + path.substr(t);
      // Gesher's ELF loader, by its Android name (system_linker.h).
      if (system_linker::IsFile(windows)) return system_linker::kPath;
      return LinuxPath(windows.c_str());
'''
MAPPED_PATH_AFTER=br'''      std::wstring windows = dm.drive + path.substr(t);
      // Gesher's ELF loader, by its Android name (system_linker.h).
      if (system_linker::IsFile(windows)) return system_linker::kPath;
      // GetMappedFileNameW returns the long name even if mmap opened an 8.3
      // alias. Native ART symbol resolvers commonly scan maps with sscanf's
      // %s (ADR 0086), so a space in the Windows profile hides libart.so from
      // them. Prefer the file's real, whitespace-free alias when one exists.
      // Keep the long name if short names are unavailable: never invent a
      // pathname that callers could not open. map_files uses this name too.
      if (windows.find_first_of(L" \t\r\n\v\f") != std::wstring::npos) {
        // Keep the basename: resolvers also match names longer than 8.3,
        // such as libdexfile.so, which must not become LIBDEX~1.SO.
        const size_t slash = windows.find_last_of(L'\\');
        const std::wstring directory = windows.substr(0, slash);
        const DWORD size = GetShortPathNameW(directory.c_str(), nullptr, 0);
        if (size != 0) {
          std::wstring short_name(size, L'\0');
          const DWORD length = GetShortPathNameW(directory.c_str(), short_name.data(), size);
          if (length != 0 && length < size) {
            short_name.resize(length);
            if (short_name.find_first_of(L" \t\r\n\v\f") == std::wstring::npos) {
              windows = short_name + windows.substr(slash);
            }
          }
        }
      }
      return LinuxPath(windows.c_str());
'''
def preceding_mapped_path_source(current,qualification):
 assert hashlib.sha256(current).hexdigest()==MAPPED_PATH_SHA256,'mapped-path reviewed endpoint changed'
 assert current.count(MAPPED_PATH_AFTER)==1 and MAPPED_PATH_BEFORE not in current,'mapped-path exact repair changed'
 baseline=subprocess.check_output(['git','-C',str(ROOT),'show',MAPPED_PATH_BASE+':'+MAPPED_PATH_SOURCE])
 assert hashlib.sha256(baseline).hexdigest()==qualification['source_sha256'][MAPPED_PATH_SOURCE],'mapped-path predecessor changed'
 assert current!=baseline,'empty mapped-path transition'
 assert current.replace(MAPPED_PATH_AFTER,MAPPED_PATH_BEFORE,1)==baseline,'mapped-path reverse endpoint changed'
 return baseline

def mapped_path_negative_controls():
 from unittest.mock import patch
 current=(ROOT/MAPPED_PATH_SOURCE).read_bytes()
 qualification=json.loads((ROOT/'tools/net-tcp-priority/qualified/ofd-stream-source.json').read_bytes())
 baseline=preceding_mapped_path_source(current,qualification)
 inside=b'windows = short_name + windows.substr(slash);'
 outside=b'if (system_linker::IsFile(windows)) return system_linker::kPath;'
 assert current.count(outside)==current.count(inside)==1
 cases=[('missing repair',baseline,'mapped-path exact repair changed'),
        ('duplicated repair',current+MAPPED_PATH_AFTER,'mapped-path exact repair changed'),
        ('changed repair',current.replace(inside,b'windows = short_name;',1),'mapped-path exact repair changed'),
        ('changed protected mapping',current.replace(b'if (n == 0) return "";',b'if (n == 1) return "";',1),'mapped-path reverse endpoint changed'),
        ('extra source bytes',current+b'\n// undeclared source bytes\n','mapped-path reverse endpoint changed')]
 for label,altered,expected in cases:
  assert altered!=current,label
  try:preceding_mapped_path_source(altered,qualification)
  except AssertionError as error:assert str(error)=='mapped-path reviewed endpoint changed',(label,error)
  else:raise AssertionError('mapped-path policy accepted '+label)
  # Merely refreshing the outer current-source digest cannot authorize a
  # changed repair fragment or any byte outside the reviewed transition.
  with patch.dict(globals(),MAPPED_PATH_SHA256=hashlib.sha256(altered).hexdigest()):
   try:preceding_mapped_path_source(altered,qualification)
   except AssertionError as error:assert str(error)==expected,(label,error)
   else:raise AssertionError('mapped-path policy accepted repinned '+label)
 changed=dict(qualification,source_sha256=dict(qualification['source_sha256']))
 changed['source_sha256'][MAPPED_PATH_SOURCE]='0'*64
 try:preceding_mapped_path_source(current,changed)
 except AssertionError as error:assert str(error)=='mapped-path predecessor changed',error
 else:raise AssertionError('mapped-path policy accepted changed predecessor digest')
 print('MAPPED_PATH_SOURCE_POLICY_PASS exact_repair=1 unchanged_ofd_digest=1 negative_controls='+str(2*len(cases)+1))

# ADR 0098 (the ART symbol layer, issue #695) shows every MAP_PRIVATE file view
# as "p" in /proc/<pid>/maps, as Linux does: procfs.cc asks mman.cc's registry
# through one new declaration in internal.h. Reading these sources reverses
# only these exact additions, before #692's procfs transition, #683's gettid transition, #649's
# mapped-path transition, the memfd lease transition and every
# OFD digest run on the result; any other byte change still fails there. The
# OFD qualification and its digest are unchanged. Source identity only: this
# grants no runtime or supplier authorization.
PRIVATE_MAPS_BASE='a514035aa68cf563b83af90e5ab3ba13748d213a'
PRIVATE_MAPS_SHA256={
 'compat/posix/src/procfs.cc':'93396df043ade003b6b1d8d2fbca2d4a7d331e4f39ea50c20adabd54fe04cc30',
 'compat/posix/src/mman.cc':'8eb839c20c5efa5a7f162e2f600609461b45ea608a33808b60746b2d775deded',
 'compat/posix/src/internal.h':'b9c424d7ac1883da88eef905310908cceeec43be6776cd8025bfc109d7f23288',
}
PRIVATE_MAPS_REPLACEMENTS={
 'compat/posix/src/procfs.cc':((br'''  if (info.Type == MEM_MAPPED && (info.Protect & 0xff) != PAGE_WRITECOPY) perms[3] = 's';
}
''',br'''  // A file view is shared ("s") unless it is private: copy-on-write from the
  // start (its section or its first protection), or a MAP_PRIVATE view of
  // mmap's mapped read-only (as a library's code is), which mmap's registry
  // knows. Linux shows every MAP_PRIVATE file mapping as "p" (an ART symbol
  // resolver requires "r-xp" for libart.so's code, ADR 0098).
  if (info.Type == MEM_MAPPED) {
    const DWORD now = info.Protect & 0xff;
    const DWORD first = info.AllocationProtect & 0xff;
    const bool private_view = now == PAGE_WRITECOPY || now == PAGE_EXECUTE_WRITECOPY ||
                              first == PAGE_WRITECOPY || first == PAGE_EXECUTE_WRITECOPY ||
                              MappedViewPrivate(info.BaseAddress) == 1;
    if (!private_view) perms[3] = 's';
  }
}
'''),),
 'compat/posix/src/mman.cc':((br'''  return it != s.regions.end() && it->second.kind == Kind::kView && it->second.file_writable;
}

}  // namespace gesher
''',br'''  return it != s.regions.end() && it->second.kind == Kind::kView && it->second.file_writable;
}

int MappedViewPrivate(const void* address) {
  State& s = state();
  std::lock_guard<std::mutex> guard(s.lock);
  auto it = FindRegion(s, reinterpret_cast<uintptr_t>(address));
  if (it == s.regions.end() || it->second.kind != Kind::kView) return -1;
  return it->second.shared ? 0 : 1;
}

}  // namespace gesher
'''),),
 'compat/posix/src/internal.h':((br'''bool MappedFileWritable(const void* address);

// Symbolic links on disk''',br'''bool MappedFileWritable(const void* address);

// Whether the file view mmap made at `address` is MAP_PRIVATE (1) or
// MAP_SHARED (0); -1 when no view of mmap's is there (mman.cc). A private
// view that is not writable is mapped read-only, so its protection alone does
// not tell; /proc/<pid>/maps shows it as "p", as Linux does.
int MappedViewPrivate(const void* address);

// Symbolic links on disk'''),),
}
def preceding_private_maps_source(path,current):
 assert hashlib.sha256(current).hexdigest()==PRIVATE_MAPS_SHA256[path],'private-maps reviewed endpoint changed: '+path
 for before,after in PRIVATE_MAPS_REPLACEMENTS[path]:
  assert current.count(after)==1,'private-maps exact addition changed: '+path
  current=current.replace(after,before,1)
 baseline=subprocess.check_output(['git','-C',str(ROOT),'show',PRIVATE_MAPS_BASE+':'+path])
 assert current==baseline,'private-maps reverse endpoint changed: '+path
 return current

def private_maps_negative_controls():
 from unittest.mock import patch
 controls=0
 for path,replacements in PRIVATE_MAPS_REPLACEMENTS.items():
  current=_source_before_newer_than_private_maps(ROOT/path)
  baseline=preceding_private_maps_source(path,current)
  assert baseline!=current,'empty private-maps transition: '+path
  addition=replacements[0][1]
  cases=[('missing addition',baseline,'private-maps exact addition changed: '+path),
         ('duplicated addition',current+addition,'private-maps exact addition changed: '+path),
         ('extra source bytes',current+b'\n// undeclared source bytes\n','private-maps reverse endpoint changed: '+path)]
  for label,altered,expected in cases:
   assert altered!=current,(path,label)
   try:preceding_private_maps_source(path,altered)
   except AssertionError as error:assert str(error)=='private-maps reviewed endpoint changed: '+path,(path,label,error)
   else:raise AssertionError('private-maps policy accepted '+label+': '+path)
   # Refreshing the endpoint digest alone authorizes no other byte.
   with patch.dict(PRIVATE_MAPS_SHA256,{path:hashlib.sha256(altered).hexdigest()}):
    try:preceding_private_maps_source(path,altered)
    except AssertionError as error:assert str(error)==expected,(path,label,error)
    else:raise AssertionError('private-maps policy accepted repinned '+label+': '+path)
   controls+=2
 print('PRIVATE_MAPS_SOURCE_POLICY_PASS exact_additions='+str(len(PRIVATE_MAPS_REPLACEMENTS))+' unchanged_ofd_digest=1 negative_controls='+str(controls))

def preceding_ofd_sources():
 netlink=preceding_netlink_sources()
 stdio_main=preceding_stdio_feature_sources()
 historical=preceding_stdio_line_sources({path:subprocess.check_output(['git','-C',str(ROOT),'show',COMPOSED_STDIO_PRIOR_FEATURE+':'+path]) for path in COMPOSED_STDIO_PATHS})
 historical_scan=preceding_stdio_scan_source(subprocess.check_output(['git','-C',str(ROOT),'show',COMPOSED_SCAN_PRIOR_FEATURE+':'+COMPOSED_SCAN_PATHS[0]]))
 folder=ROOT/'tools/net-tcp-priority/qualified'
 raw=(folder/'ofd-stream-source.json').read_bytes()
 assert hashlib.sha256(raw).hexdigest()==OFD_QUALIFICATION_SHA256,'OFD source qualification changed'
 qualification=json.loads(raw)
 patch=(folder/'ofd-stream-source.patch').read_bytes()
 assert hashlib.sha256(patch).hexdigest()==qualification['patch_sha256'],'OFD transition patch changed'
 paths=['compat/posix/src/fd.cc','compat/posix/src/socket.cc','compat/posix/src/socket_internal.h',
        'compat/posix/src/system.cc','compat/posix/src/winsock.cc']
 assert qualification['paths']==paths
 assert [line.decode().split(' b/',1)[1] for line in patch.splitlines() if line.startswith(b'diff --git ')]==paths
 memfd_lease=preceding_memfd_lease_sources()
 shared_input={path:stdio_main[path] if path in stdio_main else source_bytes(path) for path in SHARED_STDIO_PATHS}
 shared_stdio=preceding_shared_stdio_sources(qualification,shared_input)
 assert shared_stdio[COMPOSED_SCAN_PATHS[0]]==historical_scan,'historical scanner and composed shared-stdio normalization disagree'
 for path,previous in historical.items():
  current=shared_stdio[path] if path in shared_stdio else stdio_main[path]
  if path=='compat/posix/src/misc.cc':
   # Main added real dumpability/ptrace protections after the historical receipt.
   # Keep both complete immutable endpoints; the reviewed line delta is still
   # reversed separately above and every current OFD source digest is unchanged.
   expected=subprocess.check_output(['git','-C',str(ROOT),'show',COMPOSED_STDIO_BASELINE+':'+path])
   assert current==expected,('current main misc endpoint changed',path)
  else:
   assert current==previous,('historical stdio and current-main normalization disagree',path)
 storage_policy=preceding_storage_policy_sources(netlink)
 assert memfd_lease.keys().isdisjoint(shared_stdio.keys()|stdio_main.keys()),'source qualifications overlap'
 assert storage_policy.keys().isdisjoint(memfd_lease.keys()|shared_stdio.keys()|stdio_main.keys()),'source qualifications overlap'
 preceding={**netlink,**memfd_lease,**stdio_main,**shared_stdio,**storage_policy}
 for path,digest in qualification['source_sha256'].items():
  actual=preceding[path] if path in preceding else source_bytes(path)
  if path==CHILD_WAIT_PATH:actual=preceding_child_wait_source()
  if path=='compat/binder/binderd.cc':actual=preceding_composed_binder_output_source()
  if path=='compat/posix/src/system_properties.cc':actual=preceding_logging_property_source()
  if path=='compat/bionic/shim.cc':actual=preceding_memmem_source(actual)
  if path==MEMRCHR_SOURCE:actual=preceding_memrchr_source(qualification)
  if path==MAPPED_PATH_SOURCE:
   actual=preceding_mapped_path_source(actual,qualification)
  assert hashlib.sha256(actual).hexdigest()==digest,path
 with tempfile.TemporaryDirectory(prefix='gesher-ofd-qualification-') as temporary:
  work=Path(temporary)
  for path in paths:
   (work/path).parent.mkdir(parents=True,exist_ok=True)
   (work/path).write_bytes(preceding.get(path,source_bytes(path)))
  subprocess.run(['git','apply','--reverse','--unidiff-zero','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','--reverse','--unidiff-zero','-'],input=patch,cwd=work,check=True,capture_output=True)
  previous={path:(work/path).read_bytes() for path in paths}
 def function(source,marker):
  assert source.count(marker)==1,marker
  begin=source.index(marker);start=source.index(b'{',begin);depth=1;end=start+1
  while depth:
   assert end<len(source),marker
   depth+=(source[end:end+1]==b'{')-(source[end:end+1]==b'}');end+=1
  return source[begin:end]
 # Independently retain socket ownership and actual native poll core bytes.
 for path,markers in {
   'compat/posix/src/fd.cc':[b'bool Remove(',b'void Insert(',b'bool ReplaceSocket(',b'bool LookupSocket(',b'static int PollFdsImpl('],
   'compat/posix/src/system.cc':[b'bool SocketIo('],
 }.items():
  current=netlink.get(path,source_bytes(path))
  for marker in markers:
   actual=function(current,marker);expected=function(previous[path],marker)
   if marker==b'static int PollFdsImpl(':
    for before,after in PIPE_POLL_ERROR_REPLACEMENTS:
     assert actual.count(after)==expected.count(before)==1,(path,marker)
     actual=actual.replace(after,before,1)
   assert actual==expected,(path,marker)
 return previous
# Guest fork (ADR 0092) registers two fd.cc locks and one winsock.cc lock in
# its fork set. Each file's one exact addition at its end, and nothing else, is
# removed before the reviewed hunks and every byte check below run on the result.
FORK_LOCK_ADDITIONS={
 'compat/posix/src/fd.cc':(b'''
// The fork set (gesher/fork.h); absent where a host test compiles this file alone.
#if __has_include(<gesher/fork.h>)
#include <gesher/fork.h>
#endif
#ifdef GESHER_FORK_LOCK
// fork (gesher/fork.h): the socket table and descriptor waiters.
GESHER_FORK_LOCK(gesher::kForkOrderDescriptors, std::mutex, gesher::table_mutex);
GESHER_FORK_LOCK(gesher::kForkOrderLeaf, std::mutex, waiters_mutex);
#endif
''',),
 'compat/posix/src/winsock.cc':(b'''
// The fork set (gesher/fork.h); absent where a host test compiles this file alone.
#if __has_include(<gesher/fork.h>)
#include <gesher/fork.h>
#endif
#ifdef GESHER_FORK_LOCK
// fork (gesher/fork.h): the local IPv4 address cache recvmsg's IP_PKTINFO reads.
GESHER_FORK_LOCK(gesher::kForkOrderLeaf, std::mutex, gesher::ws::LocalAddressCache().mutex);
#endif
''',),
}
# AF_UNIX credentials and descriptor passing (ADR 0088) and memfd seals change
# these selected sources after REVIEWED_CHECKPOINT, a commit on main. The
# pinned REVIEWED_PATCH lists each changed line as an exact hunk at its line in
# the checkpoint's file: every current file must be its checkpoint bytes with
# exactly those hunks applied, and the derivations below still verify the
# checkpoint's bytes. Any other change fails here as before.
REVIEWED_CHECKPOINT='7a45c2468c270bfe68ee5f854aa9d4feaf2208b3'
REVIEWED_PATCH='tools/net-tcp-priority/reviewed-adr0088-memfd-seals.json'
# ADR 0097 replaces system.cc's ENOSYS mkfifo stub with a relocation comment.
# The reviewed receipt adds exactly that hunk; every byte check below remains.
REVIEWED_PATCH_SHA256='ee4583db58b83515430b5a4333cb95d3ef037ddc5731f5ad0f7958ba858a8e55'
def reviewed(path,actual):
 raw=(ROOT/REVIEWED_PATCH).read_bytes()
 assert hashlib.sha256(raw).hexdigest()==REVIEWED_PATCH_SHA256,REVIEWED_PATCH
 patch=json.loads(raw)
 assert patch['checkpoint']==REVIEWED_CHECKPOINT and sorted(patch['hunks'])==sorted(REVIEWED_PATHS),REVIEWED_PATCH
 base=subprocess.check_output(['git','-C',str(ROOT),'show',REVIEWED_CHECKPOINT+':'+path])
 lines=base.decode('utf-8').splitlines(keepends=True);rebuilt=[];cursor=0
 for start,before,after in patch['hunks'][path]:
  assert start>=cursor and lines[start:start+len(before)]==before and before!=after,path
  rebuilt+=lines[cursor:start]+after;cursor=start+len(before)
 assert ''.join(rebuilt+lines[cursor:]).encode('utf-8')==actual,path
 return base
# The TCP jobs restore the authenticated r27c publisher archive from the
# cache entry native2 and the fonts environment job already keep, instead of
# a second copy of the same 663987688-byte zip under its own path and key.
# prepare-ndk.py still checks the publisher sha1 and size, downloads on a
# miss and extracts freshly on every use; only these exact lines may differ.
NDK_ARCHIVE_SHARING={
 '.github/workflows/net-tcp-coherent-component.yml':(
  b'          path: tcp-ndk-archive\n          key: tcp-ndk-r27c-090e8083a715fdb1a3e402d0763c388abb03fb4e\n',
  b'          path: dns-ndk.zip\n          key: combined-ndk-r27c-090e8083a715fdb1a3e402d0763c388abb03fb4e\n'),
 'tools/net-tcp-priority/prepare-ndk.py':(
  b"archive = Path('tcp-ndk-archive/android-ndk-r27c-linux.zip')\narchive.parent.mkdir(exist_ok=True)\n",
  b"# Shares native2's publisher-archive cache entry (same path and key), so one copy is kept.\narchive = Path('dns-ndk.zip')\n"),
}
# The independently reviewed TSF repair gives output-size queries their own
# metadata-only file objects. Reverse only its exact two-file transition before
# every original controller/fixture comparison below. The qualified TCP copy,
# suppliers, deadlines and approval receipts remain unchanged; this is source
# identity qualification, not proof of Windows execution or runtime approval.
TSF_METADATA_BASE='3b2eaca95b5ddd9cee3c3db4e430460e512eb355'
TSF_METADATA_FEATURE_HEAD='8d955bd7b6ec85b84fa31f7df685197ddb963276'
TSF_METADATA_QUALIFICATION_SHA256='b6f40f75fa20ebfd9e47473c2cd2a2d5dfe697dd4b01e50d2c04f925545d6e22'
TSF_METADATA_PATHS=('tools/windows4/TsfJobSupervisor.cs','tools/windows4/test-tsf-job-supervisor.ps1')
TSF_METADATA_ADDITIONAL_SOURCE='tools/windows4/TsfOutputMetadataChecks.cs'
def preceding_tsf_metadata_sources():
 folder=ROOT/'tools/net-tcp-priority/qualified'
 raw=(folder/'tsf-output-metadata-source.json').read_bytes()
 assert hashlib.sha256(raw).hexdigest()==TSF_METADATA_QUALIFICATION_SHA256,'TSF metadata qualification changed'
 transition=json.loads(raw)
 assert set(transition)=={'baseline','feature_head','baseline_policy_sha256','paths',
                         'before_sha256','after_sha256','additional_sources','patch_sha256'},'TSF metadata schema changed'
 assert transition['baseline']==TSF_METADATA_BASE,'TSF metadata baseline changed'
 assert transition['feature_head']==TSF_METADATA_FEATURE_HEAD,'TSF metadata feature checkpoint changed'
 paths=list(TSF_METADATA_PATHS)
 assert transition['paths']==paths,'TSF metadata paths changed'
 assert sorted(transition['before_sha256'])==sorted(transition['after_sha256'])==paths,'TSF metadata endpoint paths changed'
 assert list(transition['additional_sources'])==[TSF_METADATA_ADDITIONAL_SOURCE],'TSF metadata additional paths changed'
 baseline_policy=subprocess.check_output(['git','-C',str(ROOT),'show',TSF_METADATA_BASE+':tools/net-tcp-priority/test-selected-policy.py'])
 assert hashlib.sha256(baseline_policy).hexdigest()==transition['baseline_policy_sha256'],'TSF metadata baseline policy changed'
 additional=(ROOT/TSF_METADATA_ADDITIONAL_SOURCE).read_bytes()
 assert hashlib.sha256(additional).hexdigest()==transition['additional_sources'][TSF_METADATA_ADDITIONAL_SOURCE],TSF_METADATA_ADDITIONAL_SOURCE
 published=subprocess.check_output(['git','-C',str(ROOT),'show',TSF_METADATA_FEATURE_HEAD+':'+TSF_METADATA_ADDITIONAL_SOURCE])
 assert additional==published,'TSF metadata additional source endpoint'
 patch=(folder/'tsf-output-metadata-source.patch').read_bytes()
 assert hashlib.sha256(patch).hexdigest()==transition['patch_sha256'],'TSF metadata patch changed'
 assert [line for line in patch.splitlines() if line.startswith(b'diff --git ')]==[
     ('diff --git a/'+path+' b/'+path).encode() for path in paths],'TSF metadata patch paths changed'
 current={};baseline={}
 for path in paths:
  current[path]=source_bytes(path)
  assert hashlib.sha256(current[path]).hexdigest()==transition['after_sha256'][path],path
  baseline[path]=subprocess.check_output(['git','-C',str(ROOT),'show',TSF_METADATA_BASE+':'+path])
  assert hashlib.sha256(baseline[path]).hexdigest()==transition['before_sha256'][path],path
  assert current[path]!=baseline[path],('empty TSF metadata transition',path)
 with tempfile.TemporaryDirectory(prefix='gesher-tsf-metadata-qualification-') as temporary:
  work=Path(temporary)
  for path in paths:
   (work/path).parent.mkdir(parents=True,exist_ok=True)
   (work/path).write_bytes(current[path])
  subprocess.run(['git','apply','--reverse','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','--reverse','-'],input=patch,cwd=work,check=True,capture_output=True)
  for path in paths:
   assert (work/path).read_bytes()==baseline[path],('TSF metadata reverse endpoint',path)
  subprocess.run(['git','apply','--check','-'],input=patch,cwd=work,check=True,capture_output=True)
  subprocess.run(['git','apply','-'],input=patch,cwd=work,check=True,capture_output=True)
  for path in paths:
   assert (work/path).read_bytes()==current[path],('TSF metadata forward endpoint',path)
 return baseline

REVIEWED_PATHS=('compat/posix/src/fd.cc','compat/posix/src/socket.cc','compat/posix/src/socket_internal.h','compat/posix/src/system.cc','compat/posix/src/winsock.cc')
def old(path):return subprocess.check_output(['git','-C',str(ROOT),'show',BASE+':'+path])
def check():
 preceding=preceding_ofd_sources()
 preceding.update(preceding_tsf_metadata_sources())
 assert hashlib.sha256((ROOT/OWNER_THREAD_DIAGNOSTIC_PATH).read_bytes()).hexdigest()==OWNER_THREAD_DIAGNOSTIC_SHA256,OWNER_THREAD_DIAGNOSTIC_PATH
 assert hashlib.sha256((ROOT/FD_POLL_SCRATCH_HEADER).read_bytes()).hexdigest()==FD_POLL_SCRATCH_SHA256,FD_POLL_SCRATCH_HEADER
 paths=subprocess.check_output(['git','-C',str(ROOT),'diff','1745e99d7f2849ba81784545e07d60cb2b7800c3^','1745e99d7f2849ba81784545e07d60cb2b7800c3','--name-only'],text=True).splitlines()
 paths+=['.github/workflows/net-tcp-coherent-component.yml','tests/net-tcp-priority/contract.cc','tests/net-tcp-priority/native_udp_control.cc','tests/native2/net_udp_trunc.cpp','tests/native2/net_udp_fault_observer.c','tools/net-tcp-priority/qualified/TsfJobSupervisor.cs','tools/windows4/TsfJobSupervisor.cs','tools/windows4/TsfJobWorker.cs','tools/windows4/test-tsf-job-supervisor.ps1','tools/ci/receipt-diagnostics.ps1','tools/net-tcp-priority/import-policy.json','tools/net-tcp-priority/import_policy.py','tools/net-tcp-priority/build-guests.py','tools/net-tcp-priority/prepare-ndk.py']
 for path in paths:
  epoch=(FD_BASE if path=='compat/posix/src/fd.cc' else
         SOCKET_BASE if path=='compat/posix/src/socket.cc' else
         WINSOCK_BASE if path=='compat/posix/src/winsock.cc' else
         CONTROL_BASE if path=='tools/windows4/test-tsf-job-supervisor.ps1' else BASE)
  expected=subprocess.check_output(['git','-C',str(ROOT),'show',epoch+':'+path])
  actual=preceding.get(path,source_bytes(path))
  for addition in FORK_LOCK_ADDITIONS.get(path,()):
   assert actual.count(addition)==1 and actual.endswith(addition),path
   actual=actual[:-len(addition)]
  if path=='compat/posix/src/winsock.cc':
   assert actual.count(TCP_PRIORITY_WAKE_AFTER)==1 and TCP_PRIORITY_WAKE_BEFORE not in actual,path
   actual=actual.replace(TCP_PRIORITY_WAKE_AFTER,TCP_PRIORITY_WAKE_BEFORE,1)
  if path in NDK_ARCHIVE_SHARING:
   before,after=NDK_ARCHIVE_SHARING[path]
   assert actual.count(after)==1 and before not in actual,path
   actual=actual.replace(after,before,1)
  if path in REVIEWED_PATHS:actual=reviewed(path,actual)
  if path=='compat/posix/src/winsock.cc':
   assert actual==expected and hashlib.sha256(actual).hexdigest()==WINSOCK_SHA256,path
   original=old(path)
   start=b"namespace {\n// Winsock's WSAPOLLFD"
   end=b'// --- names --------------------------------------------------------------------'
   assert expected.count(start)==original.count(start)==1 and expected.count(end)==original.count(end)==1,path
   assert expected[:expected.index(start)]==original[:original.index(start)],path
   assert expected[expected.index(end):]==original[original.index(end):],path
  elif path=='compat/posix/src/fd.cc':
   assert expected.count(FD_DEVICE_INSERTION)==actual.count(FD_DEVICE_INSERTION)==1,path
   for addition in (FD_DEVICE_LOOKUP,FD_PRECEDING_STREAM_DEVICE_RETIREMENT):
    assert actual.count(addition)==1 and addition not in expected,path
   additions=FD_DEVICE_LOOKUP+FD_PRECEDING_STREAM_DEVICE_RETIREMENT
   expected=expected.replace(FD_DEVICE_INSERTION,additions+FD_DEVICE_INSERTION,1)
   for before,after in FD_POLL_SCRATCH_REPLACEMENTS:
    assert expected.count(before)==actual.count(after)==1,path
    assert after not in expected and before not in actual,path
    expected=expected.replace(before,after,1)
   assert actual==expected,path
   assert hashlib.sha256(actual).hexdigest()==FD_SHA256,path
  elif path=='tests/net-tcp-priority/contract.cc':
   for before,after in TCP_DIAGNOSTIC_REPLACEMENTS:
    assert expected.count(before)==actual.count(after)==1,path
    assert after not in expected and before not in actual,path
    expected=expected.replace(before,after,1)
   for before,after in TCP_OWNER_DIAGNOSTIC_REPLACEMENTS:
    assert expected.count(before)==actual.count(after)==1 and after not in expected,path
    expected=expected.replace(before,after,1)
   assert actual==expected,path
  elif path=='tests/net-tcp-priority/native_udp_control.cc':
   anchor=b'#include "../../compat/posix/src/socket_internal.h"\n'
   assert expected.count(anchor)==1 and actual.count(OWNER_THREAD_DIAGNOSTIC_INCLUDE)==1,path
   assert actual.replace(OWNER_THREAD_DIAGNOSTIC_INCLUDE,b'',1)==expected,path
  elif path=='compat/posix/src/system.cc':
   for before,after in FCNTL_REPLACEMENTS:
    assert expected.count(before)==actual.count(after)==1,path
    assert after not in expected and before not in actual,path
    expected=expected.replace(before,after,1)
   expected=expected.replace(b'#include <string>\n',b'#include <string>\n#include <limits>\n',1)
   # Non-TCP POSIX contracts may change only in these reviewed regions;
   # SYSTEM_SHA256 below still pins every byte, including file-advice validation.
   actual_cursor=expected_cursor=0
   for start,end in [(b'// --- statvfs ---',b'\n// --- mount ---'),
                     (b'int sched_getaffinity(',b'\nint unshare('),
                     (b'int posix_fadvise(',b'\nint posix_fallocate('),
                     (b'int posix_fallocate(',b'\nint fallocate('),
                     (b'ssize_t writev(',b'\nssize_t preadv('),
                     (b'int memfd_create(',b'\n// --- strsignal,')]:
    assert expected.count(start)==actual.count(start)==1 and expected.count(end)==actual.count(end)==1,path
    actual_start=actual.index(start);expected_start=expected.index(start)
    assert actual_start>=actual_cursor and expected_start>=expected_cursor,path
    assert actual[actual_cursor:actual_start]==expected[expected_cursor:expected_start],path
    actual_cursor=actual.index(end,actual_start);expected_cursor=expected.index(end,expected_start)
   assert actual[actual_cursor:]==expected[expected_cursor:],path
   assert hashlib.sha256(actual).hexdigest()==SYSTEM_SHA256,path
  elif path=='tools/ci/receipt-diagnostics.ps1':
   assert actual.count(RECEIPT_SOURCE_PARAMETER)==actual.count(RECEIPT_SOURCE_BLOCK)==2,path
   original=actual.replace(RECEIPT_SOURCE_PARAMETER,b'[Collections.IDictionary] $Expected = $null)')
   assert original.replace(RECEIPT_SOURCE_BLOCK,b'')==expected,path
   assert hashlib.sha256(actual).hexdigest()==RECEIPT_DIAGNOSTICS_SHA256,path
  elif path=='tools/net-tcp-priority/import-policy.json':
   policy=json.loads(expected)
   for role,entry in policy.items():
    if role!='gesher_arm64.dll':
     entry['system']+=['api-ms-win-core-realtime-l1-1-1.dll','powrprof.dll']
     entry['source']+=['compat/posix/src/resume.cc','compat/posix/include/gesher/clocks.h']
   assert actual==(json.dumps(policy,indent=2)+'\n').encode(),path
  elif path=='tools/net-tcp-priority/import_policy.py':
   addition=b"    # The POSIX clock/resume backend uses these exact Windows system imports.\n    # They do not authorize a power/clock dependency in the standalone translator.\n    for role in POLICY:\n        clocks = ['api-ms-win-core-realtime-l1-1-1.dll', 'powrprof.dll']\n        assert allowed(role, clocks) == (role != 'gesher_arm64.dll')\n        assert not allowed(role, ['api-ms-win-power-private-l1-1-0.dll'])\n"
   anchor=b"    assert not allowed('foreign-role', ['kernel32.dll'])\n"
   assert expected.count(anchor)==1 and actual==expected.replace(anchor,addition+anchor),path
  else:assert actual==expected,path
 before=old('tools/net-tcp-priority/run-component.ps1').decode();after=(ROOT/'tools/net-tcp-priority/run-component.ps1').read_text(encoding='utf-8')
 assert before.count(OWNER_THREAD_CONTROLLER_BEFORE)==after.count(OWNER_THREAD_CONTROLLER_AFTER)==1
 before=before.replace(OWNER_THREAD_CONTROLLER_BEFORE,OWNER_THREAD_CONTROLLER_AFTER,1)
 marker='function RequireDiagnosticRetirement';assert after[after.index(marker):]==before[before.index(marker):],'Actual controller/guarded-copy/census/cancel/HOST/bothABI execution gates changed'
 raw=old('.github/workflows/net-tcp-coherent-component.yml').decode()
 expected=raw.replace('name: net-tcp-coherent-component','name: net-tcp-selected-component',1).replace('wip/tcp-coherent-port','wip/tcp-minimum-selection').replace('.github/workflows/net-tcp-coherent-component.yml','.github/workflows/net-tcp-selected-component.yml').replace('net-tcp-coherent-component-${{ github.ref }}','net-tcp-selected-component-${{ github.ref }}').replace('supplier: [canonical, retirement]','supplier: [canonical, selected-minimum]').replace('else prefix=tcp-private-supplier','else prefix=tcp-selected-supplier').replace('separately patched diagnostic compiler','intentionally selected two-patch original-profile candidate').replace('# canonical supplier separate from the minimal-retirement diagnostic supplier.','# canonical supplier separate from the intentionally selected minimum candidate.')
 expected=expected.replace('      - uses: actions/checkout@v4\n      - uses: ./.github/actions/setup-build','      - uses: actions/checkout@v4\n        with:\n          fetch-depth: 0\n      - name: Verify exact source and two-supplier preservation before native compilation\n        run: |\n          python3 tools/net-tcp-priority/test-selected-policy.py\n          python3 tools/net-tcp-priority/test-selected-supplier.py\n          python3 tools/host-pthread-authority/minimum_receipt.py selftest\n      - uses: ./.github/actions/setup-build',1)
 before,after=(s.decode() for s in NDK_ARCHIVE_SHARING['.github/workflows/net-tcp-coherent-component.yml']);assert expected.count(before)==1;expected=expected.replace(before,after,1)
 actual=(ROOT/'.github/workflows/net-tcp-selected-component.yml').read_text(encoding='utf-8');assert actual==expected,'Supplier-independent DAG/commands changed'
 pin=json.loads((ROOT/'tools/host-pthread-authority/minimum-inputs.json').read_text());assert pin['role']=='gesher-winpthreads-selected-minimum-v1' and len(pin['source_sha256'])==len(pin['output_source_sha256'])==12
 assert pin['ordered_patch_sha256']=={'minimum-detached-retirement.patch':'ebc5aac990c6ec075431d0c25a9b74ecadc0940da1bdad9503f358d4fe3431ad','minimum-noattach-join.patch':'c4f47903af720542a584fa743932316d86c45683da70a4c8620d7a71d3eb7f96'}
 for name,digest in pin['ordered_patch_sha256'].items():assert hashlib.sha256((ROOT/'tools/host-pthread-authority'/name).read_bytes()).hexdigest()==digest
 for path in ['tools/net-tcp-priority/manifest.py','tools/host-pthread-authority/minimum_receipt.py']:ast.parse((ROOT/path).read_text(encoding='utf-8'))
 print('TCP_SELECTED_POLICY_PASS exact_OFD_stdio_pipe_transition exact_property_revision_transition exact_gles_property_transition exact_memfd_lease_transition exact_storage_policy_transition reviewed_pipe_control_errors reviewed_process_lifetime_socket_registry reviewed_outer_poll_scratch_exact reviewed_priority_wake_confirmation_only original_socket_ownership_and_native_poll=EXACT original_product3 reviewed_nested_epoll_fd reviewed_device_lookup_and_stream_retirement_only reviewed_sendmsg_control reviewed_statvfs_affinity_file_advice_allocation_writev_and_memfd_only reviewed_fcntl_argument_selection_only canonical_Recv originalworkflow other_fixture_assertions_deadlines=EXACT reviewed_select_and_calibrated_owner_census controller_execution_tail original_import_NDK_build_roles=EXACT new_two_supplier_DAG=BOUNDED source12_patch2_exact native_processes_started=0')

def storage_policy_negative_controls():
 # Isolated read substitution only: no source files are changed or executed.
 # Refreshing this transition's after hash cannot admit an extra byte outside
 # its exact patch, because the reverse endpoint is still the historical main.
 from unittest.mock import patch
 original=Path.read_bytes
 qualification=json.loads(original(ROOT/STORAGE_POLICY_QUALIFICATION))
 before_netlink=preceding_netlink_sources()
 checked=repinned=0
 for name in STORAGE_POLICY_PATHS+STORAGE_POLICY_HELPERS+[STORAGE_POLICY_PATCH]:
  target=ROOT/name
  source=before_netlink.get(name,original(target))
  data=source.replace(b'@@',b'@x',1) if name==STORAGE_POLICY_PATCH else source+b'\n'
  assert data!=source,name
  for repin in (False,True) if name in STORAGE_POLICY_PATHS or name==STORAGE_POLICY_PATCH else (False,):
   pins={}
   receipt=None
   if repin:
    updated=json.loads(json.dumps(qualification))
    if name==STORAGE_POLICY_PATCH:updated['patch_sha256']=hashlib.sha256(data).hexdigest()
    else:updated['source_sha256'][name]=hashlib.sha256(data).hexdigest()
    receipt=(json.dumps(updated,indent=2)+'\n').encode()
    pins['STORAGE_POLICY_QUALIFICATION_SHA256']=hashlib.sha256(receipt).hexdigest()
    repinned+=1
   def reads(path):
    if path==target:return data
    if receipt is not None and path==ROOT/STORAGE_POLICY_QUALIFICATION:return receipt
    return original(path)
   rejected=None
   with patch.object(Path,'read_bytes',reads),patch.dict(globals(),pins):
    try:preceding_storage_policy_sources({path:source for path,source in before_netlink.items() if path!=name})
    except (AssertionError,subprocess.CalledProcessError) as error:rejected=error
   assert rejected is not None,'unqualified storage source accepted: '+name+' repin='+str(repin)
   if repin:
    message=str(rejected)
    assert 'qualification changed' not in message and 'transition patch changed' not in message and message!=name,(name,message)
   checked+=1
 for field in ('baseline_policy_sha256','previous_sha256'):
  updated=json.loads(json.dumps(qualification))
  if field=='previous_sha256':updated[field][STORAGE_POLICY_PATHS[0]]='0'*64
  else:updated[field]='0'*64
  receipt=(json.dumps(updated,indent=2)+'\n').encode()
  def reads(path):return receipt if path==ROOT/STORAGE_POLICY_QUALIFICATION else original(path)
  rejected=None
  with patch.object(Path,'read_bytes',reads),patch.dict(globals(),{'STORAGE_POLICY_QUALIFICATION_SHA256':hashlib.sha256(receipt).hexdigest()}):
   try:preceding_storage_policy_sources(before_netlink)
   except (AssertionError,subprocess.CalledProcessError) as error:rejected=error
  assert rejected is not None,'storage historical endpoint changed: '+field
  checked+=1
 print('TCP_STORAGE_POLICY_TRANSITION_NEGATIVE_CONTROLS_PASS cases='+str(checked)+' repinned_transition_controls='+str(repinned)+' native_processes_started=0')

STDIO_LINE_NEGATIVE_CASES=[
  # Reject changes inside each admitted line-input source, including the new
  # helper and ABI entry, and reject qualification/transition drift itself.
  ('compat/bionic/stdio_bionic.cc',b'line != nullptr && n != nullptr && Orient(fp, -1)',b'Orient(fp, -1)'),
  ('compat/posix/include/gesher/stdio.h',b'bool unlocked = false);',b'bool unlocked = true);'),
  ('compat/posix/src/misc.cc',b'gesher::stdio::ReadDelimited(lineptr, n, delim, stream)',b'gesher::stdio::ReadDelimited(lineptr, n, 0, stream)'),
  ('compat/posix/src/stdio_output.cc',b'"gesher_stdio_delimited_v1"',b'"gesher_stdio_delimited_v2"'),
  ('compat/posix/src/stdio_stream_buffer.h',b'static_cast<unsigned char>(delimiter), span.size)',b'0, span.size)'),
  ('tools/net-tcp-priority/qualified/stdio-line-source.json',b'"native_runtime_approval": false',b'"native_runtime_approval": true'),
  ('tools/net-tcp-priority/qualified/stdio-line-source.patch',b'@@',b'@x'),
  ('tools/net-tcp-priority/qualified/stdio-line-shared-source.patch',b'@@',b'@x'),
]
STDIO_SCAN_NEGATIVE_CASES=[
  ('compat/posix/src/stdio_output.cc',b'thread_local State* scanning_stream = nullptr;',b'State* scanning_stream = nullptr;'),
  ('compat/posix/src/stdio_output.cc',b'scanning_stream->stream == stream && scanning_stream->live',b'true'),
  ('compat/posix/src/stdio_output.cc',b'scanning_stream = static_cast<ScanScope*>(raw)->previous_;',b'scanning_stream = nullptr;'),
  ('compat/posix/src/stdio_output.cc',b'  int fd = -1;',b'  int fd = 0;'),
  ('tools/net-tcp-priority/qualified/stdio-scan-source.json',b'"native_runtime_approval": false',b'"native_runtime_approval": true'),
  ('tools/net-tcp-priority/qualified/stdio-scan-source.patch',b'@@',b'@x'),
  ('tools/net-tcp-priority/qualified/stdio-scan-shared-source.patch',b'@@',b'@x'),
]

SNPRINTF_BOUNDS_NEGATIVE_CASES=[
  (SNPRINTF_BOUNDS_SOURCE,b'return bytes.size() + omitted;',b'return bytes.size();'),
  (SNPRINTF_BOUNDS_SOURCE,b'size_t kept = count < Remaining() ? count : Remaining();',b'size_t kept = count;'),
  (SNPRINTF_BOUNDS_SOURCE,b'out->bytes.resize(offset + kept);',b'out->bytes.resize(offset);'),
  (SNPRINTF_BOUNDS_SOURCE,b'if (!valid) return -1;\n  if (n != 0) {',b'if (!valid) { if (n) buf[0] = 0; return -1; }\n  if (n != 0) {'),
  # An unrelated unbounded formatter remains protected by the original digest.
  (SNPRINTF_BOUNDS_SOURCE,b'std::memcpy(buf, s.c_str(), s.size() + 1);\n  return static_cast<int>(s.size());\n}\nint BIONIC_SYSV gesher_bionic_vfprintf',b'std::memcpy(buf, s.c_str(), s.size());\n  return static_cast<int>(s.size());\n}\nint BIONIC_SYSV gesher_bionic_vfprintf'),
  ('tools/net-tcp-priority/qualified/snprintf-bounds-source.patch',b'@@',b'@x'),
]

def transition_negative_controls():
 from unittest.mock import patch
 original=Path.read_bytes
 cases=[
  (CHILD_WAIT_PATH,b'needs_poll |= !child.watched;',b'needs_poll = false;'),
  (CHILD_WAIT_PATCH,b'@@',b'@x'),
  ('compat/posix/src/fd.cc',b'--state->description->descriptor_refs == 0',b'--state->description->descriptor_refs == 1'),
  ('compat/posix/src/fd.cc',b'return TransferPipe(snapshot, bytes, count, false);',b'return 0;'),
  ('compat/posix/src/system.cc',b'gesher::ws::RecvOwned(state.socket,',b'gesher::ws::SendOwned(state.socket,'),
  ('compat/posix/src/pipe_io.cc',b'if (!count) return 0;',b'if (!count) return 1;'),
  ('compat/posix/src/ofd.cc',b'InterlockedCompareExchange(&shared->flags,',b'InterlockedExchange(&shared->flags,'),
  ('compat/elf/exec/shell_execute.inc',b'gesher::ReadPipeDescriptionInterruptible(description, value, 1, interrupted)',b'gesher::ReadFileDescription(description, value, 1)'),
  ('tools/net-tcp-priority/qualified/ofd-stream-source.patch',b'@@',b'@x'),
  ('compat/posix/src/fd.cc',b'if (result < 0) return -1;',b'if (result < 0) return 0;'),
  ('compat/posix/src/fd.cc',b'SocketRegistry& socket_registry = *new (socket_registry_storage) SocketRegistry;',b'SocketRegistry socket_registry;'),
  ('compat/posix/src/stdio_output.cc',b'if (locked_stream_) _lock_file(locked_stream_);',b'if (locked_stream_) {}'),
  ('compat/posix/src/socket.cc',b'if (flags & MSG_CMSG_CLOEXEC) result |= ws::kMsgCmsgCloexec;',b'if (flags & MSG_CMSG_CLOEXEC) result |= 0;'),
  ('compat/posix/src/socket.cc',b'gesher::ClaimRights(token, rights, (flags & MSG_CMSG_CLOEXEC) != 0);',b'gesher::ClaimRights(token, rights, true);'),
  ('compat/posix/src/winsock.cc',b'(flags & kMsgCmsgCloexec) != 0);',b'false);'),
  ('compat/posix/src/unix_rights.cc',b'AdoptFileDescription(h, shared, static_cast<DescriptorKind>(kind), close_on_exec)',b'AdoptFileDescription(h, shared, static_cast<DescriptorKind>(kind), false)'),
  ('probes/binder/binder_probe.cc',b'retained_files.size() == 9',b'retained_files.size() == 6'),
  ('compat/posix/src/system_properties.cc',b'__atomic_load_n(&header->generation, __ATOMIC_ACQUIRE)',b'__atomic_load_n(&header->generation, __ATOMIC_RELAXED)'),
  ('compat/posix/src/system_properties.cc',b'Revision{area, area->cached_generation}',b'Revision{area, 0}'),
  ('compat/posix/src/system_properties.cc',b'EnvironmentEquals(L"GESHER_BINDER", session.substr(7))',b'true'),
  ('compat/posix/src/system_properties.cc',b'SetWideEnvironment(L"GESHER_PROPERTY_ROOT", root.c_str())',b'_wputenv_s(L"GESHER_PROPERTY_ROOT", root.c_str())'),
  ('compat/posix/include/gesher/system_properties.h',b'uint32_t generation = 0;',b'uint64_t generation = 0;'),
  ('tools/net-tcp-priority/qualified/native13-property-source.patch',b'@@',b'@x'),
  # #421's build.prop filter admits its exact reviewed delta only.
  ('compat/posix/src/system_properties.cc',b'if (!ServedBuildProperty(key, value)) continue;',b'if (!ServedBuildProperty(key, value)) {}'),
  (GLES_PROPERTY_PATCH,b'@@',b'@x'),
  ('tools/net-tcp-priority/qualified/apk-zip-dlopen-source.patch',b'@@',b'@x'),
  ('tools/net-tcp-priority/qualified/gettid-source.patch',b'@@',b'@x'),
  ('tools/net-tcp-priority/qualified/mprotect-alignment-source.patch',b'@@',b'@x'),
  ('tools/net-tcp-priority/qualified/procfs-perf-source.patch',b'@@',b'@x'),
  ('tools/net-tcp-priority/qualified/arm64-abi-source.patch',b'@@',b'@x'),
  ('tools/net-tcp-priority/qualified/arm64-vdso-auxv-source.patch',b'@@',b'@x'),
  (NETLINK_PATCH,b'@@',b'@x'),
  ('compat/posix/src/socket.cc',b'if (protocol != NETLINK_ROUTE)',b'if (protocol == NETLINK_ROUTE)'),
  # The media P0 transition admits its exact reviewed delta only: a changed
  # added line, a changed patch and an invented runtime approval are refused.
  ('compat/bionic/extra_bionic.cc',b'{"libcamera2ndk.so", "ACameraCaptureSession_setRepeatingRequest"}',b'{"libcamera2ndk.so", "ACameraManager_create"}'),
  (MEDIA_P0_PATCH,b'@@',b'@x'),
  (MEDIA_P0_RECEIPT,b'"media_runtime_approval": false',b'"media_runtime_approval": true'),
  # The memmem normalization admits its exact reviewed delta only. The old
  # whole-file digest must still reject any unrelated shim change afterwards.
  ('compat/bionic/shim.cc',b'size_t n = std::strlen(s) + 1;',b'size_t n = std::strlen(s) + 2;'),
  ('compat/bionic/shim.cc',b'return const_cast<void*>(search::FindBytes(h, hn, n, nn));',b'return const_cast<void*>(search::FindBytes(n, nn, h, hn));'),
  ('compat/bionic/shim.cc',b'#include "memmem_search.h"\n',b''),
  ('compat/bionic/shim.cc',b'#include "memmem_search.h"\n',b'#include "memmem_search.h"\n#include "memmem_search.h"\n'),
  (MEMMEM_HEADER,b'if (needle_size == 0) return haystack_data;',b'if (needle_size == 0) return nullptr;'),
  # The memfd lease transition admits its exact reviewed delta only: the
  # signature, the seal's exclusive lease probe, the lease's hand-off to split
  # views, and the pinned reverse transition itself.
  ('compat/posix/src/internal.h',b'std::shared_ptr<void>* write_lease);',b'std::shared_ptr<void>* lease);'),
  ('compat/posix/src/memfd_seals.cc',b'LockByte(file, kLeaseByte, true, false)',b'LockByte(file, kLeaseByte, false, false)'),
  ('compat/posix/src/memfd_seals.cc',b'constexpr int kLockAttempts = 5000;',b'constexpr int kLockAttempts = 50;'),
  ('compat/posix/src/mman.cc',b'r.write_lease = view.write_lease;',b'r.write_lease.reset();'),
  ('compat/posix/src/mman.cc',b'if (it->second.kind == Kind::kView) it->second.write_lease = write_lease;',b'if (it->second.kind == Kind::kView) {}'),
  (MEMFD_LEASE_PATCH,b'@@',b'@x'),
  (MEMFD_LEASE_PATCH,b'+constexpr int kLockAttempts = 5000;',b'+constexpr int kLockAttempts = 50;'),
  *STDIO_LINE_NEGATIVE_CASES,
  *STDIO_SCAN_NEGATIVE_CASES,
  *SNPRINTF_BOUNDS_NEGATIVE_CASES,
 ]
 def memfd_lease_repin(name,data):
  # Refresh only the receipt's digest of the mutated file (and the receipt's
  # own pin); the reverse transition stays the reviewed one.
  qualification=json.loads(original(ROOT/MEMFD_LEASE_QUALIFICATION))
  if name==MEMFD_LEASE_PATCH:qualification['patch_sha256']=hashlib.sha256(data).hexdigest()
  else:qualification['source_sha256'][name]=hashlib.sha256(data).hexdigest()
  return (json.dumps(qualification,indent=2)+'\n').encode()
 repinned_memfd_lease=0
 binder_cases=[
  ('compat/binder/binderd.cc',b'  Out& out;',b'  Out out;'),
  ('compat/binder/binderd.cc',b'command_start(output.bytes.size())',b'command_start(0)'),
  ('compat/binder/binderd.cc',b'memcpy(reply.bytes.data() + sizeof(uint32_t), &ret, sizeof(int32_t));',
   b'memcpy(reply.bytes.data(), &ret, sizeof(int32_t));'),
  ('compat/binder/binderd.cc',b'if (n == 0) return true;',b'if (n == 0) return false;'),
  ('compat/binder/binderd.cc',b'if (accepted && !thread->pending_buffer_claimed) return -EINVAL;',
   b'if (false && !thread->pending_buffer_claimed) return -EINVAL;'),
 ]
 cases+=binder_cases+[
  ('tools/net-tcp-priority/qualified/binder-output-source.json',b'"native_runtime_approval": false',b'"native_runtime_approval": true'),
  ('tools/net-tcp-priority/qualified/binder-output-source.patch',b'@@',b'@x'),
 ]
 for name,before,after in cases:
  target=ROOT/name
  assert before in original(target),name
  def changed(path):
   raw=original(path)
   return raw.replace(before,after,1) if path==target else raw
  # A refreshed new-file hash alone cannot authorize property or memfd lease
  # behavior changes: the pinned reverse transition and original OFD receipt
  # must reject them too.
  lease=name in MEMFD_LEASE_PATHS or name==MEMFD_LEASE_PATCH
  for repin in (False,True) if name=='compat/posix/src/system_properties.cc' or lease else (False,):
   pins={'GLES_PROPERTY_SHA256':GLES_PROPERTY_SHA256,'MEMFD_LEASE_QUALIFICATION_SHA256':MEMFD_LEASE_QUALIFICATION_SHA256}
   reads=changed
   # The current file's pin is GLES_PROPERTY_SHA256: refreshing it must leave the
   # reverse transitions (#421's, then NATIVE-13's) to reject the change.
   if repin and not lease:pins['GLES_PROPERTY_SHA256']=hashlib.sha256(changed(target)).hexdigest()
   if repin and lease:
    receipt=memfd_lease_repin(name,changed(target))
    pins['MEMFD_LEASE_QUALIFICATION_SHA256']=hashlib.sha256(receipt).hexdigest()
    reads=lambda path,receipt=receipt,changed=changed:receipt if path==ROOT/MEMFD_LEASE_QUALIFICATION else changed(path)
    repinned_memfd_lease+=1
   rejected=None
   with patch.object(Path,'read_bytes',reads), patch.dict(globals(),pins):
    try:check()
    except (AssertionError,subprocess.CalledProcessError) as error:rejected=error
   assert rejected is not None,'unqualified mutation accepted: '+name+' repin='+str(repin)
   # A repinned receipt passes its own digest checks, so the rejection must
   # come from the reverse transition, not from the stale pin.
   if repin and lease:
    message=str(rejected)
    assert 'qualification changed' not in message and 'transition patch changed' not in message and message!=name,(name,message)
 # Exercise each original leaf at its exact normalized input, in addition
 # to the complete-chain mutations above. Repinning an outer-stage digest must
 # not hide the failure in a different stage before the intended guard executes.
 line_current=current_stdio_line_inputs()
 repinned_composed=0
 for name,before,after in STDIO_LINE_NEGATIVE_CASES:
  if name not in COMPOSED_STDIO_PATHS:continue
  changed_source=line_current[name].replace(before,after,1)
  assert changed_source!=line_current[name],name
  pins=dict(COMPOSED_STDIO_SHA256);pins[name]=hashlib.sha256(changed_source).hexdigest()
  rejected=None
  with patch.dict(globals(),COMPOSED_STDIO_SHA256=pins):
   try:preceding_composed_stdio_sources({**line_current,name:changed_source})
   except (AssertionError,subprocess.CalledProcessError) as error:rejected=error
  assert rejected is not None and str(rejected)!=name,'repinned composed line mutation accepted or rejected by stale pin: '+name
  repinned_composed+=1
 print('COMPOSED_STDIO_REPINNED_CONTROLS_PASS cases='+str(repinned_composed))
 scan_path=COMPOSED_SCAN_PATHS[0]
 scan_current=original(ROOT/scan_path)
 historical_source=subprocess.check_output(['git','-C',str(ROOT),'show',COMPOSED_SCAN_PRIOR_FEATURE+':'+scan_path])
 manifest=ROOT/'tools/net-tcp-priority/qualified/stdio-scan-source.json'
 for name,before,after in STDIO_SCAN_NEGATIVE_CASES[:4]:
  assert name==scan_path and scan_current.count(before)==historical_source.count(before)==1
  changed=scan_current.replace(before,after,1)
  pins={scan_path:hashlib.sha256(changed).hexdigest()}
  rejected=None
  with patch.dict(globals(),COMPOSED_SCAN_SHA256=pins):
   try:preceding_composed_scan_sources({scan_path:changed})
   except (AssertionError,subprocess.CalledProcessError) as error:rejected=error
  assert rejected is not None and str(rejected)!=name,'repinned composed scanner mutation accepted or rejected by stale pin: '+before.decode()
  changed_historical=historical_source.replace(before,after,1)
  qualification=json.loads(original(manifest));qualification['source_sha256'][name]=hashlib.sha256(changed_historical).hexdigest()
  raw=(json.dumps(qualification,indent=2)+'\n').encode()
  rejected=None
  with patch.object(Path,'read_bytes',lambda path:raw if path==manifest else original(path)),patch.dict(globals(),STDIO_SCAN_QUALIFICATION_SHA256=hashlib.sha256(raw).hexdigest()):
   try:preceding_stdio_scan_source(changed_historical)
   except (AssertionError,subprocess.CalledProcessError) as error:rejected=error
  assert rejected is not None and str(rejected)!=name,'repinned historical scanner mutation accepted or rejected by stale pin: '+before.decode()
 qualification=json.loads(original(manifest));qualification['native_runtime_approval']=True
 raw=(json.dumps(qualification,indent=2)+'\n').encode();rejected=False
 with patch.object(Path,'read_bytes',lambda path:raw if path==manifest else original(path)),patch.dict(globals(),STDIO_SCAN_QUALIFICATION_SHA256=hashlib.sha256(raw).hexdigest()):
  try:preceding_stdio_scan_source(historical_source)
  except (AssertionError,subprocess.CalledProcessError):rejected=True
 assert rejected,'repinned scanner runtime approval accepted'
 print('COMPOSED_SCAN_REPINNED_CONTROLS_PASS current=4 historical=4 runtime_approval=1')
 # Merely refreshing the new source hash must not admit changed parser,
 # destination-publication, capacity or unrelated unbounded-formatting bytes.
 # The exact reverse patch and published baseline independently reject them.
 target=ROOT/SNPRINTF_BOUNDS_SOURCE
 for name,before,after in SNPRINTF_BOUNDS_NEGATIVE_CASES[:-1]:
  assert ROOT/name==target and original(target).count(before)==1
  changed_source=original(target).replace(before,after,1)
  def repinned(path):return changed_source if path==target else original(path)
  rejected=None
  with patch.object(Path,'read_bytes',repinned), patch.dict(globals(),SNPRINTF_BOUNDS_SHA256=hashlib.sha256(changed_source).hexdigest()):
   try:preceding_snprintf_bounds_source()
   except (AssertionError,subprocess.CalledProcessError) as error:rejected=error
  assert rejected is not None and str(rejected)!=name,'repinned snprintf mutation accepted or rejected by stale pin: '+before.decode()
 print('SNPRINTF_BOUNDS_REPINNED_CONTROLS_PASS cases=5')
 # Fresh source/manifest digests alone cannot authorize a changed broker:
 # the reversible patch and exact original OFD bytes must still agree.
 target=ROOT/'compat/binder/binderd.cc'
 manifest=ROOT/'tools/net-tcp-priority/qualified/binder-output-source.json'
 for name,before,after in binder_cases:
  assert ROOT/name==target and original(target).count(before)==1
  changed_source=original(target).replace(before,after,1)
  qualification=json.loads(original(manifest))
  qualification['source_sha256'][name]=hashlib.sha256(changed_source).hexdigest()
  changed_manifest=(json.dumps(qualification,indent=2)+'\n').encode()
  def repinned(path):
   return changed_source if path==target else changed_manifest if path==manifest else original(path)
  rejected=False
  with patch.object(Path,'read_bytes',repinned), patch.dict(globals(),BINDER_OUTPUT_QUALIFICATION_SHA256=hashlib.sha256(changed_manifest).hexdigest()):
   try:check()
   except (AssertionError,subprocess.CalledProcessError):rejected=True
  assert rejected,'repinned Binder output mutation accepted: '+before.decode()
 qualification=json.loads(original(manifest))
 qualification['native_runtime_approval']=True
 changed_manifest=(json.dumps(qualification,indent=2)+'\n').encode()
 def elevated(path):return changed_manifest if path==manifest else original(path)
 rejected=False
 with patch.object(Path,'read_bytes',elevated), patch.dict(globals(),BINDER_OUTPUT_QUALIFICATION_SHA256=hashlib.sha256(changed_manifest).hexdigest()):
  try:check()
  except (AssertionError,subprocess.CalledProcessError):rejected=True
 assert rejected,'repinned Binder output runtime approval accepted'
 # A changed modern source hash cannot admit a modified output operation or
 # unrelated main admission code: the same original patch must still restore
 # the exact published main endpoint after the historical receipt is checked.
 composed_cases=binder_cases+[
  ('compat/binder/binderd.cc',b'if (g_sandbox && ClientIsRestricted(pipe)) {',
   b'if (false && ClientIsRestricted(pipe)) {'),
  ('compat/binder/binderd.cc',b'if (uid < 10000 || !known || actual != pid) {',
   b'if (uid < 10000 || !known) {'),
 ]
 for name,before,after in composed_cases:
  assert ROOT/name==target and original(target).count(before)==1
  altered=original(target).replace(before,after,1)
  def changed_current(path):return altered if path==target else original(path)
  rejected=False
  with patch.object(Path,'read_bytes',changed_current), patch.dict(globals(),COMPOSED_BINDER_OUTPUT_SHA256=hashlib.sha256(altered).hexdigest()):
   try:check()
   except (AssertionError,subprocess.CalledProcessError):rejected=True
  assert rejected,'repinned composed Binder mutation accepted: '+before.decode()
 print('TCP_SELECTED_TRANSITION_NEGATIVE_CONTROLS_PASS cases='+str(len(cases))+' repinned_property_controls=5 repinned_memfd_lease_controls='+str(repinned_memfd_lease)+' repinned_binder_output_controls=6 repinned_composed_binder_controls='+str(len(composed_cases)))
if __name__=='__main__':
 import sys
 check()
 mapped_path_negative_controls()
 private_maps_negative_controls()
 if '--selftest' in sys.argv:
  storage_policy_negative_controls()
  transition_negative_controls()
  import runpy
  runpy.run_path(str(ROOT/'tools/net-tcp-priority/test-shared-stdio-policy.py'),run_name='__main__')
  runpy.run_path(str(ROOT/'tools/net-tcp-priority/test-memrchr-policy.py'),run_name='__main__')
  runpy.run_path(str(ROOT/'tools/net-tcp-priority/test-tsf-metadata-policy.py'),run_name='__main__')
  runpy.run_path(str(ROOT/'tools/net-tcp-priority/test-scandir-policy.py'),run_name='__main__')

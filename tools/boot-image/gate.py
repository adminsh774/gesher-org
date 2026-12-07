#!/usr/bin/env python3
"""arm64 boot-image CI gate (F25).

The Windows dex2oat cross-compiles the macOS arm64 boot image.  "dex2oat
exited 0" proves nothing about the image: a 4 KiB-aligned oat will not map on
a 16 KiB Mac, a host-flavoured feature set can SIGILL on older Apple silicon,
class initialisation can bake Windows state into the image, and a missing
codegen backend can silently emit the wrong ISA.  This gate runs where the
image is built and fails the job on any of those.  Python 3, stdlib only.

  python tools/boot-image/gate.py --image-dir boot-image/framework/arm64 \
      --jars-dir dist --oatdump dist/oatdump.exe \
      --compare-classes boot-image/framework/x86_64 \
      --compare-dir boot-image-b/framework/arm64

Exit 0 = pass.  A failed check prints "GATE FAIL: <check>: <detail>" and
exits 1 (checks run in the order a..h below and stop at the first failure).
Before a..h, the gate verifies MANIFEST.json (size + sha256 per file): the
header checks read headers only, so byte integrity comes from the manifest
or nowhere.  Disassembly samples every oat and the string scan reads every
image, not just the primary chunk.

Format facts are hardcoded from ART android-16.0.0_r4 (aosp.lock's tag):
  runtime/oat/oat.h        OatHeader: kOatMagic "oat\\n", kOatVersion "265",
                           18 packed u32-sized fields, then the key/value store
  runtime/oat/image.h      ImageHeader: kImageMagic "art\\n", kImageVersion "118"
  runtime/vdex_file.h      kVdexMagic "vdex", kVdexVersion "027", 4 sections
  runtime/gc/space/image_space.cc ValidateBootImageChecksum (chain rules)
  runtime/arch/arm64/instruction_set_features_arm64.{h,cc} (bitmap, strings)
Where r4 differs from the F25 letter, the check is adapted and says so below
(NOT silently dropped):
  b. The oat header stores the instruction-set features as a BITMAP
     (instruction_set_features_bitmap_), not a string.  --expect-features is a
     feature string ("default", or e.g. "a53,crc,-lse,-fp16,-dotprod,-sve");
     the gate resolves it to the bitmap (default = variant "default" =
     a53+crc) and also compares the string oatdump prints for the header.
     OatHeader has no pointer_size field; pointer size is the ImageHeader's.
     There is no "dex2oat-host" key and no "pic" key at r4 (provenance is the
     dex2oat-cmdline key, which --avoid-storing-invocation leaves out); the
     gate checks the keys that exist: bootclasspath, bootclasspath-checksums,
     compiler-filter, debuggable, concurrent-copying.
  c. oat_data_end is the end of the unpadded oat data, so it is checked for
     order, not alignment.  The r4 ImageHeader constructor
     (runtime/oat/image.cc:73-79) aligns image_begin and oat_file_begin to
     kElfSegmentAlignment (16 KiB here) but oat_data_begin only to
     alignof(OatHeader) -- OatHeader is PACKED(4), so 4 bytes; real dex2oat
     output puts the oat header at oat_file_begin + ELF header/program
     header size (CI 253: boot.art oat_data_begin=0x60540658).  oat_file_end
     carries no alignment requirement at r4, only order.  The gate mirrors
     the constructor exactly.  "oat_checksum == the oat file's checksum" compares the
     image header's oat_checksum with the checksum stored in the paired oat's
     header (what ImageSpace validates at load); dex2oat computes it.
     Boot image checksum chain: ImageSpace XORs the image_checksum of the
     first image of every preceding chunk; boot_image_size is the sum of
     their image_reservation_size.
  f. oatdump r4 has no interned-strings dump; the string scan reads the text
     of `oatdump --image=...` (String objects print their value) or a dump
     file passed with --strings-dump.
"""
import argparse
import hashlib
import json
import os
import re
import struct
import subprocess
import sys
import zipfile

PAGE = 16384
EM_AARCH64 = 183
OAT_MAGIC = b'oat\n'
OAT_VERSION = b'265\0'          # runtime/oat/oat.h kOatVersion at r4
IMAGE_MAGIC = b'art\n'
IMAGE_VERSION = b'118\0'        # runtime/oat/image.cc kImageVersion at r4
VDEX_MAGIC = b'vdex'
VDEX_VERSION = b'027\0'         # runtime/vdex_file.h kVdexVersion at r4
ISA_ARM64 = 2                   # libartbase/arch/instruction_set.h enum class InstructionSet
EMPTY_MULTIDEX_CHECKSUM = 1     # DexFileLoader::kEmptyMultiDexChecksum
NON_DETERMINISTIC_PAD = {b'dex2oat-cmdline': 2048, b'apex-versions': 1024}

# Arm64InstructionSetFeatures::AsBitmap
FEATURE_BITS = {'a53': 1, 'crc': 2, 'lse': 4, 'fp16': 8, 'dotprod': 16, 'sve': 32}
# variant "default": needs the a53 fix and has crc (FromVariant lists), nothing else.
DEFAULT_BITMAP = FEATURE_BITS['a53'] | FEATURE_BITS['crc']
FEATURE_ORDER = ['a53', 'crc', 'lse', 'fp16', 'dotprod', 'sve']

# image chunks: (oat/image stem of the first image, jars, expected compiler filter)
DEFAULT_JARS = ['core-oj', 'core-libart', 'core-icu4j', 'framework', 'gesher-app']
DEFAULT_CHUNKS = [3, 1, 1]      # jars per chunk: primary, framework, gesher-app
CHUNK_STEMS = ['boot', 'boot-framework', 'boot-gesher-app']
DEFAULT_FILTERS = ['speed-profile', 'speed-profile', 'speed']

BAD_STRING_PATTERNS = [
    ('Windows drive path', re.compile(r'(?<![^\s"\x27\(\[{\=;,:\-])[A-Za-z]:\\')),
    # Extension, not substring: ".Executor" (java.util.concurrent) is
    # not host state (CI #275).
    ('".exe"', re.compile(r'\.exe(?![A-Za-z0-9_.\-])', re.I)),
    ('"windows"', re.compile(r'\bwindows(?:_nt|10|11)?\b', re.I)),
    ('"x86_64"', re.compile(r'(?:[/=\-])x86_64|x86_64(?:/|\.(?:oat|art|so|vdex|jar|dex))|x86_64-(?:linux|gnu|android|pc|apple|mingw|msvc)|x86_64(?=[:\)\]])|\\x86_64\\', re.I)),
]
HOST_ARCH_NAMES = {'amd64', 'x86_64', 'x86', 'i386', 'i686', 'arm64', 'aarch64'}
HOST_OS_NAMES = {'windows', 'windows 10', 'windows 11', 'win32', 'linux', 'mac os x', 'macos', 'darwin'}
# Synonyms name the same platform; host contamination shows as a
# different platform (amd64/windows), not as the synonym spelling.
ARCH_SYNONYMS = {'aarch64': 'arm64', 'arm64': 'aarch64'}
OS_SYNONYMS = {'mac os x': {'macos', 'darwin'}, 'macos': {'mac os x', 'darwin'},
               'darwin': {'mac os x', 'macos'}}


class GateFail(Exception):
    def __init__(self, check, detail):
        super().__init__('%s: %s' % (check, detail))
        self.check = check
        self.detail = detail


def fail(check, detail):
    raise GateFail(check, detail)


def u(fmt, data, off):
    return struct.unpack_from('<' + fmt, data, off)


# ---------------------------------------------------------------- inputs

def feature_string_to_bitmap(spec):
    """"default" or a comma list ("a53,crc,-lse,..."); features not named keep the
    default baseline, as AddFeaturesFromString applies them on top of the variant."""
    bits = DEFAULT_BITMAP
    spec = spec.strip()
    if spec == 'default':
        return bits
    for feat in spec.split(','):
        feat = feat.strip()
        name = feat.lstrip('-')
        if name not in FEATURE_BITS:
            fail('features', 'unknown feature %r in --expect-features %r' % (feat, spec))
        if feat.startswith('-'):
            bits &= ~FEATURE_BITS[name]
        else:
            bits |= FEATURE_BITS[name]
    return bits


def bitmap_to_feature_string(bits):
    """Arm64InstructionSetFeatures::GetFeatureString."""
    return ','.join(('' if bits & FEATURE_BITS[n] else '-') + n for n in FEATURE_ORDER)


def jar_dex_crcs(path):
    """Per-dex zip CRC32 (DexFileLoader::GetMultiDexChecksums), classes.dex,
    classes2.dex ... in order; a raw .dex uses the header checksum."""
    with open(path, 'rb') as f:
        head = f.read(8)
    if head[:4] == b'dex\n':
        with open(path, 'rb') as f:
            return [struct.unpack_from('<I', f.read(12), 8)[0]]
    with zipfile.ZipFile(path) as z:
        names = [i for i in z.infolist() if re.fullmatch(r'classes\d*\.dex', i.filename)]
        def key(i):
            m = re.fullmatch(r'classes(\d*)\.dex', i.filename)
            return int(m.group(1)) if m.group(1) else 1
        names.sort(key=key)
        if not names:
            fail('jars', '%s holds no classes*.dex' % path)
        return [i.CRC for i in names]


def multidex_checksum(crcs):
    c = EMPTY_MULTIDEX_CHECKSUM
    for x in crcs:
        c ^= x
    return c


def _uleb128(data, off):
    result = 0
    shift = 0
    while True:
        b = data[off]
        off += 1
        result |= (b & 0x7F) << shift
        if not b & 0x80:
            return result, off
        shift += 7


def _mutf8_decode(raw):
    out = []
    i = 0
    while i < len(raw):
        b = raw[i]
        if b < 0x80:
            out.append(chr(b))
            i += 1
        elif b & 0xE0 == 0xC0:
            out.append(chr(((b & 0x1F) << 6) | (raw[i + 1] & 0x3F)))
            i += 2
        else:
            out.append(chr(((b & 0x0F) << 12) | ((raw[i + 1] & 0x3F) << 6) | (raw[i + 2] & 0x3F)))
            i += 3
    s = ''.join(out)
    return s.encode('utf-16-le', 'surrogatepass').decode('utf-16-le', 'replace')


def dex_string_constants(jars_dir):
    """Exact string-constant values of every classes*.dex in the input jars.

    The strings scan subtracts these: a dump string explainable by input
    dex is product content by design, whatever it mentions. Host state is
    what remains unexplained."""
    values = set()
    for name in sorted(os.listdir(jars_dir)):
        if not name.endswith('.jar'):
            continue
        try:
            zf = zipfile.ZipFile(os.path.join(jars_dir, name))
        except zipfile.BadZipFile:
            fail('strings', 'input jar %s is not a readable zip' % name)
        with zf as z:
            for info in z.infolist():
                if not re.fullmatch(r'classes\d*\.dex', info.filename):
                    continue
                try:
                    data = z.read(info.filename)
                except (zipfile.BadZipFile, RuntimeError) as e:
                    fail('strings', 'dex %s in %s does not parse: unreadable entry (%s)' % (info.filename, name, e))
                if data[:4] != b'dex\n' or len(data) < 0x40:
                    fail('strings', 'dex %s in %s does not parse: bad magic or truncated header' % (info.filename, name))
                if struct.unpack_from('<I', data, 0x20)[0] != len(data):
                    fail('strings', 'dex %s in %s does not parse: header file_size mismatch' % (info.filename, name))
                try:
                    size, off = struct.unpack_from('<II', data, 0x38)
                    if off + 4 * size > len(data):
                        raise ValueError('string_ids table out of bounds')
                    for i in range(size):
                        soff = struct.unpack_from('<I', data, off + 4 * i)[0]
                        if soff >= len(data):
                            raise ValueError('string offset out of bounds')
                        _, p = _uleb128(data, soff)
                        end = data.index(b'\x00', p)
                        values.add(_mutf8_decode(data[p:end]))
                except (struct.error, IndexError, ValueError) as e:
                    fail('strings', 'dex %s in %s does not parse: %s' % (info.filename, name, e))
    return values


def _unescape_dump_value(v):
    def rep(m):
        e = m.group(1)
        if e == 'n':
            return '\n'
        if e == 't':
            return '\t'
        if e == 'r':
            return '\r'
        if e == '0':
            return '\x00'
        if e == '"':
            return '"'
        if e == '\\':
            return '\\'
        if e.startswith('u') or e.startswith('x'):
            try:
                return chr(int(e[1:], 16))
            except ValueError:
                return m.group(0)
        return m.group(0)
    return re.sub(r'\\(u[0-9a-fA-F]{4}|x[0-9a-fA-F]{2}|.)', rep, v).encode('utf-16-le', 'surrogatepass').decode('utf-16-le', 'replace')


class Elf:
    def __init__(self, path):
        self.path = path
        with open(path, 'rb') as f:
            self.data = f.read()
        d = self.data
        if len(d) < 64 or d[:4] != b'\x7fELF':
            fail('elf', '%s is not an ELF file' % path)
        if d[4] != 2 or d[5] != 1:
            fail('elf', '%s is not ELF64 little-endian (class=%d data=%d)' % (path, d[4], d[5]))
        self.machine = u('H', d, 18)[0]
        phoff, shoff = u('Q', d, 32)[0], u('Q', d, 40)[0]
        phentsize, phnum = u('HH', d, 54)
        shentsize, shnum = u('HH', d, 58)
        self.phdrs = []
        for i in range(phnum):
            o = phoff + i * phentsize
            p_type, p_flags = u('II', d, o)
            p_offset, p_vaddr, _p_paddr, p_filesz, p_memsz, p_align = u('QQQQQQ', d, o + 8)
            self.phdrs.append(dict(type=p_type, offset=p_offset, vaddr=p_vaddr, filesz=p_filesz,
                                   memsz=p_memsz, align=p_align))
        self.shdrs = []
        for i in range(shnum):
            o = shoff + i * shentsize
            name, typ = u('II', d, o)
            _flags, addr, off, size = u('QQQQ', d, o + 8)
            link, _info = u('II', d, o + 40)
            self.shdrs.append(dict(type=typ, addr=addr, offset=off, size=size, link=link))

    def symbol(self, wanted):
        for sh in self.shdrs:
            if sh['type'] not in (2, 11):       # SHT_SYMTAB, SHT_DYNSYM
                continue
            strtab = self.shdrs[sh['link']]
            for o in range(sh['offset'], sh['offset'] + sh['size'], 24):
                name_off = u('I', self.data, o)[0]
                start = strtab['offset'] + name_off
                end = self.data.index(b'\0', start)
                if self.data[start:end] == wanted:
                    return u('Q', self.data, o + 8)[0]
        return None

    def vaddr_to_offset(self, vaddr):
        for p in self.phdrs:
            if p['type'] == 1 and p['vaddr'] <= vaddr < p['vaddr'] + max(p['filesz'], 1):
                return vaddr - p['vaddr'] + p['offset']
        return None


class OatFile:
    def __init__(self, path):
        self.path = path
        self.name = os.path.basename(path)
        self.elf = Elf(path)
        addr = self.elf.symbol(b'oatdata')
        if addr is None:
            fail('oat', '%s has no oatdata symbol' % self.name)
        off = self.elf.vaddr_to_offset(addr)
        if off is None:
            fail('oat', '%s: oatdata address 0x%x is in no PT_LOAD' % (self.name, addr))
        self.header_offset = off
        d = self.elf.data
        if d[off:off + 4] != OAT_MAGIC:
            fail('oat', '%s: oat magic %r, expected %r' % (self.name, d[off:off + 4], OAT_MAGIC))
        self.version = d[off + 4:off + 8]
        (self.checksum, self.isa, self.features, self.dex_count, self.oat_dex_files_offset,
         self.bcp_bss_info_offset, self.base_oat_offset, self.executable_offset,
         self.jni_dlsym, self.jni_dlsym_critical, self.generic_jni, self.imt_conflict,
         self.resolution, self.to_interpreter, self.nterp, kv_size) = u('16I', d, off + 8)
        kv_start = off + 72
        if kv_start + kv_size > len(d):
            fail('oat', '%s: key/value store (%d bytes) runs past the file' % (self.name, kv_size))
        self.kv = {}
        p, end = kv_start, kv_start + kv_size
        while p < end:
            ke = d.index(b'\0', p)
            key = d[p:ke]
            vs = ke + 1
            ve = d.index(b'\0', vs)
            self.kv[key.decode('latin-1')] = d[vs:ve].decode('latin-1')
            pad = NON_DETERMINISTIC_PAD.get(key)
            p = vs + pad + 1 if pad else ve + 1


class ImageFile:
    def __init__(self, path):
        self.path = path
        self.name = os.path.basename(path)
        with open(path, 'rb') as f:
            d = f.read(72)
        if len(d) < 72:
            fail('image', '%s is too short for an ImageHeader' % self.name)
        self.magic, self.version = d[:4], d[4:8]
        (self.reservation, self.components, self.image_begin, self.image_size, self.image_checksum,
         self.oat_checksum, self.oat_file_begin, self.oat_data_begin, self.oat_data_end,
         self.oat_file_end, self.boot_begin, self.boot_size, self.boot_components,
         self.boot_checksum, self.image_roots, self.pointer_size) = u('16I', d, 8)


class Vdex:
    def __init__(self, path):
        self.name = os.path.basename(path)
        with open(path, 'rb') as f:
            d = f.read()
        if len(d) < 12:
            fail('vdex', '%s is too short' % self.name)
        self.magic, self.version = d[:4], d[4:8]
        nsec = u('I', d, 8)[0]
        self.checksums = []
        if self.magic == VDEX_MAGIC and nsec >= 1 and len(d) >= 12 + nsec * 12:
            kind, off, size = u('III', d, 12)           # kChecksumSection == 0
            if kind == 0 and off + size <= len(d):
                self.checksums = list(struct.unpack_from('<%dI' % (size // 4), d, off))
        self.sections = nsec


# ---------------------------------------------------------------- oatdump

def _cap(text):
    # Failure evidence: keep head and tail so the actual error line
    # survives (a 400-char tail hid it in CI #268).
    if len(text) <= 2000:
        return text
    return text[:1000] + '\n...[truncated]...\n' + text[-1000:]


def run_oatdump(args, extra, cwd=None, env_extra=None):
    # A script oatdump (the test suite's fake, or a wrapper) cannot be
    # exec'd directly on Windows (WinError 193: no shebang support), so
    # run .py oatdumps through this interpreter. A real oatdump binary
    # (oatdump.exe) is unaffected.
    oat = args.oatdump
    if cwd and not os.path.isabs(oat):
        # A relative oatdump path must still resolve from the
        # caller's cwd, not from the staging dir.
        oat = os.path.abspath(oat)
    cmd = [oat, '--instruction-set=arm64'] + extra
    if args.oatdump.lower().endswith('.py'):
        cmd = [sys.executable] + cmd
    try:
        env = None
        if env_extra:
            env = dict(os.environ)
            env.update(env_extra)
        r = subprocess.run(cmd, capture_output=True, text=True, errors='replace', timeout=args.oatdump_timeout, cwd=cwd, env=env)
    except (OSError, subprocess.TimeoutExpired) as e:
        fail('oatdump', 'cannot run %s: %s' % (' '.join(cmd[:3]), e))
    return r, cmd


# ---------------------------------------------------------------- checks

class Layout:
    """Which files the image dir must hold, from the chunk plan."""

    def __init__(self, args):
        self.jars = args.jars
        self.chunks = []
        pos = 0
        for stem, n, flt in zip(CHUNK_STEMS, args.chunks, args.filters):
            jars = self.jars[pos:pos + n]
            images = []
            for i, jar in enumerate(jars):
                images.append(stem if i == 0 else 'boot-%s' % jar)
            self.chunks.append(dict(stem=stem, jars=jars, images=images, first_jar=pos, filter=flt,
                                    bcp=self.jars[:pos + n], prior=pos))
            pos += n
        self.all_files = sorted('%s.%s' % (img, ext) for c in self.chunks for img in c['images']
                                for ext in ('art', 'oat', 'vdex'))


def check_files(args, lay):
    d = args.image_dir
    for name in lay.all_files:
        if not os.path.isfile(os.path.join(d, name)):
            fail('files', 'missing %s in %s' % (name, d))


def check_manifest(args, lay):
    """Byte integrity: the header checks read headers only, so a truncated
    tail or a bit-flip in a code section passes them (every checksum
    comparison below is stored-vs-stored).  MANIFEST.json (written by
    write-manifest.py earlier in the job) records size + sha256 per file;
    verify every listed file against it, and require every layout file to
    be listed.  A missing manifest fails: without it there is no byte
    evidence at all."""
    path = os.path.join(args.image_dir, 'MANIFEST.json')
    if not os.path.isfile(path):
        fail('manifest', 'MANIFEST.json missing from %s (write-manifest.py runs before the gate)' % args.image_dir)
    try:
        with open(path, encoding='utf-8') as f:
            doc = json.load(f)
    except (OSError, ValueError) as e:
        fail('manifest', 'cannot read MANIFEST.json: %s' % e)
    files = doc.get('files')
    if not isinstance(files, dict) or not files:
        fail('manifest', 'MANIFEST.json lists no files')
    for name in lay.all_files:
        if name not in files:
            fail('manifest', 'MANIFEST.json does not list %s' % name)
    for name, meta in sorted(files.items()):
        p = os.path.join(args.image_dir, name)
        if not os.path.isfile(p):
            fail('manifest', 'MANIFEST.json lists %s but it is missing' % name)
        if not isinstance(meta, dict):
            fail('manifest', 'MANIFEST.json entry for %s is not an object' % name)
        size = os.path.getsize(p)
        if meta.get('size') != size:
            fail('manifest', '%s: size %d != MANIFEST.json %r (truncated or stale artifact)' % (name, size, meta.get('size')))
        digest = sha256(p)
        if meta.get('sha256') != digest:
            fail('manifest', '%s: sha256 %s != MANIFEST.json %s (corrupt bytes)' % (name, digest[:16], str(meta.get('sha256'))[:16]))
    return len(files)


def check_elf(args, lay, oats):
    for name in lay.all_files:
        if not name.endswith('.oat'):
            continue
        oat = oats[name]
        e = oat.elf
        if e.machine != EM_AARCH64:
            fail('elf', '%s: e_machine=%d, expected %d (EM_AARCH64): wrong ISA' % (name, e.machine, EM_AARCH64))
        loads = [p for p in e.phdrs if p['type'] == 1]
        if not loads:
            fail('elf', '%s has no PT_LOAD segment' % name)
        for i, p in enumerate(loads):
            if p['align'] != PAGE:
                fail('elf', '%s: PT_LOAD[%d] p_align=%d, expected %d' % (name, i, p['align'], PAGE))
            if p['offset'] % PAGE:
                fail('elf', '%s: PT_LOAD[%d] p_offset=0x%x is not %d-aligned' % (name, i, p['offset'], PAGE))
            if p['vaddr'] % PAGE:
                fail('elf', '%s: PT_LOAD[%d] p_vaddr=0x%x is not %d-aligned' % (name, i, p['vaddr'], PAGE))


def check_oat_headers(args, lay, oats, jar_crcs):
    want_bitmap = feature_string_to_bitmap(args.expect_features)
    for ci, c in enumerate(lay.chunks):
        for i, (img, jar) in enumerate(zip(c['images'], c['jars'])):
            name = img + '.oat'
            oat = oats[name]
            if oat.version != OAT_VERSION:
                fail('oat-header', '%s: version %r, expected %r' % (name, oat.version, OAT_VERSION))
            if oat.isa != ISA_ARM64:
                fail('oat-header', '%s: instruction_set=%d, expected %d (arm64)' % (name, oat.isa, ISA_ARM64))
            if oat.features != want_bitmap:
                fail('oat-header', '%s: instruction_set_features bitmap 0x%x (%s) != expected 0x%x (%s) for --expect-features %s'
                     % (name, oat.features, bitmap_to_feature_string(oat.features), want_bitmap,
                        bitmap_to_feature_string(want_bitmap), args.expect_features))
            # The oat holds every dex file of its jar; multidex jars
            # (framework.jar: classes.dex..classes5.dex) legitimately
            # give dex_file_count > 1 (CI 235: boot-framework.oat
            # dex_file_count=5). Expect exactly the jar's dex count.
            if oat.dex_count != len(jar_crcs[jar]):
                fail('oat-header', '%s: dex_file_count=%d, expected %d (%s.jar dex files)'
                     % (name, oat.dex_count, len(jar_crcs[jar]), jar))
            if oat.base_oat_offset != oat.header_offset:
                fail('oat-header', '%s: base_oat_offset=0x%x but oatdata is at file offset 0x%x'
                     % (name, oat.base_oat_offset, oat.header_offset))
            # dex2oat stamps the key/value store on the chunk's primary oat
            # only (dex2oat.cc:1715; CI 230, job 144571411119: boot.oat
            # carried the full store, boot-core-libart.oat had no store at
            # all). The store's bootclasspath is the chunk's own jars on
            # chunk 0 (dex2oat.cc:1619-1622) and the dependency -- the
            # prior chunks' jars -- on extension primaries
            # (dex2oat.cc:1623-1641); the runtime requires both BCP keys
            # empty on secondaries (image_space.cc:2943-2979). So the
            # primary must carry bootclasspath exactly, and a secondary
            # must not carry it at all.
            primary = (i == 0)
            def kv_check(key, want, suffix=''):
                got = oat.kv.get(key)
                if got is None and not primary:
                    return
                if got != want:
                    fail('oat-header', '%s: %s=%r, expected %r%s' % (name, key, got, want, suffix))
            if primary:
                want_bcp = c['bcp'] if ci == 0 else c['bcp'][:c['prior']]
                kv_check('bootclasspath', ':'.join(j + '.jar' for j in want_bcp))
            elif oat.kv.get('bootclasspath') is not None:
                fail('oat-header', '%s: secondary oat carries bootclasspath=%r; dex2oat stamps no store on secondaries and the runtime requires the key empty'
                     % (name, oat.kv.get('bootclasspath')))
            kv_check('compiler-filter', c['filter'])
            for key, want in (('debuggable', args.expect_debuggable),
                              ('concurrent-copying', args.expect_concurrent_copying)):
                kv_check(key, want, ' (Mac runtime build)')
            if args.oat_checks_extra:
                pass


def parse_bcp_checksums(text):
    out = []
    for part in text.split(':'):
        m = re.fullmatch(r'i;(\d+)/([0-9a-f]{8})', part)
        if m:
            out.append(('i', int(m.group(1)), int(m.group(2), 16)))
            continue
        m = re.fullmatch(r'd/([0-9a-f]{8})', part)
        if m:
            out.append(('d', 0, int(m.group(1), 16)))
            continue
        fail('oat-header', 'unparseable bootclasspath-checksums entry %r in %r' % (part, text))
    return out


def check_image_headers(args, lay, oats, images, jar_crcs):
    first_headers = []         # first image of every chunk processed so far
    for ci, c in enumerate(lay.chunks):
        prior_comps = sum(len(p['jars']) for p in lay.chunks[:ci])
        for ii, img in enumerate(c['images']):
            name = img + '.art'
            h = images[name]
            if h.magic != IMAGE_MAGIC:
                fail('image-header', '%s: magic %r, expected %r' % (name, h.magic, IMAGE_MAGIC))
            if h.version != IMAGE_VERSION:
                fail('image-header', '%s: version %r, expected %r' % (name, h.version, IMAGE_VERSION))
            if h.pointer_size != 8:
                fail('image-header', '%s: pointer_size=%d, expected 8' % (name, h.pointer_size))
            if h.image_begin >= 1 << 32 or h.image_begin % PAGE:
                fail('image-header', '%s: image_begin=0x%x must be below 4 GiB and %d-aligned' % (name, h.image_begin, PAGE))
            if h.image_size == 0:
                fail('image-header', '%s: image_size=0' % name)
            first = ii == 0
            want_comps = len(c['jars']) if first else 0
            if h.components != want_comps:
                fail('image-header', '%s: component_count=%d, expected %d' % (name, h.components, want_comps))
            if first:
                if h.reservation == 0 or h.reservation % PAGE:
                    fail('image-header', '%s: image_reservation_size=0x%x must be non-zero and %d-aligned'
                         % (name, h.reservation, PAGE))
            elif h.reservation != 0:
                fail('image-header', '%s: secondary image has image_reservation_size=0x%x, expected 0' % (name, h.reservation))
            if h.oat_file_begin % PAGE:
                fail('image-header', '%s: oat_file_begin=0x%x is not %d-aligned' % (name, h.oat_file_begin, PAGE))
            if h.oat_data_begin % 4:
                fail('image-header', '%s: oat_data_begin=0x%x is not alignof(OatHeader)-aligned' % (name, h.oat_data_begin))
            if not (h.oat_file_begin <= h.oat_data_begin <= h.oat_data_end <= h.oat_file_end):
                fail('image-header', '%s: oat addresses out of order: file_begin=0x%x data_begin=0x%x data_end=0x%x file_end=0x%x'
                     % (name, h.oat_file_begin, h.oat_data_begin, h.oat_data_end, h.oat_file_end))
            oat = oats[img + '.oat']
            if h.oat_checksum != oat.checksum:
                fail('image-header', '%s: oat_checksum=0x%08x != %s header checksum 0x%08x'
                     % (name, h.oat_checksum, img + '.oat', oat.checksum))
            if first:
                if ci == 0:
                    expect = (0, 0, 0, 0)
                else:
                    pri = images[lay.chunks[0]['images'][0] + '.art']
                    chk = 0
                    for f in first_headers:
                        chk ^= f.image_checksum
                    expect = (pri.image_begin, sum(f.reservation for f in first_headers), prior_comps, chk)
                got = (h.boot_begin, h.boot_size, h.boot_components, h.boot_checksum)
                if got != expect:
                    fail('image-header', '%s: boot image chain (begin,size,components,checksum)=(0x%x,0x%x,%d,0x%08x), expected (0x%x,0x%x,%d,0x%08x)'
                         % ((name,) + got + expect))
                if ci > 0:
                    prev = first_headers[-1]
                    if h.image_begin < prev.image_begin + prev.reservation:
                        fail('image-header', '%s: image_begin=0x%x overlaps the previous chunk (ends 0x%x)'
                             % (name, h.image_begin, prev.image_begin + prev.reservation))
        first_headers.append(images[c['images'][0] + '.art'])
    # Oat key bootclasspath-checksums: r4 stamps it only on extension
    # primaries (dex2oat.cc:1623-1641), as i-entries for the prior
    # chunks only; the chunk-0 branch stamps no such key
    # (dex2oat.cc:1619-1622) and the runtime never reads one there
    # (a primary with empty dependencies is checked on bootclasspath
    # alone, image_space.cc:2943-2979), while secondaries must carry
    # both BCP keys empty. A d-entry after the i-entries fails the
    # runtime's own verification (image_space.cc:3722-3724), so the
    # chunk's own jars must not appear here. CI 236's missing key on
    # a chunk-1 primary stays a real failure: extension primaries
    # are verified and an empty checksums string fails.
    first_headers = []
    for ci, c in enumerate(lay.chunks):
        for ii, img in enumerate(c['images']):
            oat = oats[img + '.oat']
            text = oat.kv.get('bootclasspath-checksums')
            if ci == 0 or ii > 0:
                if text is not None:
                    fail('oat-header', '%s: bootclasspath-checksums=%r on a %s oat; r4 stamps the key only on extension primaries'
                         % (oat.name, text, 'chunk-0 primary' if ci == 0 and ii == 0 else 'secondary'))
                continue
            if text is None:
                fail('oat-header', '%s: no bootclasspath-checksums key' % oat.name)
            entries = parse_bcp_checksums(text)
            want = []
            for pi, p in enumerate(lay.chunks[:ci]):
                want.append(('i', len(p['jars']), images[p['images'][0] + '.art'].image_checksum))
            if entries != want:
                fail('oat-header', '%s: bootclasspath-checksums %r != expected %r' % (oat.name, text, ':'.join(
                    'i;%d/%08x' % (n, v) if k == 'i' else 'd/%08x' % v for k, n, v in want)))


def check_vdex(args, lay, jar_crcs):
    for c in lay.chunks:
        for img, jar in zip(c['images'], c['jars']):
            v = Vdex(os.path.join(args.image_dir, img + '.vdex'))
            if v.magic != VDEX_MAGIC:
                fail('vdex', '%s: magic %r, expected %r' % (v.name, v.magic, VDEX_MAGIC))
            if v.version != VDEX_VERSION:
                fail('vdex', '%s: version %r, expected %r' % (v.name, v.version, VDEX_VERSION))
            if v.sections != 4:
                fail('vdex', '%s: %d sections, expected 4' % (v.name, v.sections))
            if v.checksums != jar_crcs[jar]:
                fail('vdex', '%s: embedded dex checksums %s != %s.jar dex checksums %s'
                     % (v.name, ['%08x' % x for x in v.checksums], jar, ['%08x' % x for x in jar_crcs[jar]]))


def check_oatdump_header(args, lay):
    """oatdump reads the header too: its feature string must be the pinned one."""
    want = bitmap_to_feature_string(feature_string_to_bitmap(args.expect_features))
    name = lay.chunks[0]['images'][0] + '.oat'
    r, cmd = run_oatdump(args, ['--oat-file=' + os.path.join(args.image_dir, name), '--header-only', '--no-disassemble'])
    if r.returncode != 0:
        fail('oatdump', 'header dump of %s exited %d: %s' % (name, r.returncode, _cap(r.stderr or r.stdout)))
    m = re.search(r'INSTRUCTION SET:\s*\n(\S+)', r.stdout)
    if not m or m.group(1) != 'Arm64':
        fail('oatdump', '%s: oatdump INSTRUCTION SET %r, expected Arm64' % (name, m and m.group(1)))
    m = re.search(r'INSTRUCTION SET FEATURES:\s*\n(\S+)', r.stdout)
    if not m or m.group(1) != want:
        fail('oatdump', '%s: oatdump INSTRUCTION SET FEATURES %r, expected %r' % (name, m and m.group(1), want))


CODE_RE = re.compile(r'CODE: (?:0x[0-9a-fA-F]+ )?\(code_offset=0x[0-9a-fA-F]+ size=(\d+)\)')
INSN_RE = re.compile(r'^\s*0x[0-9a-fA-F]+:\s+[0-9a-fA-F]{8}\s+\S+', re.M)

INSN_WORD_RE = re.compile(r'^\s*0x[0-9a-fA-F]+:\s+([0-9a-fA-F]{8})\b', re.M)


# Decoder scope (Britney fd216da6 condition): covered families are
# load/store unsigned-immediate, unscaled and pre/post-index forms,
# data-processing register (Rd/Rn/Rm) and immediate (Rd/Rn), and
# move-wide/PC-relative (Rd only). Out of scope: register-offset
# loads/stores, LDP/STP pairs, CBZ/CBNZ, BR/BLR, and Rt=19 forms
# (load/store checks test Rn==19 only, not Rt).
# Encounter mechanism: an out-of-scope instruction decodes as
# no-touch (a missed touch), never as a touch -- a false pass would
# require a covered form with register field 19, which out-of-scope
# forms cannot produce. The gate fails when no sampled method decodes
# a touch, so out-of-scope families can only cause a false fail
# (fail-closed for proving thread-register presence), never a
# false pass.
def word_touches_tr(w):
    """True if an AArch64 instruction word references x19/w19 (ART TR).

    Decodes register fields directly so the check works on hex-only
    oatdump output (CI oatdump links no disassembler and prints hex
    rows). Load/store unsigned-offset families with Rn==19 are the
    thread-register loads ART emits constantly; the generic field
    checks cover the remaining common formats.
    """
    rn = (w >> 5) & 0x1F
    rd = w & 0x1F
    rm = (w >> 16) & 0x1F
    if (w & 0x3F000000) == 0x39000000 and rn == 19:
        return True
    # LDR/STR (immediate, pre/post-index and unscaled): xx 111 0 00
    if (w & 0x3F200C00) in (0x38000400, 0x38000000, 0x38000C00) and rn == 19:
        return True
    if (w & 0x3F000000) == 0x18000000 and rd == 19:
        return True
    # Data-processing (register): Rd/Rn/Rm == 19 (all three are registers)
    if (w & 0x0E000000) == 0x0A000000:
        return 19 in (rd, rn, rm)
    # Move wide / PC-rel: Rd == 19 (checked before DP-immediate:
    # MOVZ x0,#0x13 has 19 in its immediate bits, not a register)
    if (w & 0x1F800000) == 0x12800000 or (w & 0x1F000000) == 0x10000000:
        return rd == 19
    # Data-processing (immediate): Rd/Rn are registers, Rm field is
    # immediate bits
    if (w & 0x1C000000) == 0x10000000:
        return 19 in (rd, rn)
    return False


def seg_touches_tr(seg):
    if re.search(r'\b[xw]19\b', seg):
        return True
    words = []
    for line in seg.splitlines():
        m = INSN_WORD_RE.search(line)
        if m:
            words.extend(re.findall(r'\b[0-9a-fA-F]{8}\b', line[m.start(1):]))
    return any(word_touches_tr(int(h, 16)) for h in words)

CLASS_RE = re.compile(r'^\d+: (L[^ ]+;) \(offset=0x[0-9a-fA-F]+\) \(type_idx=\d+\) \((\w+)\) \((\w+)\)', re.M)


def list_classes(args, oat_path):
    r, cmd = run_oatdump(args, ['--oat-file=' + oat_path, '--list-classes', '--no-disassemble', '--no-dump:vmap'])
    if r.returncode != 0:
        fail('classes', '%s --list-classes exited %d: %s' % (os.path.basename(oat_path), r.returncode, _cap(r.stderr or r.stdout)))
    found = CLASS_RE.findall(r.stdout)
    if not found:
        fail('classes', '%s --list-classes printed no classes' % os.path.basename(oat_path))
    return found


def sample_oat_disassembly(args, oat_path):
    """Sample compiled methods from one oat; returns (sampled, saw_tr)."""
    name = os.path.basename(oat_path)
    classes = [c for c in list_classes(args, oat_path) if c[2] in ('AllCompiled', 'SomeCompiled')]
    if not classes:
        fail('disassembly', '%s has no compiled classes to sample (compiler filter produced no code?)' % name)
    sampled, saw_tr = 0, False
    saw_x19 = saw_w19 = False
    classes_examined = 0
    exhausted = True
    examined_names = []
    x19_class = w19_class = ''
    first_seg = ''
    # The method budget is a floor, not a cap, for the thread-register
    # search: the first compiled classes can be trivial methods that
    # never touch x19 (CI 255), so keep sampling until the TR is seen
    # or the class list is exhausted.
    for desc, _status, _kind in classes:
        classes_examined += 1
        dotted = desc[1:-1].replace('/', '.')
        examined_names.append(dotted)
        r, cmd = run_oatdump(args, ['--oat-file=' + oat_path, '--class-filter=' + dotted, '--no-dump:vmap'])
        if r.returncode != 0:
            fail('disassembly', 'oatdump of %s (%s) exited %d: %s' % (dotted, name, r.returncode, _cap(r.stderr or r.stdout)))
        text = r.stdout
        blocks = list(CODE_RE.finditer(text))
        for i, m in enumerate(blocks):
            if int(m.group(1)) == 0:
                continue
            end = blocks[i + 1].start() if i + 1 < len(blocks) else len(text)
            seg = text[m.end():end]
            if 'NO CODE!' in seg and not INSN_RE.search(seg):
                fail('disassembly', '%s (%s): method with code (size %s) printed NO CODE' % (dotted, name, m.group(1)))
            if not INSN_RE.search(seg):
                fail('disassembly', '%s (%s): method with code (size %s) has no disassembly: oatdump cannot disassemble arm64 (F24)'
                     % (dotted, name, m.group(1)))
            if re.search(r'\b(x86|rax|rsp|rbp|push|pushq)\b', seg) and not re.search(r'\b(sp|x\d+|w\d+)\b', seg):
                fail('disassembly', '%s (%s): disassembly is not arm64' % (dotted, name))
            if not first_seg:
                first_seg = seg.strip().splitlines()[0] if seg.strip() else ''
            if re.search(r'\bx19\b', seg) or seg_touches_tr(seg):
                saw_x19 = True
                x19_class = x19_class or dotted
            if re.search(r'\bw19\b', seg):
                saw_w19 = True
                w19_class = w19_class or dotted
            if saw_x19 or saw_w19:
                saw_tr = True
            sampled += 1
            if sampled >= args.disasm_methods and saw_tr:
                exhausted = False
                break
        if sampled >= args.disasm_methods and saw_tr:
            exhausted = False
            break
    if not saw_tr:
        shown = ', '.join(examined_names[:5])
        if len(examined_names) > 5:
            shown += ', ... (+%d more)' % (len(examined_names) - 5)
        print('  disassembly evidence (%s): %d methods sampled across %d/%d '
              'classes (%s); x19 seen: %s (first in %s); w19 seen: %s '
              '(first in %s); classes sampled: %s; first: %s'
              % (name, sampled, classes_examined, len(classes),
                 'EXHAUSTED' if exhausted else 'stopped early',
                 saw_x19, x19_class or '-', saw_w19, w19_class or '-',
                 shown, first_seg[:160]))
    return sampled, saw_tr


def check_disassembly(args, lay):
    # Every oat is sampled, not just the primary: an extension oat with no
    # compiled code (or code for the wrong ISA smuggled past its header
    # fields) must fail here, since the Mac run never executes AOT code.
    # The primary keeps the full budget requirement; each other oat must
    # yield at least one method passing the same per-method checks.
    primary_name = lay.chunks[0]['images'][0] + '.oat'
    total, saw_tr, per_oat = 0, False, []
    for name in lay.all_files:
        if not name.endswith('.oat'):
            continue
        sampled, tr = sample_oat_disassembly(args, os.path.join(args.image_dir, name))
        if sampled == 0:
            fail('disassembly', '%s: no method with code could be sampled' % name)
        if name == primary_name and sampled < args.disasm_methods:
            fail('disassembly', 'only %d methods with code could be sampled from %s, need %d' % (sampled, name, args.disasm_methods))
        per_oat.append('%s: %d' % (name, sampled))
        total += sampled
        saw_tr = saw_tr or tr
    # ART arm64 thread register is X19 (registers_arm64.h TR); a sanity assert, not a redesign trigger.
    if not saw_tr:
        fail('disassembly', 'no sampled method touches x19 (the ART thread register); code does not look like ART arm64 (%d methods sampled across %d oats: %s)' % (total, len(per_oat), ', '.join(per_oat)))
    return total, per_oat


def class_set(args, directory, lay):
    out = set()
    for name in lay.all_files:
        if name.endswith('.oat'):
            out.update(c[0] for c in list_classes(args, os.path.join(directory, name)))
    return out


def check_classes(args, lay):
    own = class_set(args, args.image_dir, lay)
    if args.compare_classes:
        if os.path.isfile(args.compare_classes):
            with open(args.compare_classes, encoding='utf-8', errors='replace') as f:
                ref = set(m[0] for m in CLASS_RE.findall(f.read()))
            if not ref:
                fail('classes', '%s holds no --list-classes lines' % args.compare_classes)
        else:
            ref = class_set(args, args.compare_classes, Layout_for(args, args.compare_classes))
        only_a, only_b = sorted(own - ref), sorted(ref - own)
        if only_a or only_b:
            fail('classes', 'class set differs from %s: %d only in arm64 (%s), %d only in reference (%s)'
                 % (args.compare_classes, len(only_a), ', '.join(only_a[:5]), len(only_b), ', '.join(only_b[:5])))
    return len(own)


def Layout_for(args, directory):
    """The compare dir holds the x86_64 image with the same file names."""
    return Layout(args)


def image_strings(args, lay):
    if args.strings_dump:
        with open(args.strings_dump, encoding='utf-8', errors='replace') as f:
            return f.read()
    # Every image's strings, not just the first of each chunk: host state
    # baked into a secondary image (boot-core-libart.art, boot-core-icu4j.art)
    # is the same defect as in the primary.
    # oatdump --image creates a runtime, which resolves the boot
    # classpath jar names from the oat header against the oat file's
    # directory (CI #266: "Boot classpath is empty" when the jars live
    # only in --jars-dir). Stage images and jars side by side in a
    # temp dir so the runtime can find them.
    import shutil
    import tempfile
    # Relative staging dir: oatdump splits --image on ':' (ART's
    # separator), so an absolute Windows path (drive colon) would
    # corrupt the list (CI #268 usage error).
    stage = tempfile.mkdtemp(prefix='gate-strings-', dir='.')
    try:
        # ART resolves image components through GetSystemImageFilename,
        # which inserts the ISA subdir before the basename: location
        # ./boot.art is opened as ./arm64/boot.art (CI #274). Stage
        # images/oats/vdex under arm64/; jars stay flat (the runtime
        # resolves BCP jars against the stage root, CI #274 log).
        isa_dir = os.path.join(stage, 'arm64')
        os.makedirs(isa_dir, exist_ok=True)
        for c in lay.chunks:
            for img in c['images']:
                for ext in ('.art', '.oat', '.vdex'):
                    src = os.path.join(args.image_dir, img + ext)
                    if os.path.exists(src):
                        shutil.copy2(src, os.path.join(isa_dir, img + ext))
        for name in os.listdir(args.jars_dir):
            if name.endswith('.jar'):
                shutil.copy2(os.path.join(args.jars_dir, name), os.path.join(stage, name))
        # './'-prefixed names with cwd=stage: ART requires a '/' in
        # the boot image location (CI #270), and './' gives it one
        # with no drive colon for the ':' split to choke on (CI
        # #269). Jar names resolve inside the stage dir.
        imgs = ':'.join('./' + img + '.art' for c in lay.chunks for img in c['images'])
        # Real ART creates a runtime for --image and refuses an empty
        # boot classpath (CI #271). Pass the staged jars in dex2oat's
        # bootclasspath order, './'-prefixed like the images.
        bcp_order = ['core-oj.jar', 'core-libart.jar', 'core-icu4j.jar',
                     'framework.jar', 'gesher-app.jar']
        jars = [j for j in bcp_order if os.path.exists(os.path.join(stage, j))]
        jars += sorted(j for j in os.listdir(stage)
                       if j.endswith('.jar') and j not in jars)
        bcp = ':'.join('./' + j for j in jars)
        # oatdump takes runtime options only via --runtime-arg pairs
        # (cmdline.h StartRuntime passes them verbatim); a bare
        # -Xbootclasspath is an unknown argument (CI #272) and the
        # BOOTCLASSPATH env var does not reach Runtime::Create (#273).
        r, cmd = run_oatdump(args, ['--image=' + imgs,
                                    '--runtime-arg', '-Xbootclasspath:' + bcp,
                                    '--runtime-arg',
                                    '-Xbootclasspath-locations:' + ':'.join(jars),
                                    '--no-disassemble', '--no-dump:vmap'],
                             cwd=os.path.abspath(stage))
    finally:
        shutil.rmtree(stage, ignore_errors=True)
    if r.returncode != 0:
        fail('strings', 'oatdump --image exited %d: %s' % (r.returncode, _cap(r.stderr or r.stdout)))
    if not r.stdout.strip():
        fail('strings', 'oatdump --image printed nothing')
    return r.stdout


def check_strings(args, lay):
    text = image_strings(args, lay)
    dex_values = dex_string_constants(args.jars_dir)
    hits = []
    armed = None
    for lineno, line in enumerate(text.splitlines(), 1):
        scan = re.sub(r'%\d+\$[#0\- +]*\d*(?:\.\d+)?[diouxXeEfFgGaAcspn]', '', line)
        scan = re.sub(r'%[#0\- +]*\d*(?:\.\d+)?[diouxXeEfFgGaAcspn%]', '', scan)
        # Quoted-span subtraction with embedded-quote tolerance: oatdump
        # prints string values raw, so a dex value containing a quote
        # ('windows of "') renders with the quote unescaped. Take the
        # longest candidate closer whose unescaped value is a dex string.
        def _blank_spans(s):
            out = []
            i = 0
            while i < len(s):
                if s[i] != '"':
                    out.append(s[i])
                    i += 1
                    continue
                best = None
                j = i + 1
                while j < len(s):
                    if s[j] == '\\':
                        j += 2
                        continue
                    if s[j] == '"':
                        v = _unescape_dump_value(s[i + 1:j])
                        if v in dex_values and v.strip().lower() not in HOST_ARCH_NAMES:
                            best = j
                    j += 1
                if best is None:
                    out.append(s[i])
                    i += 1
                else:
                    out.append('""')
                    i = best + 1
            return ''.join(out)
        scan = _blank_spans(scan)
        # Dex-origin identifiers (field/method names are dex strings too):
        # a token in identifier context (dotted chain, field-dump colon,
        # method call) that exactly names a dex string is product code,
        # e.g. Gesher's own WINDOWS enum fields and Launcher.windows().
        # Bare words outside identifier context stay fully scanned.
        def _ident_sub(m):
            tok = m.group(0)
            if tok not in dex_values or tok.strip().lower() in HOST_ARCH_NAMES:
                return tok
            if len(tok) < 2 or tok.lower() == 'exe':
                return tok
            i, j = m.start(), m.end()
            prev = scan[i - 1] if i > 0 else ''
            nxt = scan[j] if j < len(scan) else ''
            if prev == '.' or (nxt and nxt in ':(['):
                return 'IDENT'
            return tok
        scan = re.sub(r'[A-Za-z_$][A-Za-z0-9_$]*', _ident_sub, scan)
        for label, rx in BAD_STRING_PATTERNS:
            if rx.search(scan):
                hits.append('host state in the image: %s at dump line %d: %s' % (label, lineno, line.strip()[:160]))
        low = line.lower()
        for m in re.finditer(r'"((?:\\.|[^"\\])*)"', line):
            v = m.group(1).strip().lower()
            if ('os.arch' in low or armed == 'os.arch') and v in HOST_ARCH_NAMES and v != args.expect_os_arch.lower() and ARCH_SYNONYMS.get(v) != args.expect_os_arch.lower():
                hits.append('os.arch value %r (expected %r) at dump line %d: %s' % (m.group(1), args.expect_os_arch, lineno, line.strip()[:160]))
            if ('os.name' in low or armed == 'os.name') and args.expect_os_name and v in HOST_OS_NAMES and v != args.expect_os_name.lower() and v not in OS_SYNONYMS.get(args.expect_os_name.lower(), set()):
                hits.append('os.name value %r (expected %r) at dump line %d: %s' % (m.group(1), args.expect_os_name, lineno, line.strip()[:160]))
            armed = v if v in ('os.arch', 'os.name') else None
    if hits:
        shown = hits[:100]
        extra = '' if len(hits) <= 100 else ' (+%d more)' % (len(hits) - 100)
        fail('strings', '%d hit(s)%s: %s' % (len(hits), extra, ' | '.join(shown)))


def sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for chunk in iter(lambda: f.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


def check_determinism(args, lay):
    a, b = args.image_dir, args.compare_dir
    for name in lay.all_files:
        pa, pb = os.path.join(a, name), os.path.join(b, name)
        if not os.path.isfile(pb):
            fail('determinism', '%s missing from %s' % (name, b))
        if sha256(pa) != sha256(pb):
            fail('determinism', '%s differs between %s and %s (sha256 %s vs %s)' % (name, a, b, sha256(pa)[:16], sha256(pb)[:16]))
    return len(lay.all_files)


# Tokens that name the instruction set itself. --instruction-set must be
# present on both sides (its value is the one legitimate difference);
# variant/features exist only on the arm64 side by construction, and the
# pinned feature baseline is asserted against the image header elsewhere,
# so they drop out of the shared-flag comparison.
ISA_VALUE_TOKENS = ('--instruction-set=',)
ISA_DROPPED_TOKENS = ('--instruction-set-variant=', '--instruction-set-features=')


def normalise_path_value(v):
    # Paths differ by build layout (instruction-set directories, output
    # roots); the file names are the substance. Class-path style values
    # join entries with ':'.
    parts = []
    for entry in v.split(':'):
        e = entry.replace('\\', '/')
        parts.append(e.rsplit('/', 1)[-1] if '/' in e else e)
    return ':'.join(parts)


def normalise_cmdline(line):
    out = []
    for tok in line.split():
        if tok.startswith(ISA_DROPPED_TOKENS):
            continue
        if tok.startswith(ISA_VALUE_TOKENS):
            out.append('--instruction-set=<isa>')
            continue
        if '=' in tok:
            k, v = tok.split('=', 1)
            out.append(k + '=' + normalise_path_value(v))
        elif tok.startswith('-Xbootclasspath'):
            k, _, v = tok.partition(':')
            out.append(k + ':' + normalise_path_value(v))
        else:
            out.append(tok)
    return out


def check_parity(args):
    # Check h proves dex2oat command-line parity only.  The build-info
    # fields (art_commit, gc, read_barrier, page_size_agnostic) are recorded
    # evidence about the one dex2oat build, written from workflow flags;
    # comparing the two restatements proved nothing about the artifacts, so
    # they are no longer compared.  The properties themselves are proven
    # against the arm64 artifacts: page-size behaviour by check a (16 KiB
    # PT_LOAD align/offset on every oat), GC/read-barrier side by check b
    # (concurrent-copying pinned in every oat header).  Build identity
    # rests on both images coming from the same dist in the same job, plus
    # the command-line comparison below.
    docs = []
    for p in (args.build_info_a, args.build_info_b):
        try:
            with open(p, encoding='utf-8') as f:
                docs.append(json.load(f))
        except (OSError, ValueError) as e:
            fail('parity', 'cannot read build info %s: %s' % (p, e))
    # The shared flags come from the command lines dex2oat actually ran
    # (recorded by compile.ps1), not from anything restated here: the two
    # images are built alike exactly when their normalised command lines
    # agree invocation by invocation.
    lines = []
    for doc, p in zip(docs, (args.build_info_a, args.build_info_b)):
        cmds = doc.get('dex2oat_cmdlines')
        if not cmds:
            fail('parity', 'no dex2oat command lines recorded in %s' % p)
        lines.append([normalise_cmdline(c) for c in cmds])
    if len(lines[0]) != len(lines[1]):
        fail('parity', 'dex2oat invocation count differs: %d (%s) vs %d (%s)' % (len(lines[0]), args.build_info_a, len(lines[1]), args.build_info_b))
    for i, (a, b) in enumerate(zip(lines[0], lines[1])):
        if a != b:
            only_a = [t for t in a if t not in b]
            only_b = [t for t in b if t not in a]
            fail('parity', 'dex2oat invocation %d differs beyond the instruction set: only in %s: %s; only in %s: %s' % (i, args.build_info_a, only_a or '(order)', args.build_info_b, only_b or '(order)'))


def write_build_info(args):
    cmdlines = []
    if args.dex2oat_cmdlines_file:
        with open(args.dex2oat_cmdlines_file, encoding='utf-8') as f:
            cmdlines = [l.strip() for l in f if l.strip()]
    info = {
        'art_commit': args.art_commit,
        'gc': args.gc,
        'read_barrier': args.read_barrier,
        'page_size_agnostic': args.page_size_agnostic,
        'dex2oat_cmdlines': cmdlines,
    }
    with open(args.write_build_info, 'w', encoding='utf-8') as f:
        json.dump(info, f, indent=2, sort_keys=True)
        f.write('\n')


# ---------------------------------------------------------------- main

def build_parser():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--image-dir')
    ap.add_argument('--jars-dir')
    ap.add_argument('--oatdump')
    ap.add_argument('--expect-features', default='default',
                    help='pinned feature baseline (default: "default", what compile.ps1 passes)')
    ap.add_argument('--compare-classes', help='x86_64 image dir, or a saved oatdump --list-classes output')
    ap.add_argument('--compare-dir', help='second arm64 image dir for the determinism check')
    ap.add_argument('--build-info-a')
    ap.add_argument('--build-info-b')
    ap.add_argument('--write-build-info', help='write {art_commit, gc, read_barrier, page_size_agnostic, dex2oat_cmdlines} JSON here and exit')
    ap.add_argument('--art-commit', default='')
    ap.add_argument('--gc', default='CMC')
    ap.add_argument('--read-barrier', default='false')
    ap.add_argument('--page-size-agnostic', default='true')
    ap.add_argument('--dex2oat-cmdlines-file', help='file of dex2oat command lines recorded by compile.ps1, one per invocation')
    ap.add_argument('--jars', default=','.join(DEFAULT_JARS), help='boot class path jar names (no .jar), in order')
    ap.add_argument('--chunks', default=','.join(map(str, DEFAULT_CHUNKS)), help='jars per image chunk')
    ap.add_argument('--filters', default=','.join(DEFAULT_FILTERS), help='expected compiler filter per chunk')
    ap.add_argument('--expect-debuggable', default='false')
    ap.add_argument('--expect-concurrent-copying', default='false', help='"true" if the Mac runtime uses read barriers (CMC does not)')
    ap.add_argument('--expect-os-arch', default='aarch64')
    ap.add_argument('--expect-os-name', default='', help='when set, other host OS names in the image strings fail')
    ap.add_argument('--strings-dump', help='use this text instead of running oatdump --image (tests)')
    ap.add_argument('--disasm-methods', type=int, default=8)
    ap.add_argument('--disasm-classes', type=int, default=32)
    ap.add_argument('--oatdump-timeout', type=int, default=900)
    ap.add_argument('--oat-checks-extra', action='store_true', help=argparse.SUPPRESS)
    return ap


def run_gate(args):
    log = []

    def ok(msg):
        print('GATE ok  : ' + msg)
        log.append(msg)

    if args.write_build_info:
        write_build_info(args)
        print('wrote ' + args.write_build_info)
        return 0
    for req in ('image_dir', 'jars_dir', 'oatdump'):
        if not getattr(args, req):
            fail('usage', '--%s is required' % req.replace('_', '-'))
    args.jars = [j for j in args.jars.split(',') if j]
    args.chunks = [int(x) for x in args.chunks.split(',')]
    args.filters = args.filters.split(',')
    if sum(args.chunks) != len(args.jars) or len(args.filters) != len(args.chunks) or len(args.chunks) != 3:
        fail('usage', '--jars/--chunks/--filters do not describe the three image chunks')
    lay = Layout(args)
    jar_crcs = {}
    for j in lay.jars:
        p = os.path.join(args.jars_dir, j + '.jar')
        if not os.path.isfile(p):
            fail('jars', 'missing %s' % p)
        jar_crcs[j] = jar_dex_crcs(p)
    if not os.path.isfile(args.oatdump):
        fail('oatdump', '%s not found' % args.oatdump)

    check_files(args, lay)
    n = check_manifest(args, lay)
    ok('manifest: %d files match MANIFEST.json (size + sha256)' % n)
    oats = {n: OatFile(os.path.join(args.image_dir, n)) for n in lay.all_files if n.endswith('.oat')}
    images = {n: ImageFile(os.path.join(args.image_dir, n)) for n in lay.all_files if n.endswith('.art')}
    check_elf(args, lay, oats)
    ok('a. ELF: %d oats are ELF64 LE EM_AARCH64, PT_LOAD align/offset %d' % (len(oats), PAGE))
    check_oat_headers(args, lay, oats, jar_crcs)
    check_image_headers(args, lay, oats, images, jar_crcs)   # also finishes the oat bootclasspath-checksums check
    ok('b. OatHeader: magic/version/arm64/features bitmap/bootclasspath/checksums/filters/debuggable/concurrent-copying')
    ok('c. ImageHeader: %d images, magic/version/ptr 8/alignment/components/oat checksums/boot chain' % len(images))
    check_vdex(args, lay, jar_crcs)
    ok('d. VDEX: magic/version, embedded dex checksums equal the jars')
    check_oatdump_header(args, lay)
    n, per_oat = check_disassembly(args, lay)
    ok('e. disassembly: %d compiled methods disassembled as arm64 across %d oats (%s)' % (n, len(per_oat), ', '.join(per_oat)))
    n = check_classes(args, lay)
    ok('f. content: %d classes listed%s' % (n, ', equal to the reference' if args.compare_classes else ''))
    check_strings(args, lay)
    ok('f. content: interned-string scan clean')
    if args.compare_dir:
        n = check_determinism(args, lay)
        ok('g. determinism: %d files byte-identical between the two builds' % n)
    else:
        print('GATE skip: g. determinism (no --compare-dir)')
    if args.build_info_a or args.build_info_b:
        if not (args.build_info_a and args.build_info_b):
            fail('parity', 'both --build-info-a and --build-info-b are needed')
        check_parity(args)
        ok('h. parity: dex2oat command lines match beyond the instruction set')
    else:
        print('GATE skip: h. parity (no build-info files)')
    print('GATE PASS')
    return 0


def main(argv=None):
    args = build_parser().parse_args(argv)
    try:
        return run_gate(args)
    except GateFail as e:
        print('GATE FAIL: %s: %s' % (e.check, e.detail))
        return 1


if __name__ == '__main__':
    sys.exit(main())

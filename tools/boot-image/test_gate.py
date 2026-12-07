#!/usr/bin/env python3
"""Negative controls for tools/boot-image/gate.py (F25).

A gate that has never failed is not a gate.  This builds a synthetic but
format-faithful arm64 boot image (ELF64 oats with an oatdata symbol, OatHeader
r4 layout, ImageHeader r4 layout, vdex, jars with real zip CRCs) plus a fake
oatdump, proves the gate PASSES it, and then proves each required control
fails with the named check:

  (i)   the x86_64 image passed as the arm64 image       -> elf (e_machine)
  (ii)  one byte flipped in the oat header features      -> oat-header (features)
  (iii) a Windows path injected into the string dump     -> strings
and more: 4 KiB alignment, wrong boot-image chain, stale vdex checksum, an
oatdump that cannot disassemble arm64, class-set delta, nondeterministic
rebuild, build-info parity, wrong ISA in the oatdump header, stale/missing
manifest byte integrity, an extension oat with no compiled code, host state
in a secondary image's strings, os.name pinning, concurrent-copying.

  python tools/boot-image/test_gate.py          # exit 0 when every control behaves
"""
import contextlib
import io
import json
import os
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import zipfile
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import gate  # noqa: E402

PAGE = 16384
JARS = gate.DEFAULT_JARS
CHUNKS = [3, 1, 1]
STEMS = gate.CHUNK_STEMS
FILTERS = gate.DEFAULT_FILTERS


def rnd(seed, n):
    x = seed * 2654435761 & 0xFFFFFFFF
    out = []
    for _ in range(n):
        x = (x * 1103515245 + 12345) & 0xFFFFFFFF
        out.append(x)
    return out


def cstr(s):
    return s.encode() + b'\0'


def fixture_dex(payload):
    # valid minimal dex header over the filler bytes: file_size at 0x20 and a
    # zero-entry string_ids table at 0x38, so the string extractor parses the
    # fixture dex (yielding no constants) instead of skipping a lying header
    body = bytearray(payload)
    struct.pack_into('<I', body, 0x20, len(body))
    struct.pack_into('<II', body, 0x38, 0, 0x70)
    return bytes(body)


def make_jar(path, seed):
    with zipfile.ZipFile(path, 'w', zipfile.ZIP_DEFLATED) as z:
        z.writestr('classes.dex', fixture_dex(b'dex\n035\0' + bytes(rnd(seed, 40) and [x & 255 for x in rnd(seed, 200)])))
        z.writestr('classes2.dex', fixture_dex(b'dex\n035\0' + bytes([x & 255 for x in rnd(seed + 99, 120)])))


def jar_crcs(path):
    return gate.jar_dex_crcs(path)


def make_oat(path, *, machine=gate.EM_AARCH64, align=PAGE, isa=gate.ISA_ARM64, features=gate.DEFAULT_BITMAP,
             checksum=0, kv=None, dex_count=1, version=gate.OAT_VERSION):
    kvb = b''
    for k in sorted(kv):
        v = kv[k]
        kvb += cstr(k) + cstr(v)
        pad = gate.NON_DETERMINISTIC_PAD.get(k.encode())
        if pad:
            kvb += b'\0' * (pad - len(v))
    oat_off = 0x4000
    hdr = gate.OAT_MAGIC + version + struct.pack('<16I', checksum, isa, features, dex_count, 0, 0, oat_off,
                                                 0x8000, 0, 0, 0, 0, 0, 0, 0, len(kvb)) + kvb
    # layout: ehdr(64) phdr(56) shdr(3*64) dynsym(48) dynstr
    dynstr = b'\0oatdata\0'
    ehdr_size, ph_off, sh_off = 64, 64, 64 + 56
    dynsym_off = sh_off + 3 * 64
    dynstr_off = dynsym_off + 48
    assert dynstr_off + len(dynstr) < oat_off
    total = oat_off + len(hdr)
    ehdr = b'\x7fELF' + bytes([2, 1, 1, 0]) + b'\0' * 8
    ehdr += struct.pack('<HHIQQQIHHHHHH', 3, machine, 1, 0, ph_off, sh_off, 0, 64, 56, 1, 64, 3, 0)
    phdr = struct.pack('<IIQQQQQQ', 1, 5, 0, 0, 0, total, total, align)
    sh_null = b'\0' * 64
    sh_dynsym = struct.pack('<IIQQQQIIQQ', 0, 11, 2, 0, dynsym_off, 48, 2, 1, 8, 24)
    sh_dynstr = struct.pack('<IIQQQQIIQQ', 0, 3, 2, 0, dynstr_off, len(dynstr), 0, 0, 1, 0)
    sym0 = b'\0' * 24
    sym1 = struct.pack('<IBBHQQ', 1, 0x11, 0, 1, oat_off, 64)
    blob = bytearray(total)
    blob[0:len(ehdr)] = ehdr
    blob[ph_off:ph_off + 56] = phdr
    blob[sh_off:sh_off + 192] = sh_null + sh_dynsym + sh_dynstr
    blob[dynsym_off:dynsym_off + 48] = sym0 + sym1
    blob[dynstr_off:dynstr_off + len(dynstr)] = dynstr
    # base_oat_offset must equal the oatdata file offset
    blob[oat_off:oat_off + len(hdr)] = hdr
    struct.pack_into('<I', blob, oat_off + 8 + 4 * 6, oat_off)
    with open(path, 'wb') as f:
        f.write(blob)


def make_art(path, **h):
    d = dict(reservation=0, components=0, image_begin=0x60000000, image_size=0x8000, image_checksum=1,
             oat_checksum=0, oat_file_begin=0x70000000, oat_data_begin=0x70004000, oat_data_end=0x70040123,
             oat_file_end=0x70080000, boot_begin=0, boot_size=0, boot_components=0, boot_checksum=0,
             roots=0, pointer_size=8, magic=gate.IMAGE_MAGIC, version=gate.IMAGE_VERSION)
    d.update(h)
    body = struct.pack('<16I', d['reservation'], d['components'], d['image_begin'], d['image_size'],
                       d['image_checksum'], d['oat_checksum'], d['oat_file_begin'], d['oat_data_begin'],
                       d['oat_data_end'], d['oat_file_end'], d['boot_begin'], d['boot_size'],
                       d['boot_components'], d['boot_checksum'], d['roots'], d['pointer_size'])
    with open(path, 'wb') as f:
        f.write(d['magic'] + d['version'] + body + b'\0' * 4096)


def make_vdex(path, checksums, version=gate.VDEX_VERSION):
    hdr = gate.VDEX_MAGIC + version + struct.pack('<I', 4)
    secs_off = len(hdr) + 4 * 12
    cs = struct.pack('<%dI' % len(checksums), *checksums)
    secs = struct.pack('<III', 0, secs_off, len(cs)) + struct.pack('<III', 1, 0, 0) * 1 + \
        struct.pack('<III', 2, 0, 0) + struct.pack('<III', 3, 0, 0)
    with open(path, 'wb') as f:
        f.write(hdr + secs + cs)


def build_image(root, name, **opt):
    """A complete good arm64 image dir (or one with the named defect)."""
    d = os.path.join(root, name)
    jars = os.path.join(root, 'jars')
    os.makedirs(d)
    os.makedirs(jars, exist_ok=True)
    for i, j in enumerate(JARS):
        p = os.path.join(jars, j + '.jar')
        if not os.path.exists(p):
            make_jar(p, i + 1)
    crcs = {j: jar_crcs(os.path.join(jars, j + '.jar')) for j in JARS}
    lay_pos = 0
    first_hdrs = []
    img_no = 0
    for ci, (stem, n, flt) in enumerate(zip(STEMS, CHUNKS, FILTERS)):
        cjars = JARS[lay_pos:lay_pos + n]
        # r4 stamps bootclasspath as the chunk's own jars on chunk 0 and
        # as the dependency (prior chunks' jars) on extension primaries
        # (dex2oat.cc:1619-1641), and bootclasspath-checksums only on
        # extension primaries, as i-entries for the prior chunks.
        bcp = ':'.join(j + '.jar' for j in (JARS[:n] if ci == 0 else JARS[:lay_pos]))
        for ii, jar in enumerate(cjars):
            img = stem if ii == 0 else 'boot-' + jar
            checksum = 0x1000 + img_no
            image_checksum = 0xA000 + img_no * 7
            entries = []
            for pi in range(ci):
                entries.append('i;%d/%08x' % (CHUNKS[pi], first_hdrs[pi]['image_checksum']))
            # Real dex2oat stamps the key/value store on the chunk's primary
            # oat only (CI 230: boot-core-libart.oat had no bootclasspath
            # key); secondary oats carry no store at all.
            if ii == 0:
                kv = {'dex2oat-cmdline': 'x', 'bootclasspath': bcp,
                      'compiler-filter': flt, 'concurrent-copying': 'false', 'debuggable': 'false'}
                if ci > 0:
                    kv['bootclasspath-checksums'] = ':'.join(entries)
                if opt.get('drop_primary_bcp') and img_no == 0:
                    del kv['bootclasspath']
                if opt.get('cc_primary_true') and img_no == 0:
                    kv['concurrent-copying'] = 'true'
                if opt.get('d_entry_checksums') and img_no == 3:
                    kv['bootclasspath-checksums'] += ':d/%08x' % gate.multidex_checksum(crcs[jar])
                if opt.get('chunk0_checksums') and img_no == 0:
                    kv['bootclasspath-checksums'] = ':'.join(
                        'd/%08x' % gate.multidex_checksum(crcs[j]) for j in JARS[:n])
                if opt.get('full_bcp_extension') and img_no == 3:
                    kv['bootclasspath'] = ':'.join(j + '.jar' for j in JARS[:lay_pos + n])
                if opt.get('drop_chunk1_checksums') and ci == 1:
                    del kv['bootclasspath-checksums']
                if opt.get('bad_chunk1_checksums') and ci == 1:
                    kv['bootclasspath-checksums'] = 'd/00000000'
            else:
                # dex2oat stamps no store at all on secondary oats
                # (dex2oat.cc:1715; ValidateOatFile image_space.cc:3473).
                kv = {}
                if opt.get('cc_true') and img_no == 1:
                    kv['concurrent-copying'] = 'true'
                if opt.get('bad_secondary_bcp') and img_no == 1:
                    kv['bootclasspath'] = 'wrong.jar'
                if opt.get('secondary_checksums') and img_no == 1:
                    kv['bootclasspath-checksums'] = 'd/%08x' % gate.multidex_checksum(crcs[jar])
            dex_count = len(crcs[jar])
            if opt.get('bad_dex_count') and jar == 'framework':
                dex_count += 1
            if opt.get('short_dex_count') and jar == 'framework':
                dex_count = 1
            make_oat(os.path.join(d, img + '.oat'), checksum=checksum, kv=kv, dex_count=dex_count,
                     machine=opt.get('machine', gate.EM_AARCH64), align=opt.get('align', PAGE))
            make_vdex(os.path.join(d, img + '.vdex'), crcs[jar])
            begin = 0x60000000 + ci * 0x40000 + ii * 0x10000
            h = dict(components=n if ii == 0 else 0, reservation=0x30000 if ci == 0 and ii == 0 else
                     (0x10000 if ii == 0 else 0), image_begin=begin, image_checksum=image_checksum,
                     oat_checksum=checksum, oat_file_begin=0x70000000 + img_no * 0x100000,
                     oat_data_begin=0x70000000 + img_no * 0x100000 + 0x4658,
                     oat_data_end=0x70000000 + img_no * 0x100000 + 0x40123,
                     oat_file_end=0x70000000 + img_no * 0x100000 + 0x80000)
            if ci > 0 and ii == 0:
                chk = 0
                for f in first_hdrs:
                    chk ^= f['image_checksum']
                h.update(boot_begin=0x60000000, boot_size=sum(f['reservation'] for f in first_hdrs),
                         boot_components=sum(CHUNKS[:ci]), boot_checksum=chk)
                if opt.get('bad_chain') and ci == 1:
                    h['boot_checksum'] ^= 1
            if ii == 0:
                first_hdrs.append(dict(h))
            if opt.get('four_k_image_begin') and img_no == 0:
                h['image_begin'] = 0x60001000
            if opt.get('misaligned_oat_data_begin') and img_no == 0:
                h['oat_data_begin'] += 2
            make_art(os.path.join(d, img + '.art'), **h)
            img_no += 1
        lay_pos += n
    if opt.get('stale_vdex'):
        make_vdex(os.path.join(d, 'boot-framework.vdex'), [0xDEADBEEF])
    write_manifest(d)
    return d


def write_manifest(d):
    """MANIFEST.json in write-manifest.py's shape, over the files as they stand."""
    files = {}
    for name in sorted(os.listdir(d)):
        p = os.path.join(d, name)
        if os.path.isfile(p) and name not in ('MANIFEST.json', 'MANIFEST.txt'):
            files[name] = {'size': os.path.getsize(p), 'sha256': gate.sha256(p)}
    with open(os.path.join(d, 'MANIFEST.json'), 'w') as f:
        json.dump({'instruction_set': 'arm64', 'files': files}, f)


FAKE_OATDUMP = r'''#!%(py)s
import json, sys, os
cfg = json.load(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'fake_oatdump.json')))
a = sys.argv[1:]
def has(p): return any(x.startswith(p) for x in a)
if has('--header-only'):
    print('MAGIC:\noat\n\nINSTRUCTION SET:\n%%s\n\nINSTRUCTION SET FEATURES:\n%%s\n' %% (cfg['isa'], cfg['features']))
elif has('--list-classes'):
    oat = [x for x in a if x.startswith('--oat-file=')][0].split('=', 1)[1]
    kind = 'NotCompiled' if os.path.basename(oat) in cfg.get('no_code_oats', []) else 'AllCompiled'
    for i, c in enumerate(cfg['classes'].get(os.path.basename(oat), cfg['classes']['*'])):
        print('%%d: %%s (offset=0x0000%%x) (type_idx=%%d) (Initialized) (%%s)' %% (i, c, i, i, kind))
elif has('--class-filter='):
    for m in range(cfg['methods']):
        print('    CODE: (code_offset=0x00001000 size=32)...')
        if cfg.get('hex_only'):
            filt = [x for x in a if x.startswith('--class-filter=')][0].split('=', 1)[1]
            words = ['d10083ff', 'd10083ff', 'd10083ff', 'd10083ff']
            if cfg.get('fp_words'):
                # immediate bits that must not read as x19: MOVZ x0,#0x13,
                # ADR x0,#0x104c, ADD x0,x0,#0x4c0
                words = ['d2800260', '1000a280', '91013000', 'd10083ff']
            if cfg.get('pre_index_only'):
                words[3] = 'f8408e70'
            elif not cfg.get('no_tr') and not (cfg.get('tr_late') and filt == 'java.lang.Object'):
                words[3] = 'f9400a73'
            print('      0x00001000: ' + ' '.join(words))
        elif cfg['disassemble']:
            for k in range(4):
                print('      0x%%08x: d10083ff\tsub sp, sp, #0x20 (32)' %% (0x1000 + 4 * k))
            filt = [x for x in a if x.startswith('--class-filter=')][0].split('=', 1)[1]
            if cfg.get('tr_absent'):
                pass
            elif cfg.get('tr_w19'):
                print('      0x00001010: 2a1403f3\tmov w19, w20')
            elif not (cfg.get('tr_late') and filt == 'java.lang.Object'):
                print('      0x00001010: f9400a73\tldr x19, [x19, #16]')
        else:
            print('      NO CODE!')
elif has('--image='):
    imgs = [x for x in a if x.startswith('--image=')][0].split('=', 1)[1].split(':')
    if imgs and '/' not in imgs[0]:
        # Real ART rejects bare boot-image locations (CI #270).
        sys.stderr.write('Boot image location must have a / in it\n')
        sys.exit(1)
    _bare = [x for i, x in enumerate(a) if not (i > 0 and a[i - 1] == '--runtime-arg')]
    if any(x.startswith('-Xbootclasspath') for x in _bare):
        # Real oatdump rejects bare runtime -X arguments (CI #272);
        # they are only accepted as --runtime-arg values.
        sys.stderr.write('Unknown argument\n')
        sys.exit(1)
    _rargs = [a[i + 1] for i, x in enumerate(a[:-1]) if x == '--runtime-arg']
    if not any(x.startswith('-Xbootclasspath:') and len(x) > 16 for x in _rargs):
        # StartRuntime passes runtime args verbatim to Runtime::Create;
        # the BOOTCLASSPATH env var alone leaves it empty (CI #273).
        sys.stderr.write('Boot classpath is empty\n')
        sys.exit(1)
    # ART inserts the ISA subdir before the image basename
    # (GetSystemImageFilename): ./boot.art opens ./arm64/boot.art;
    # a flat-only stage aborts with "No image spaces" (CI #274).
    for _im in imgs:
        _d = os.path.dirname(_im)
        _sys = os.path.join(_d, 'arm64', os.path.basename(_im)) if _d else _im
        if not os.path.exists(_sys):
            sys.stderr.write('Unable to open file "%%s": No such file or directory\nNo image spaces. Unable to continue.\n' %% _sys)
            sys.exit(1)
    if cfg.get('require_jars_beside_image'):
        d = os.path.dirname(imgs[0]) or '.'
        if not any(n.endswith('.jar') for n in os.listdir(d)):
            sys.stderr.write('Boot classpath is empty\nFailed to create runtime\n')
            sys.exit(1)
    if 'strings_by_image' in cfg:
        for im in imgs:
            sys.stdout.write(cfg['strings_by_image'].get(os.path.basename(im), ''))
    else:
        sys.stdout.write(open(cfg['strings']).read())
else:
    sys.exit(2)
'''


def make_oatdump(root, **over):
    cfg = dict(isa='Arm64', features='a53,crc,-lse,-fp16,-dotprod,-sve', methods=10, disassemble=True,
               classes={'*': ['Ljava/lang/Object;', 'Ljava/lang/String;', 'Ljava/util/List;']},
               strings=os.path.join(root, 'strings.txt'))
    cfg.update(over)
    with open(cfg['strings'], 'w') as f:
        f.write(cfg.pop('strings_text', None) or 'String "hello" \nString "Mac OS X"\nString "aarch64"\n')
    path = os.path.join(root, 'fake_oatdump.py')
    with open(path, 'w') as f:
        f.write(FAKE_OATDUMP % {'py': sys.executable})
    os.chmod(path, os.stat(path).st_mode | stat.S_IEXEC)
    with open(os.path.join(root, 'fake_oatdump.json'), 'w') as f:
        json.dump(cfg, f)
    return path


def run_gate(*argv):
    buf = io.StringIO()
    with contextlib.redirect_stdout(buf):
        code = gate.main(list(argv))
    return code, buf.getvalue()


def main():
    results = []
    root = tempfile.mkdtemp(prefix='gate-test-')
    try:
        good = build_image(root, 'good')
        jars = os.path.join(root, 'jars')
        oatdump = make_oatdump(root)
        base = ['--image-dir', good, '--jars-dir', jars, '--oatdump', oatdump, '--strings-dump', os.path.join(root, 'strings.txt')]

        def control(label, expect_check, argv, *, expect_pass=False):
            code, out = run_gate(*argv)
            if expect_pass:
                okk = code == 0 and 'GATE PASS' in out
            else:
                okk = code == 1 and ('GATE FAIL: %s:' % expect_check) in out
            line = [l for l in out.splitlines() if l.startswith('GATE FAIL') or l.startswith('GATE PASS')]
            results.append((label, okk))
            print('%s %-62s %s' % ('PASS' if okk else 'FAIL', label, line[0] if line else out.strip()[-200:]))
            if not okk:
                print(out)

        control('baseline: good arm64 image passes', None, base, expect_pass=True)

        # dex-origin subtraction units: hand-built dex string table
        def make_dex_with_strings(strings):
            header = bytearray(0x70)
            header[0:4] = b'dex\n'
            ids_off = 0x70
            data_off = ids_off + 4 * len(strings)
            ids = b''
            blob = b''
            for s in strings:
                ids += struct.pack('<I', data_off + len(blob))
                raw = s.encode('utf-8')
                blob += bytes([len(s)]) + raw + b'\x00'
            struct.pack_into('<II', header, 0x38, len(strings), ids_off)
            out = bytes(header) + ids + blob
            out = out[:0x20] + struct.pack('<I', len(out)) + out[0x24:]
            return out
        dexdir = os.path.join(root, 'dexjars')
        os.makedirs(dexdir)
        with zipfile.ZipFile(os.path.join(dexdir, 'x.jar'), 'w') as z:
            z.writestr('classes.dex', make_dex_with_strings(['C:\\Windows', '--instruction-set=x86_64', 'Separate windows', 'tab\tsep']))
        got = gate.dex_string_constants(dexdir)
        okk = got == {'C:\\Windows', '--instruction-set=x86_64', 'Separate windows', 'tab\tsep'}
        results.append(('dex string constants extracted exact', okk))
        print('%s %-62s %s' % ('PASS' if okk else 'FAIL', 'dex string constants extracted exact', sorted(got)))
        # fail-closed extractor: a classes*.dex that does not parse fails the
        # gate by name, never silently skipped (missing constants would only
        # add hits, but the failure must name the dex, not surface as hits)
        def dex_fails(label, payload):
            d = os.path.join(root, label)
            os.makedirs(d)
            with zipfile.ZipFile(os.path.join(d, 'x.jar'), 'w') as z:
                z.writestr('classes.dex', payload)
            try:
                gate.dex_string_constants(d)
                return False
            except gate.GateFail as e:
                return e.check == 'strings' and 'does not parse' in e.detail
        okk = dex_fails('badmagic', b'nope' + b'\x00' * 0x70)
        results.append(('dex bad magic fails closed', okk))
        print('%s %-62s %s' % ('PASS' if okk else 'FAIL', 'dex bad magic fails closed', ''))
        badsize = bytearray(make_dex_with_strings(['x']))
        struct.pack_into('<I', badsize, 0x20, len(badsize) + 4)
        okk = dex_fails('badsize', bytes(badsize))
        results.append(('dex file_size mismatch fails closed', okk))
        print('%s %-62s %s' % ('PASS' if okk else 'FAIL', 'dex file_size mismatch fails closed', ''))
        okk = gate._unescape_dump_value('tab\\tsep') == 'tab\tsep' and gate._unescape_dump_value('C:\\\\Windows') == 'C:\\Windows'
        okk = okk and gate._unescape_dump_value('a\\\\nb') == 'a\\nb' and gate._unescape_dump_value('caf\\u00e9') == 'café' and gate._unescape_dump_value('x\\0y') == 'x\x00y'
        okk = okk and gate._unescape_dump_value('\\ud83d\\ude00') == '\U0001f600'
        okk = okk and gate._unescape_dump_value('x\\u12') == 'x\\u12' and gate._unescape_dump_value('x\\u') == 'x\\u' and gate._unescape_dump_value('x\\x4') == 'x\\x4'
        results.append(('dump value unescape round-trips', okk))
        print('%s %-62s %s' % ('PASS' if okk else 'FAIL', 'dump value unescape round-trips', ''))
        # dex-origin identifiers: Gesher's own WINDOWS fields / .windows()
        # methods are dex strings in identifier context and pass; the bare
        # word outside identifier context still fails
        iddir = os.path.join(root, 'idjars')
        os.makedirs(iddir)
        with zipfile.ZipFile(os.path.join(iddir, 'x.jar'), 'w') as z:
            z.writestr('classes.dex', make_dex_with_strings(['WINDOWS', 'windows', 'windows of "', 'Windows power request "', 'exe', 'C']))
        def strings_verdict(text):
            p = os.path.join(root, 'idstrings.txt')
            with open(p, 'w') as f:
                f.write(text)
            a = type('A', (), {'strings_dump': p, 'jars_dir': iddir,
                               'expect_os_arch': 'aarch64', 'expect_os_name': 'linux'})()
            try:
                gate.check_strings(a, None)
                return True
            except gate.GateFail:
                return False
        okk = strings_verdict('WINDOWS: null   com.gesher.server.WifiService$Backend\n'
                              'int com.gesher.app.Launcher.windows(java.util.List)\n'
                              'sget-object v0, com.gesher.server.DocumentPicker.WINDOWS // field@1\n')
        results.append(('dex-origin WINDOWS identifiers pass', okk))
        print('%s %-62s %s' % ('PASS' if okk else 'FAIL', 'dex-origin WINDOWS identifiers pass', ''))
        okk = not strings_verdict('host state windows leaked here\n')
        results.append(('bare windows word still fails', okk))
        print('%s %-62s %s' % ('PASS' if okk else 'FAIL', 'bare windows word still fails', ''))
        okk = not strings_verdict('value WINDOWS\n') and not strings_verdict('WINDOWS\n')
        results.append(('bare dex token at end of line still fails', okk))
        print('%s %-62s %s' % ('PASS' if okk else 'FAIL', 'bare dex token at end of line still fails', ''))
        okk = not strings_verdict('ran gesher.exe today\n')
        results.append(('dex exe token never masks a .exe hit', okk))
        print('%s %-62s %s' % ('PASS' if okk else 'FAIL', 'dex exe token never masks a .exe hit', ''))
        okk = not strings_verdict('path C:\\host\\state\n')
        results.append(('single-letter dex token never masks a drive path', okk))
        print('%s %-62s %s' % ('PASS' if okk else 'FAIL', 'single-letter dex token never masks a drive path', ''))
        okk = strings_verdict('00000000653A2E68: java.lang.String "windows of ""\n'
                              '000000006536EA50: java.lang.String "Windows power request ""\n'
                              'const-string v4, "windows of "" // string@49473\n')
        results.append(('embedded-quote dex values pass', okk))
        print('%s %-62s %s' % ('PASS' if okk else 'FAIL', 'embedded-quote dex values pass', ''))

        # (i) the x86_64 image passed as the arm64 image
        x86 = build_image(root, 'x86', machine=62)
        control('(i) x86_64 image as the arm64 image (e_machine)', 'elf',
                ['--image-dir', x86] + base[2:])

        # (ii) one byte flipped in the oat header features
        flipped = os.path.join(root, 'flip')
        shutil.copytree(good, flipped)
        p = os.path.join(flipped, 'boot.oat')
        with open(p, 'rb') as f:
            data = bytearray(f.read())
        off = data.index(gate.OAT_MAGIC, 0x4000)
        data[off + 8 + 4 * 2] ^= 0x04        # instruction_set_features bitmap: toggles lse
        with open(p, 'wb') as f:
            f.write(data)
        write_manifest(flipped)              # the defect under test is the byte, not stale bytes
        control('(ii) one byte flipped in the oat header features', 'oat-header',
                ['--image-dir', flipped] + base[2:])

        # manifest byte integrity: defects the header checks cannot see
        stale = os.path.join(root, 'stale')
        shutil.copytree(good, stale)
        p = os.path.join(stale, 'boot.oat')
        with open(p, 'r+b') as f:
            f.seek(-1, os.SEEK_END)
            last = f.read(1)
            f.seek(-1, os.SEEK_END)
            f.write(bytes([last[0] ^ 0xFF]))   # bit-flip in the oat tail, manifest not refreshed
        control('manifest: byte flipped in an oat tail (stale manifest)', 'manifest',
                ['--image-dir', stale] + base[2:])
        trunc = os.path.join(root, 'trunc')
        shutil.copytree(good, trunc)
        with open(os.path.join(trunc, 'boot.art'), 'r+b') as f:
            f.truncate(100)                    # header intact, tail gone
        control('manifest: truncated boot.art (100 bytes)', 'manifest',
                ['--image-dir', trunc] + base[2:])
        noman = os.path.join(root, 'nomanifest')
        shutil.copytree(good, noman)
        os.remove(os.path.join(noman, 'MANIFEST.json'))
        control('manifest: MANIFEST.json missing', 'manifest',
                ['--image-dir', noman] + base[2:])

        # (iii) a Windows path injected into the string dump
        bad = os.path.join(root, 'strings-bad.txt')
        with open(bad, 'w') as f:
            f.write('String "hello"\nString "C:\\Users\\runneradmin\\boot-image"\n')
        control('(iii) Windows path in the string dump', 'strings', base[:-1] + [bad])
        with open(bad, 'w') as f:
            f.write('processReaperExecutor: null   java.util.concurrent.Executor\nString "arm64"\nString "Mac OS X"\n')
        control('".Executor" + os.arch synonym arm64 pass', None, base[:-1] + [bad], expect_pass=True)
        with open(bad, 'w') as f:
            f.write('String "CredOwner:\\n\\tPrincipal Class = {0}"\n')
        control('CredOwner drive-letter false positive pass', None, base[:-1] + [bad], expect_pass=True)
        with open(bad, 'w') as f:
            f.write('const-string v4, "%s:\\tintCompact %d %d"\n')
        control('printf %s drive-letter false positive pass', None, base[:-1] + [bad], expect_pass=True)
        with open(bad, 'w') as f:
            f.write('const-string v4, "%1$s:\\tintCompact"\n')
        control('printf family 0 drive-letter false positive pass', None, base[:-1] + [bad], expect_pass=True)
        with open(bad, 'w') as f:
            f.write('const-string v4, "%-s:\\tintCompact"\n')
        control('printf family 1 drive-letter false positive pass', None, base[:-1] + [bad], expect_pass=True)
        with open(bad, 'w') as f:
            f.write('const-string v4, "%2$s:\\tintCompact"\n')
        control('printf family 2 drive-letter false positive pass', None, base[:-1] + [bad], expect_pass=True)
        with open(bad, 'w') as f:
            f.write('const-string v4, "%*d:\\tintCompact"\n')
        control('printf family 3 drive-letter false positive pass', None, base[:-1] + [bad], expect_pass=True)
        with open(bad, 'w') as f:
            f.write('const-string v4, "%#x:\\tintCompact"\n')
        control('printf family 4 drive-letter false positive pass', None, base[:-1] + [bad], expect_pass=True)
        with open(bad, 'w') as f:
            f.write('const-string v4, "% s:\\tintCompact"\n')
        control('printf family 5 drive-letter false positive pass', None, base[:-1] + [bad], expect_pass=True)
        with open(bad, 'w') as f:
            f.write('const-string v4, "%+d:\\tintCompact"\n')
        control('printf family 6 drive-letter false positive pass', None, base[:-1] + [bad], expect_pass=True)
        with open(bad, 'w') as f:
            f.write('const-string v4, "%.s:\\tintCompact"\n')
        control('printf family 7 drive-letter false positive pass', None, base[:-1] + [bad], expect_pass=True)
        with open(bad, 'w') as f:
            f.write('String "foo-D:\\bar"\n')
        control('drive path after hyphen still fails', 'strings', base[:-1] + [bad])
        with open(bad, 'w') as f:
            f.write('String "100% C:\\foo"\n')
        control('drive path after percent-space still fails', 'strings', base[:-1] + [bad])
        with open(bad, 'w') as f:
            f.write('String "C:\\Windows\\System32"\n')
        control('real drive path still fails', 'strings', base[:-1] + [bad])
        with open(bad, 'w') as f:
            f.write('String "Windows_NT"\nString "windows10"\n')
        control('Windows_NT/windows10 coverage restored', 'strings', base[:-1] + [bad])
        with open(bad, 'w') as f:
            f.write('String "1C:\\foo _C:\\bar"\n')
        control('digit/underscore before drive letter passes', None, base[:-1] + [bad], expect_pass=True)
        with open(bad, 'w') as f:
            f.write('String " C:\\foo"\n')
        control('drive path after space still fails', 'strings', base[:-1] + [bad])
        for text, label in (('String "gesher.exe"\n', '".exe" in the string dump'),
                            ('String "Windows 10"\n', '"windows" in the string dump'),
                            ('const-string "os.arch" "amd64"\n', 'os.arch amd64 in property context')):
            with open(bad, 'w') as f:
                f.write(text)
            control(label, 'strings', base[:-1] + [bad])
        with open(bad, 'w') as f:
            f.write('String "foo.exe_ foo.exe.bak x.exe-y java.util.concurrent.Executor"\n')
        control('.exe mid-filename continuations pass', None, base[:-1] + [bad], expect_pass=True)
        with open(bad, 'w') as f:
            f.write('const-string "x86"\nconst-string "x86_64"\nconst-string "Gesher runs x86_64 and arm64-v8a"\n')
        control('bare arch const-strings pass (string-table entries)', None, base[:-1] + [bad], expect_pass=True)
        with open(bad, 'w') as f:
            f.write('const-string "--instruction-set=x86_64"\n')
        control('x86_64 in flag context still fails', 'strings', base[:-1] + [bad])
        with open(bad, 'w') as f:
            f.write('const-string "x86_64-linux-gnu"\n')
        control('x86_64 target triple still fails', 'strings', base[:-1] + [bad])
        with open(bad, 'w') as f:
            f.write('String "os.arch"\nString "x86"\n')
        control('os.arch key/value on adjacent lines fails', 'strings', base[:-1] + [bad])
        for text, label in (('const-string "x86_64:"\n', 'x86_64 colon form fails'),
                            ('const-string "(x86_64)"\n', 'x86_64 paren form fails'),
                            ('const-string "x86_64.jar"\n', 'x86_64 jar form fails')):
            with open(bad, 'w') as f:
                f.write(text)
            control(label, 'strings', base[:-1] + [bad])

        control('4 KiB-aligned oat segments', 'elf', ['--image-dir', build_image(root, 'align4k', align=4096)] + base[2:])
        control('image_begin not 16 KiB aligned', 'image-header',
                ['--image-dir', build_image(root, 'img4k', four_k_image_begin=True)] + base[2:])
        control('oat_data_begin not alignof(OatHeader) aligned', 'image-header',
                ['--image-dir', build_image(root, 'oatdata2', misaligned_oat_data_begin=True)] + base[2:])
        control('boot image checksum chain broken', 'image-header',
                ['--image-dir', build_image(root, 'chain', bad_chain=True)] + base[2:])
        control('vdex checksums do not match the jars', 'vdex',
                ['--image-dir', build_image(root, 'vdex', stale_vdex=True)] + base[2:])
        control('wrong feature baseline pinned', 'oat-header', base + ['--expect-features', 'a53,crc,lse'])
        control('oatdump reports x86_64 instead of Arm64', 'oatdump',
                ['--image-dir', good, '--jars-dir', jars, '--oatdump', make_oatdump(root, isa='X86_64'),
                 '--strings-dump', os.path.join(root, 'strings.txt')])
        control('oatdump cannot disassemble arm64 (no skip)', 'disassembly',
                ['--image-dir', good, '--jars-dir', jars, '--oatdump', make_oatdump(root, disassemble=False),
                 '--strings-dump', os.path.join(root, 'strings.txt')])
        control('thread register only in later classes still passes', None,
                ['--image-dir', good, '--jars-dir', jars,
                 '--oatdump', make_oatdump(root, tr_late=True, methods=8),
                 '--strings-dump', os.path.join(root, 'strings.txt')], expect_pass=True)
        control('thread register beyond the method budget still passes (floor, not cap)', None,
                ['--image-dir', good, '--jars-dir', jars,
                 '--oatdump', make_oatdump(root, tr_late=True, methods=10),
                 '--strings-dump', os.path.join(root, 'strings.txt')], expect_pass=True)
        control('thread register absent everywhere still fails', 'disassembly',
                ['--image-dir', good, '--jars-dir', jars,
                 '--oatdump', make_oatdump(root, tr_absent=True),
                 '--strings-dump', os.path.join(root, 'strings.txt')])
        control('w19 spelling of the thread register passes', None,
                ['--image-dir', good, '--jars-dir', jars,
                 '--oatdump', make_oatdump(root, tr_w19=True),
                 '--strings-dump', os.path.join(root, 'strings.txt')], expect_pass=True)
        control('hex-only oatdump output still finds the thread register', None,
                ['--image-dir', good, '--jars-dir', jars,
                 '--oatdump', make_oatdump(root, hex_only=True),
                 '--strings-dump', os.path.join(root, 'strings.txt')], expect_pass=True)
        control('hex-only output without the thread register fails', 'disassembly',
                ['--image-dir', good, '--jars-dir', jars,
                 '--oatdump', make_oatdump(root, hex_only=True, no_tr=True),
                 '--strings-dump', os.path.join(root, 'strings.txt')])
        control('hex-only immediate fields do not read as the thread register', 'disassembly',
                ['--image-dir', good, '--jars-dir', jars,
                 '--oatdump', make_oatdump(root, hex_only=True, no_tr=True, fp_words=True),
                 '--strings-dump', os.path.join(root, 'strings.txt')])
        code, out = run_gate('--image-dir', good, '--jars-dir', jars,
                             '--oatdump', make_oatdump(root, hex_only=True, no_tr=True),
                             '--strings-dump', os.path.join(root, 'strings.txt'))
        okk = code == 1 and 'EXHAUSTED' in out
        results.append(('evidence line asserts EXHAUSTED on a full scan', okk))
        print('%s %-62s %s' % ('PASS' if okk else 'FAIL',
              'evidence line asserts EXHAUSTED on a full scan',
              'EXHAUSTED present' if 'EXHAUSTED' in out else 'EXHAUSTED missing'))
        code, out = run_gate('--image-dir', good, '--jars-dir', jars,
                             '--oatdump', make_oatdump(root, hex_only=True, pre_index_only=True),
                             '--strings-dump', os.path.join(root, 'strings.txt'))
        okk = code == 0 and 'GATE PASS' in out
        results.append(('pre-index load from the thread register decodes', okk))
        print('%s %-62s %s' % ('PASS' if okk else 'FAIL',
              'pre-index load from the thread register decodes',
              'GATE PASS' if 'GATE PASS' in out else 'no pass'))
        control('strings check stages jars beside the images', None,
                ['--image-dir', good, '--jars-dir', jars,
                 '--oatdump', make_oatdump(root, require_jars_beside_image=True)],
                expect_pass=True)
        control('extension oat with no compiled code', 'disassembly',
                ['--image-dir', good, '--jars-dir', jars,
                 '--oatdump', make_oatdump(root, no_code_oats=['boot-framework.oat']),
                 '--strings-dump', os.path.join(root, 'strings.txt')])
        oatdump = make_oatdump(root)   # restore
        # host state only in a secondary image's strings (oatdump --image path)
        by_image = {'boot.art': 'String "hello"\n',
                    'boot-core-libart.art': 'String "C:\\\\build\\\\core"\n'}
        control('host state only in boot-core-libart.art strings', 'strings',
                ['--image-dir', good, '--jars-dir', jars,
                 '--oatdump', make_oatdump(root, strings_by_image=by_image)])
        oatdump = make_oatdump(root)   # restore
        with open(bad, 'w') as f:
            f.write('const-string "os.name" "Linux"\n')
        control('os.name Linux with --expect-os-name Mac OS X', 'strings',
                base[:-1] + [bad, '--expect-os-name', 'Mac OS X'])
        control('os.name Mac OS X passes with --expect-os-name', None,
                base + ['--expect-os-name', 'Mac OS X'], expect_pass=True)
        control('concurrent-copying=true oat (GC/read-barrier proof)', 'oat-header',
                ['--image-dir', build_image(root, 'cctrue', cc_true=True)] + base[2:])
        control('primary oat without bootclasspath key', 'oat-header',
                ['--image-dir', build_image(root, 'nobcp', drop_primary_bcp=True)] + base[2:])
        control('secondary oat with a bootclasspath key', 'oat-header',
                ['--image-dir', build_image(root, 'badbcp', bad_secondary_bcp=True)] + base[2:])
        control('primary oat with concurrent-copying=true', 'oat-header',
                ['--image-dir', build_image(root, 'ccprimary', cc_primary_true=True)] + base[2:])
        control('extension checksums with a d-entry for its own jar', 'oat-header',
                ['--image-dir', build_image(root, 'dentry', d_entry_checksums=True)] + base[2:])
        control('chunk-0 primary oat with bootclasspath-checksums key', 'oat-header',
                ['--image-dir', build_image(root, 'ck0sum', chunk0_checksums=True)] + base[2:])
        control('extension bootclasspath is the full BCP, not the dependency', 'oat-header',
                ['--image-dir', build_image(root, 'fullbcp', full_bcp_extension=True)] + base[2:])
        control('secondary oat with bootclasspath-checksums key', 'oat-header',
                ['--image-dir', build_image(root, 'secksum', secondary_checksums=True)] + base[2:])
        control('framework oat dex_file_count above its jar dex count', 'oat-header',
                ['--image-dir', build_image(root, 'baddex', bad_dex_count=True)] + base[2:])
        control('framework oat dex_file_count=1 for a multidex jar', 'oat-header',
                ['--image-dir', build_image(root, 'shortdex', short_dex_count=True)] + base[2:])
        control('chunk-1 primary oat without checksums key (CI 236 shape)', 'oat-header',
                ['--image-dir', build_image(root, 'nocksum1', drop_chunk1_checksums=True)] + base[2:])
        control('chunk-1 primary oat with wrong checksums value', 'oat-header',
                ['--image-dir', build_image(root, 'badcksum1', bad_chunk1_checksums=True)] + base[2:])
        # a reference with fewer classes (the fake lists the same classes for every oat, so use a saved list)
        ref = os.path.join(root, 'ref-classes.txt')
        with open(ref, 'w') as f:
            f.write('0: Ljava/lang/Object; (offset=0x00000001) (type_idx=0) (Initialized) (AllCompiled)\n')
        control('class set differs from a saved reference list', 'classes', base + ['--compare-classes', ref])
        control('same class set passes (--compare-classes dir)', None, base + ['--compare-classes', good], expect_pass=True)

        twin = os.path.join(root, 'twin')
        shutil.copytree(good, twin)
        control('determinism: identical rebuild passes', None, base + ['--compare-dir', twin], expect_pass=True)
        with open(os.path.join(twin, 'boot-framework.vdex'), 'ab') as f:
            f.write(b'\0')
        control('determinism: one differing file fails', 'determinism', base + ['--compare-dir', twin])

        a, b = os.path.join(root, 'bi-a.json'), os.path.join(root, 'bi-b.json')
        ca, cb = os.path.join(root, 'cmd-a.txt'), os.path.join(root, 'cmd-b.txt')

        def write_cmds(path, lines):
            with open(path, 'w') as f:
                f.write('\n'.join(lines) + '\n')

        def write_bi(path, cmds, gc='CMC'):
            run_gate('--write-build-info', path, '--art-commit', 'abc', '--gc', gc,
                     '--dex2oat-cmdlines-file', cmds)

        x86 = ['--runtime-arg -Xms64m --instruction-set=x86_64 --image-format=lz4 --image=/out/framework/x86_64/boot.art --oat-file=/out/framework/x86_64/boot.oat --dex-file=/dist/core-oj.jar --base=0x60000000 --compiler-filter=speed-profile --profile-file=/out/root/boot.prof']
        arm = ['--runtime-arg -Xms64m --instruction-set=arm64 --instruction-set-variant=default --instruction-set-features=default --image-format=lz4 --image=/out/framework/arm64/boot.art --oat-file=/out/framework/arm64/boot.oat --dex-file=/dist/core-oj.jar --base=0x60000000 --compiler-filter=speed-profile --profile-file=/out/root/boot.prof']
        write_cmds(ca, x86)
        write_cmds(cb, arm)
        write_bi(a, ca)
        write_bi(b, cb)
        control('parity: instruction-set-only differences pass', None, base + ['--build-info-a', a, '--build-info-b', b], expect_pass=True)
        write_cmds(cb, [arm[0].replace('--compiler-filter=speed-profile', '--compiler-filter=speed')])
        write_bi(b, cb)
        control('parity: a flipped shared flag in the arm64 command line fails', 'parity', base + ['--build-info-a', a, '--build-info-b', b])
        write_cmds(cb, arm + arm)
        write_bi(b, cb)
        control('parity: invocation count differs', 'parity', base + ['--build-info-a', a, '--build-info-b', b])
        write_cmds(cb, [])
        write_bi(b, cb)
        control('parity: no command lines recorded fails', 'parity', base + ['--build-info-a', a, '--build-info-b', b])
        write_cmds(cb, arm)
        write_bi(b, cb, gc='CC')
        # The build-info fields are recorded evidence, not compared: parity
        # proves command-line agreement; the GC/read-barrier property itself
        # is proven against the artifacts by the concurrent-copying control.
        control('parity: build-info GC field alone does not gate (cmdlines match)', None,
                base + ['--build-info-a', a, '--build-info-b', b], expect_pass=True)
    finally:
        shutil.rmtree(root, ignore_errors=True)

    failed = [l for l, ok in results if not ok]
    # _cap pinning control (945be9f0): head+tail preserved.
    import importlib.util as _ilu
    _spec = _ilu.spec_from_file_location('gate_mod', os.path.join(os.path.dirname(os.path.abspath(__file__)), 'gate.py'))
    _gm = _ilu.module_from_spec(_spec); _spec.loader.exec_module(_gm)
    _long = 'HEADERR Unknown argument\n' + 'x' * 5000 + '\nTAILERR end'
    _capped = _gm._cap(_long)
    assert 'HEADERR' in _capped and 'TAILERR' in _capped and len(_capped) <= 2100, 'cap pinning failed'
    assert _gm._cap('short') == 'short'
    print('PASS cap pinning control')
    print('\n%d controls, %d behaved, %d did not' % (len(results), len(results) - len(failed), len(failed)))
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())

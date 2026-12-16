import os, shutil, struct, subprocess, sys, zipfile, filecmp

W = '/root/ziptest'
ROOT = '/path/to/metrodash'
PART = 0xA1C4 * 0x1000
SUB = 0xCC * 0x1000
SECTOR = 0x800
shutil.rmtree(W, ignore_errors=True)
os.makedirs(W + '/src/zlib')
os.makedirs(W + '/src/lzma')
for f in ('iso2god.c', 'iso2god.h', 'god_template.h', 'zipiso.c', 'zipiso.h', 'sevenzip.c', 'rarpack.cpp'):
    shutil.copy(ROOT + '/src/dash/' + f, W + '/src/')
shutil.copytree(ROOT + '/src/dash/unrar', W + '/src/unrar')
for f in os.listdir(ROOT + '/src/dash/zlib'):
    shutil.copy(ROOT + '/src/dash/zlib/' + f, W + '/src/zlib/')
for f in os.listdir(ROOT + '/src/dash/lzma'):
    shutil.copy(ROOT + '/src/dash/lzma/' + f, W + '/src/lzma/')
shutil.copy(ROOT + '/tests/ziptest/harness.c', W + '/src/')
# the same files as src/dash/CMakeLists.txt (UNRAR_FILES)
UNRAR = ('strlist strfn pathfn smallfn global file filefn filcreat archive arcread unicode system crypt crc rawread encname resource '
         'match timefn rdwrfn consio options errhnd rarvm secpassword rijndael getbits sha1 sha256 blake2s hash extinfo extract '
         'volume list find unpack headers threadpool rs16 cmddata ui largepage filestr scantree dll qopen')
subprocess.run('cd %s/src && gcc -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -c iso2god.c zipiso.c sevenzip.c harness.c && '
               'gcc -O2 -w -c zlib/adler32.c zlib/crc32.c zlib/inflate.c zlib/inftrees.c zlib/inffast.c zlib/zutil.c && '
               'gcc -O2 -w -DZ7_NO_METHODS_FILTERS -c lzma/7zArcIn.c lzma/7zBuf.c lzma/7zCrc.c lzma/7zCrcOpt.c lzma/7zDec.c lzma/7zStream.c '
               'lzma/Bcj2.c lzma/CpuArch.c lzma/LzmaDec.c lzma/Lzma2Dec.c && '
               # unrar (patched for the console, see src/dash/unrar) on the PC, and rarpack.cpp with the sanitizers
               'for f in %s; do g++ -std=gnu++17 -O1 -w -DRARDLL -DSILENT -D_UNIX -DFILE_USE_OPEN -DRAR_PC_TEST -c unrar/$f.cpp '
               '-o unrar_$f.o || exit 1; done; '
               'g++ -std=gnu++17 -O2 -g -Wall -Wextra -DRARDLL -DSILENT -D_UNIX -DFILE_USE_OPEN -DRAR_PC_TEST '
               '-fsanitize=address,undefined -c rarpack.cpp && '
               'g++ -fsanitize=address,undefined *.o -o ../harness -lpthread' % (W, UNRAR), shell=True, check=True)

def image(path, root, data_end, total, xex_late=False):
    """A disc image: the volume at root, files up to data_end (from root), filling up to total (from root)."""
    with open(path, 'wb') as f:
        f.truncate(root + total)

        def put(at, data):
            f.seek(root + at)
            f.write(data)

        # filling and data that differ from block to block
        seed = os.urandom(1 << 20)
        at = 0x40000
        n = 0
        while at < total:
            put(at, (struct.pack('>Q', n) + seed)[:min(len(seed), total - at)])
            at += 7 << 20
            n += 1
        xex_sector = (data_end - 0x10000) // SECTOR if xex_late else 0x30
        big_sector, big_size = 0x80, data_end - 0x80 * SECTOR - (0x20000 if xex_late else 0)

        def entry(sector, size, attr, name):
            e = struct.pack('<HHIIBB', 0, 0, sector, size, attr, len(name)) + name
            return e + b'\xff' * (-len(e) % 4)

        root_sector = (data_end - 0x18000) // SECTOR if xex_late else 0x22
        table = entry(xex_sector, 0x6000, 0x80, b'default.xex') + entry(big_sector, big_size, 0x80, b'big.bin')
        put(0x20 * SECTOR, b'MICROSOFT*XBOX*MEDIA' + struct.pack('<II', root_sector, SECTOR))
        put(root_sector * SECTOR, table + b'\xff' * (SECTOR - len(table)))
        xex = bytearray(os.urandom(0x6000))
        xex[:4] = b'XEX2'
        struct.pack_into('>I', xex, 0x14, 1)
        struct.pack_into('>II', xex, 0x18, 0x00040006, 0x100)
        struct.pack_into('>IIIIBBBB', xex, 0x100, 0x1234ABCD, 1, 1, 0x4B4E1234, 2, 0, 1, 1)
        put(xex_sector * SECTOR, bytes(xex))


def tree(path):
    out = {}
    for d, _, files in os.walk(path):
        for f in files:
            p = os.path.join(d, f)
            out[os.path.relpath(p, path)] = p
    return out


def same(a, b):
    ta, tb = tree(a), tree(b)
    if sorted(ta) != sorted(tb):
        return 'file lists differ: %s / %s' % (sorted(ta), sorted(tb))
    bad = [k for k in ta if not filecmp.cmp(ta[k], tb[k], shallow=False)]
    return 'differ: %s' % bad if bad else 'identical (%d files)' % len(ta)


def run(*args):
    r = subprocess.run([W + '/harness'] + list(args), capture_output=True, text=True)
    print('   ', r.stdout.strip(), r.stderr[-3000:])
    return r.returncode


def pack(iso, zpath, method, zip64=False, extra=True):
    with zipfile.ZipFile(zpath, 'w', method, compresslevel=1) as zf:
        if extra:
            zf.writestr('readme.txt', 'x')
            zf.writestr('__MACOSX/._game.iso', 'x')
        with open(iso, 'rb') as src, zf.open('Folder/Some Game (Europe).iso', 'w', force_zip64=zip64) as dst:
            shutil.copyfileobj(src, dst, 1 << 20)


failures = 0
cases = [
    # name, root, data end, volume length, method, zip64, xex late
    ('small-root0-stored', 0, 3 << 20, 4 << 20, zipfile.ZIP_STORED, False, False),
    ('two-parts-trim', 0x2080000, PART + (5 << 20) + 123 * SECTOR, 3 * PART + 99 * SECTOR, zipfile.ZIP_DEFLATED, False, True),
    ('xgd2-offset-zip64', 0xFD90000, (9 << 20), PART + (1 << 20), zipfile.ZIP_DEFLATED, True, False),
    ('ends-on-part', 0x2080000, PART - SECTOR, PART, zipfile.ZIP_DEFLATED, False, False),
    ('ends-on-subpart', 0, 2 * SUB - SECTOR, 5 * SUB, zipfile.ZIP_DEFLATED, False, True),
    ('offset-18300000', 0x18300000, 2 << 20, 3 << 20, zipfile.ZIP_DEFLATED, False, False),
    ('over-4GB', 0xFD90000, 600 << 20, (4400 << 20), zipfile.ZIP_DEFLATED, True, False),
]
for name, root, end, total, method, zip64, late in cases:
    print(name)
    d = '%s/%s' % (W, name)
    os.makedirs(d)
    iso, zp = d + '/game.iso', d + '/game.zip'
    image(iso, root, end, total, late)
    pack(iso, zp, method, zip64)
    a = run('iso', iso, d + '/plain')
    b = run('zip', zp, d + '/zipped', d + '/work')
    verdict = same(d + '/plain', d + '/zipped')
    print('    ->', verdict)
    failures += a != 0 or b != 0 or not verdict.startswith('identical')
    if name == 'two-parts-trim':
        print('    install again over it')
        shutil.rmtree(d + '/work')
        failures += run('zip', zp, d + '/zipped', d + '/work') != 0
        verdict = same(d + '/plain', d + '/zipped')
        print('    ->', verdict)
        failures += not verdict.startswith('identical')
        for label, change in (('damaged middle', len), ('cut short', None), ('cancelled', 0)):
            shutil.rmtree(d + '/work', ignore_errors=True)
            data = bytearray(open(zp, 'rb').read())
            bad = d + '/bad.zip'
            extra = []
            if label == 'damaged middle':
                data[len(data) // 2] ^= 0x55
            elif label == 'cut short':
                data = data[:len(data) // 2]
            else:
                extra = ['cancel']
            open(bad, 'wb').write(data)
            print('   ', label)
            r = run('zip', bad, d + '/zipped', d + '/work', *extra)
            verdict = same(d + '/plain', d + '/zipped')
            print('    -> refused' if r else '    -> NOT refused', '; the installed one:', verdict)
            failures += r == 0 or not verdict.startswith('identical')
        # a wrong checksum alone
        shutil.rmtree(d + '/work', ignore_errors=True)
        data = bytearray(open(zp, 'rb').read())
        i = data.rfind(b'PK\x01\x02')
        data[i + 16] ^= 1
        open(d + '/bad.zip', 'wb').write(data)
        print('    wrong checksum')
        failures += run('zip', d + '/bad.zip', d + '/zipped', d + '/work') == 0
    shutil.rmtree(d)
# 7z: the same images, packed by 7-Zip with LZMA2 and with LZMA, and stored, the image after another file of a solid block
print('7z')
sevens = [
    ('7z-lzma2-solid', ['-m0=lzma2', '-mx=1'], True),
    ('7z-lzma', ['-m0=lzma', '-mx=1'], True),
    ('7z-stored', ['-m0=copy'], True),
    ('7z-lzma2-alone', ['-m0=lzma2', '-mx=3'], False),
]
for name, flags, with_extra in sevens:
    print(name)
    d = '%s/%s' % (W, name)
    os.makedirs(d + '/in/Folder')
    image(d + '/in/Folder/Some Game (Europe).iso', 0x2080000, PART + (5 << 20) + 123 * SECTOR, 3 * PART + 99 * SECTOR, True)
    plain = d + '/plain'
    run('iso', d + '/in/Folder/Some Game (Europe).iso', plain)
    if with_extra:
        # sorted before the image, so that it comes first in the solid block
        open(d + '/in/Folder/0 readme.txt', 'w').write('x' * 100000)
    sz = d + '/game.7z'
    subprocess.run(['7z', 'a', '-bd', '-y'] + flags + [sz, d + '/in/Folder'], check=True, capture_output=True)
    r = run('zip', sz, d + '/out', d + '/work')
    verdict = same(plain, d + '/out')
    print('    ->', verdict)
    failures += r != 0 or not verdict.startswith('identical')
    if name == '7z-lzma2-solid':
        data = bytearray(open(sz, 'rb').read())
        for label, bad in (('damaged middle', None), ('cut short', None)):
            shutil.rmtree(d + '/work', ignore_errors=True)
            shutil.rmtree(d + '/out', ignore_errors=True)
            copy = bytearray(data)
            if label == 'damaged middle':
                copy[len(copy) // 3] ^= 0x55
            else:
                copy = copy[:len(copy) // 2]
            open(d + '/bad.7z', 'wb').write(copy)
            print('   ', label)
            r = run('zip', d + '/bad.7z', d + '/out', d + '/work')
            print('    -> refused' if r else '    -> NOT refused')
            failures += r == 0
        shutil.rmtree(d + '/work', ignore_errors=True)
        print('    cancelled')
        r = run('zip', sz, d + '/out2', d + '/work', 'cancel')
        failures += r == 0
    shutil.rmtree(d)
# RAR: no RAR packer here (its license forbids making them), so archives are written by hand, files stored. That tests the
# reading, the reader's 64-bit offsets, the skipping of earlier files and the checksum; the unpacking methods are unrar's own and
# are not tried.
import zlib


def vint(n):
    out = bytearray()
    while True:
        b = n & 0x7F
        n >>= 7
        out.append(b | (0x80 if n else 0))
        if not n:
            return bytes(out)


def file_crc(path):
    crc = 0
    with open(path, 'rb') as f:
        while True:
            block = f.read(1 << 20)
            if not block:
                return crc
            crc = zlib.crc32(block, crc)


def rar5_block(kind, flags, body, data_size=None):
    head = vint(kind) + vint(flags | (2 if data_size is not None else 0)) + (vint(data_size) if data_size is not None else b'') + body
    head = vint(len(head)) + head
    return struct.pack('<I', zlib.crc32(head)) + head


def rar5(out, files, dirs=()):
    """files: (name, path) stored; written to out."""
    with open(out, 'wb') as f:
        f.write(b'Rar!\x1a\x07\x01\x00')
        f.write(rar5_block(1, 0, vint(0)))
        for name in dirs:
            f.write(rar5_block(2, 0, vint(0x01) + vint(0) + vint(0x10) + vint(0) + vint(1) + vint(len(name)) + name.encode()))
        for name, path in files:
            size = os.path.getsize(path)
            body = (vint(0x04) + vint(size) + vint(0x20) + struct.pack('<I', file_crc(path)) + vint(0) + vint(1) + vint(len(name)) +
                    name.encode())
            f.write(rar5_block(2, 0, body, size))
            with open(path, 'rb') as src:
                shutil.copyfileobj(src, f, 1 << 20)
        f.write(rar5_block(5, 0, vint(0)))


def rar4(out, files):
    with open(out, 'wb') as f:
        f.write(b'Rar!\x1a\x07\x00')
        main = struct.pack('<BHH', 0x73, 0, 13) + b'\0' * 6
        f.write(struct.pack('<H', zlib.crc32(main) & 0xFFFF) + main)
        for name, path in files:
            size = os.path.getsize(path)
            large = size >= 1 << 32
            flags = 0x8000 | (0x100 if large else 0)
            nm = name.encode()
            head = (struct.pack('<BHH', 0x74, flags, 32 + len(nm) + (8 if large else 0)) +
                    struct.pack('<IIBIIBBHI', size & 0xFFFFFFFF, size & 0xFFFFFFFF, 3, file_crc(path), 0x5A8E0000, 20, 0x30, len(nm), 0x20))
            if large:
                head += struct.pack('<II', size >> 32, size >> 32)
            head += nm
            f.write(struct.pack('<H', zlib.crc32(head) & 0xFFFF) + head)
            with open(path, 'rb') as src:
                shutil.copyfileobj(src, f, 1 << 20)
        f.write(bytes.fromhex('c43d7b00400700'))


print('rar')
for name, writer in (('rar5', rar5), ('rar4', rar4)):
    print(name)
    d = '%s/%s' % (W, name)
    os.makedirs(d + '/in')
    img = d + '/in/Some Game (Europe).iso'
    image(img, 0x2080000, PART + (5 << 20) + 123 * SECTOR, 3 * PART + 99 * SECTOR, True)
    plain = d + '/plain'
    run('iso', img, plain)
    open(d + '/readme.txt', 'w').write('x' * 100000)
    rr = d + '/game.rar'
    files = [('Folder/0 readme.txt', d + '/readme.txt'), ('Folder/Some Game (Europe).iso', img)]
    writer(rr, files)
    r = run('zip', rr, d + '/out', d + '/work')
    verdict = same(plain, d + '/out')
    print('    ->', verdict)
    failures += r != 0 or not verdict.startswith('identical')
    data = bytearray(open(rr, 'rb').read())
    for label in ('damaged middle', 'cut short'):
        shutil.rmtree(d + '/work', ignore_errors=True)
        shutil.rmtree(d + '/out', ignore_errors=True)
        copy = bytearray(data)
        if label == 'damaged middle':
            copy[len(copy) // 3] ^= 0x55
        else:
            copy = copy[:len(copy) // 2]
        open(d + '/bad.rar', 'wb').write(copy)
        print('   ', label)
        r = run('zip', d + '/bad.rar', d + '/out', d + '/work')
        print('    -> refused' if r else '    -> NOT refused')
        failures += r == 0
    shutil.rmtree(d + '/work', ignore_errors=True)
    print('    cancelled')
    r = run('zip', rr, d + '/out2', d + '/work', 'cancel')
    failures += r == 0
    shutil.rmtree(d)
print('FAILURES:', failures)

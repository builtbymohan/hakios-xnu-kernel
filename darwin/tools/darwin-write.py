#!/usr/bin/env python3
"""Write an image into the phone's darwin partition, and nowhere else, from Android (adb, root).

usage:
  darwin-write.py check                 darwin's identity, read from the phone now                (writes nothing)
  darwin-write.py sum   BLOCK COUNT     sha256 of COUNT blocks of darwin from BLOCK                (writes nothing)
  darwin-write.py plan  IMAGE BLOCK     every check `write` makes, and the command it would run    (writes nothing)
  darwin-write.py write IMAGE BLOCK     with DARWIN_WRITE=yes: IMAGE at darwin's block BLOCK, read back and compared
  darwin-write.py zero  BLOCK COUNT     with DARWIN_WRITE=yes: zeros over COUNT blocks, read back and compared
  darwin-write.py selftest              the refusals, against this tool's own checks and a GPT read now (writes nothing)

darwin is the port's own partition, made on the phone when the port was set up. Which one it is -- its
logical unit, its number and LBAs, its type and unique GUIDs -- is that phone's and is kept beside its
other files, never in the repository: firmware/BOARD/darwin.json (BOARD: DARWIN_BOARD, or the only device
package here with a uefi { } node). Blocks are darwin's own, 4096 bytes, counted from its start.

darwin has two parts with one writer each. The system part, blocks 0 to SYSTEM_END - 1, is this tool's:
the iOS system image the kernel mounts as its root, read only (darwin/tools/mkimage26.py). The rest is the
running kernel's, the one place it may write (bsd/dev/board/ufs.c, UFS_WRITE_FIRST, ufs_write=1): the
data iOS keeps between runs. This tool never writes there.

What it takes to write:
  - darwin is what darwin.json says, read at the time of the write: the GPT of its logical unit (header and
    table CRCs right; its entry named darwin with those GUIDs and LBAs; no other entry over any of it),
    /dev/block/by-name/darwin being that partition, whose number, name, start and size in sysfs and whose
    size by blockdev say the same. Anything else: no write.
  - the blocks lie inside the system part. Anything else: no write.
  - the write goes to /dev/block/by-name/darwin only, by dd with seek and count in blocks of 4096, a chunk
    at a time (DARWIN_CHUNK_MIB, 64 MiB unless set): one adb push of a whole system image (5.6 GiB)
    fails part-way ('65544-byte write failed: Undefined error: 0'), and on chenfeng even a 256 MiB push
    dropped USB ('failed to read copy response: EOF', then 'no devices/emulators found'). The phone need
    never hold more than one chunk. A disconnect anywhere -- push, sha256, dd, read-back -- waits for the
    device to come back (DARWIN_WAIT_SECS, 180 unless set; adb's server is restarted once while waiting)
    and retries with backoff (DARWIN_ATTEMPTS, 8 unless set). Each chunk's copy on the phone has its
    sha256 checked before its dd, and the chunk in place is sha256-checked after; in the same shell,
    right before dd, the name is checked again to be darwin's node, of darwin's size. Never the whole
    unit or anything else. A chunk already in place whole is skipped, so re-running the same write after
    a disconnect (or Ctrl-C) resumes where it stopped instead of starting over.
  - afterwards the blocks are read back and their sha256 has to be the image's.

Every attempt, refused or done, goes into logs/darwin-write.log.
"""
import binascii
import hashlib
import json
import os
import struct
import subprocess
import sys
import tempfile
import time
import uuid

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.realpath(__file__))))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
try:
    import boards  # noqa: E402
except ModuleNotFoundError as e:
    # boards.py sits beside boardfile.py/devicetree.py in tools/; one of them missing
    # means this checkout is not the whole tree (a partial/wrong-branch reset), not a
    # path problem here -- say so instead of a bare traceback.
    sys.exit(f'darwin-write: {e.name} is missing beside tools/boards.py: '
             'this checkout is incomplete, fetch and reset it whole, then retry')

NAME = 'darwin'
BS = 4096
SYSTEM_END = 3145728            # where the kernel's part begins: UFS_WRITE_FIRST of bsd/dev/board/ufs.c (12 GiB)
DEV = '/dev/block/by-name/darwin'
TMP = '/data/local/tmp/darwin-write.img'
CHUNK_BLOCKS = max(1, int(os.environ.get('DARWIN_CHUNK_MIB', '64'))) * (1 << 20) // BS
ATTEMPTS = max(1, int(os.environ.get('DARWIN_ATTEMPTS', '8')))
WAIT_SECS = max(0, int(os.environ.get('DARWIN_WAIT_SECS', '180')))
LOG = os.path.join(ROOT, 'logs', 'darwin-write.log')


def the_board():
    named = os.environ.get('DARWIN_BOARD')
    if named:
        return named
    found = [n for n, b in boards.usable(None, 'darwin-write')[1].items() if 'uefi' in b]
    if len(found) != 1:
        sys.exit('darwin-write: which phone? DARWIN_BOARD=NAME')
    return found[0]


def load_identity():
    """darwin as the port's set-up found it on this phone: firmware/BOARD/darwin.json"""
    path = os.path.join(ROOT, 'firmware', the_board(), 'darwin.json')
    try:
        with open(path) as f:
            d = json.load(f)
    except OSError:
        sys.exit(f'darwin-write: no {path}: which partition darwin is on this phone is written there when the '
                 f'port is set up (lun, partition, first, last, type, unique, node)')
    return (d['lun'], d['partition'], d['first'], d['last'], d['type'].upper(), d['unique'].upper(), d['node'])


LUN, PARTN, FIRST, LAST, TYPE, UNIQUE, NODE = load_identity()
BLOCKS = LAST - FIRST + 1
UNIT = NODE.rstrip('0123456789')                        # /dev/block/sda34 -> /dev/block/sda
UNIT_NAME = os.path.basename(UNIT)


class Refused(Exception):
    pass


def log(line):
    os.makedirs(os.path.dirname(LOG), exist_ok=True)
    with open(LOG, 'a') as f:
        f.write('%s %s\n' % (time.strftime('%Y-%m-%d %H:%M:%S'), line))
    print('darwin-write: ' + line)


DISCONNECT = ('no devices/emulators found', 'device offline', 'device not found',
              'failed to read copy response', 'eof', 'connection reset', 'broken pipe',
              'transport endpoint', 'undefined error')


def is_disconnect(text):
    """adb lost the phone (USB drop), as opposed to the phone refusing: worth waiting and retrying."""
    t = (text or '').lower()
    return any(m in t for m in DISCONNECT)


def backoff(attempt):
    """Seconds to wait before retry number attempt (1-based): 2, 5, 10, 20, then 30."""
    return (2, 5, 10, 20)[attempt - 1] if attempt <= 4 else 30


_wait_failed_at = 0.0


def wait_for_device(reason):
    """Wait until adb sees the phone again, restarting adb's server once on the way. Refused if it never does.

    A wait that just timed out is not repeated in full by the next caller for a minute, so the layers
    of retry here cannot stack into hours when the phone is simply unplugged.
    """
    global _wait_failed_at
    if time.time() - _wait_failed_at < 60:
        raise Refused('the phone did not come back (%s)' % reason)
    deadline = time.time() + WAIT_SECS
    restarted = False
    waited = 0
    while True:
        try:
            r = subprocess.run(['adb', 'get-state'], capture_output=True, text=True, timeout=15)
            if r.returncode == 0 and r.stdout.strip() == 'device':
                _wait_failed_at = 0.0
                if waited:
                    log('the phone is back after %d s (%s)' % (waited, reason))
                return
        except (OSError, subprocess.TimeoutExpired):
            pass
        if time.time() >= deadline:
            _wait_failed_at = time.time()
            raise Refused('the phone did not come back within %d s (%s): check the cable, then re-run the '
                          'same command -- chunks already written are skipped' % (WAIT_SECS, reason))
        if not waited:
            log('adb lost the phone (%s); waiting up to %d s for it to come back' % (reason, WAIT_SECS))
        if waited >= 30 and not restarted:
            restarted = True
            log('still no phone after %d s; restarting the adb server' % waited)
            try:
                subprocess.run(['adb', 'kill-server'], capture_output=True, timeout=15)
                subprocess.run(['adb', 'start-server'], capture_output=True, timeout=30)
            except (OSError, subprocess.TimeoutExpired):
                pass
        time.sleep(2)
        waited += 2


def phone(script, binary=False):
    """Run a script in the phone's root shell (on its standard input, as flash-fingerprint.sh does).

    Retried across a USB disconnect: every script run here is safe to run again (reads, rm, and dd of
    the same bytes to the same blocks), so a drop mid-script just waits for the phone and re-runs it.
    """
    for attempt in range(1, ATTEMPTS + 1):
        try:
            r = subprocess.run(['adb', 'shell', 'su -c sh'], input=script.encode(), capture_output=True,
                               timeout=3600)
        except subprocess.TimeoutExpired:
            r = None
        if r is not None and r.returncode == 0:
            return r.stdout if binary else r.stdout.decode(errors='replace')
        text = '' if r is None else (r.stdout + r.stderr).decode(errors='replace')
        if attempt == ATTEMPTS or not (r is None or is_disconnect(text)):
            raise Refused('the phone said %s: %s' % ('nothing (timed out)' if r is None else r.returncode,
                                                     text[-400:]))
        wait_for_device('shell attempt %d' % attempt)
        time.sleep(backoff(attempt))


def phone_bytes(command):
    for attempt in range(1, ATTEMPTS + 1):
        try:
            r = subprocess.run(['adb', 'exec-out', 'su -c "%s"' % command], capture_output=True, timeout=600)
        except subprocess.TimeoutExpired:
            r = None
        if r is not None and r.returncode == 0:
            return r.stdout
        text = '' if r is None else r.stderr.decode(errors='replace')
        if attempt == ATTEMPTS or not (r is None or is_disconnect(text)):
            raise Refused('reading from the phone: exit %s' % ('timed out' if r is None else r.returncode))
        wait_for_device('read attempt %d' % attempt)
        time.sleep(backoff(attempt))


def check_gpt(raw):
    """raw: LUN 0's blocks 1.. (header, then the table). Returns the problems found."""
    bad = []
    hdr = raw[:BS]
    if hdr[:8] != b'EFI PART':
        return ['no GPT header at LBA 1']
    hsize = struct.unpack_from('<I', hdr, 12)[0]
    hcrc = struct.unpack_from('<I', hdr, 16)[0]
    h = bytearray(hdr[:hsize])
    h[16:20] = b'\0\0\0\0'
    if binascii.crc32(bytes(h)) & 0xffffffff != hcrc:
        bad.append('GPT header CRC wrong')
    last_usable = struct.unpack_from('<Q', hdr, 48)[0]
    ent_lba, n, esize = struct.unpack_from('<QII', hdr, 72)
    tcrc = struct.unpack_from('<I', hdr, 88)[0]
    if ent_lba != 2 or esize != 128 or n * esize > len(raw) - BS:
        return bad + ['GPT table not where it was (LBA %d, %d entries of %d)' % (ent_lba, n, esize)]
    table = raw[BS:BS + n * esize]
    if binascii.crc32(table) & 0xffffffff != tcrc:
        bad.append('GPT table CRC wrong')
    if last_usable < LAST:
        bad.append('last usable LBA %d is before darwin\'s end' % last_usable)
    found = []
    for i in range(n):
        e = table[i * esize:(i + 1) * esize]
        if e[:16] == b'\0' * 16:
            continue
        name = e[56:128].decode('utf-16le', errors='replace').rstrip('\0')
        first, last = struct.unpack_from('<QQ', e, 32)
        if name == NAME:
            found.append((i + 1, str(uuid.UUID(bytes_le=e[:16])).upper(), str(uuid.UUID(bytes_le=e[16:32])).upper(),
                          first, last))
        elif first <= LAST and last >= FIRST:
            bad.append('entry %d (%s, LBA %d..%d) overlaps darwin' % (i + 1, name, first, last))
    if len(found) != 1:
        return bad + ['%d entries named darwin' % len(found)]
    num, typ, uniq, first, last = found[0]
    for what, got, want in (('number', num, PARTN), ('type', typ, TYPE), ('unique GUID', uniq, UNIQUE),
                            ('first LBA', first, FIRST), ('last LBA', last, LAST)):
        if got != want:
            bad.append('darwin\'s %s is %s, not %s' % (what, got, want))
    return bad


def identity():
    """darwin's identity, read now. Raises Refused on anything that is not as it was."""
    out = phone('''
echo "node=$(readlink -f %(dev)s)"
echo "lun=$(readlink -f /sys/class/block/%(unit)s/device)"
echo "partition=$(cat /sys/class/block/%(unit)s%(n)d/partition)"
echo "start=$(cat /sys/class/block/%(unit)s%(n)d/start)"
echo "size=$(cat /sys/class/block/%(unit)s%(n)d/size)"
echo "name=$(grep ^PARTNAME= /sys/class/block/%(unit)s%(n)d/uevent | cut -d= -f2)"
echo "bytes=$(blockdev --getsize64 %(dev)s)"
echo "ss=$(blockdev --getss %(unitdev)s)"
''' % {'dev': DEV, 'n': PARTN, 'unit': UNIT_NAME, 'unitdev': UNIT})
    facts = dict(line.split('=', 1) for line in out.split('\n') if '=' in line)
    bad = []
    want = {'node': NODE, 'partition': str(PARTN), 'start': str(FIRST * BS // 512), 'size': str(BLOCKS * BS // 512),
            'name': NAME, 'bytes': str(BLOCKS * BS), 'ss': str(BS)}
    for k, v in want.items():
        if facts.get(k) != v:
            bad.append('%s is %r, not %r' % (k, facts.get(k), v))
    lun = facts.get('lun', '')
    if 'ufshc' not in lun or not lun.endswith(':%d' % LUN):
        bad.append('%s is %r, not logical unit %d of the UFS controller' % (UNIT_NAME, lun, LUN))
    # the GPT: LBA 1 (header) and the table after it (64 entries of 128 bytes: LBA 2..3)
    raw = phone_bytes('dd if=%s bs=%d skip=1 count=3 2>/dev/null' % (UNIT, BS))
    if len(raw) != 3 * BS:
        bad.append('read %d bytes of the GPT, not %d' % (len(raw), 3 * BS))
    else:
        bad += check_gpt(raw)
    if bad:
        raise Refused('darwin is not what it was: ' + '; '.join(bad))
    return 'darwin is %s, entry %d of logical unit %d, LBA %d..%d (%d blocks of %d), %s, %s' % (
        NODE, PARTN, LUN, FIRST, LAST, BLOCKS, BS, TYPE, UNIQUE)


def blocks_ok(block, count):
    """The range rule; raises Refused."""
    if not (isinstance(block, int) and isinstance(count, int)):
        raise Refused('blocks must be whole numbers')
    if count <= 0:
        raise Refused('nothing to write (%d blocks)' % count)
    if block < 0 or block + count > SYSTEM_END:
        raise Refused('blocks %d..%d are not inside the system part (blocks 0..%d): past it is the kernel\'s'
                      % (block, block + count - 1, SYSTEM_END - 1))


def number(s):
    if not s.isdigit():
        raise Refused('%r is not a block number' % s)
    return int(s)


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        while True:
            b = f.read(1 << 20)
            if not b:
                return h.hexdigest()
            h.update(b)


def sha256_zeros(n):
    h = hashlib.sha256()
    z = b'\0' * (1 << 20)
    while n > 0:
        h.update(z[:min(n, len(z))])
        n -= len(z)
    return h.hexdigest()


def phone_sum(block, count):
    blocks_ok_read(block, count)
    out = phone('dd if=%s bs=%d skip=%d count=%d 2>/dev/null | sha256sum\n' % (DEV, BS, block, count))
    return out.split()[0]


def blocks_ok_read(block, count):
    if count <= 0 or block < 0 or block + count > BLOCKS:
        raise Refused('blocks %d..%d are not inside darwin' % (block, block + count - 1))


def guarded(command):
    """command, run only if the name still leads to darwin, checked in the same shell right before it."""
    return ('t=$(readlink -f %(dev)s); s=$(blockdev --getsize64 %(dev)s)\n'
            'if [ "$t" = %(node)s ] && [ "$s" = %(bytes)d ]; then %(cmd)s 2>&1; else echo "REFUSED: $t $s"; exit 3; fi\n'
            % {'dev': DEV, 'node': NODE, 'bytes': BLOCKS * BS, 'cmd': command})


def prepare(image, block):
    size = os.path.getsize(image)
    if size % BS:
        raise Refused('%s is %d bytes, not whole blocks of %d' % (image, size, BS))
    count = size // BS
    blocks_ok(block, count)
    return count


def chunks(count, chunk_blocks=CHUNK_BLOCKS):
    """count blocks as (offset, blocks) pieces of at most chunk_blocks, covering it exactly."""
    return [(off, min(chunk_blocks, count - off)) for off in range(0, count, chunk_blocks)]


def chunk_digest(image, off, count, index, total):
    """sha256 of one chunk of the image, read from the image itself."""
    h = hashlib.sha256()
    with open(image, 'rb') as f:
        f.seek(off * BS)
        left = count * BS
        while left > 0:
            b = f.read(min(1 << 20, left))
            if not b:
                raise Refused('%s ended inside chunk %d of %d' % (image, index, total))
            h.update(b)
            left -= len(b)
    return h.hexdigest()


def in_place(block, off, count, digest):
    """Is this chunk already written whole? That is what makes a re-run resume."""
    try:
        return phone_sum(block + off, count) == digest
    except Refused:
        return False


def write_chunk(image, block, off, count, index, total):
    """One chunk: skip it if already in place, else push it, check its sha256 on the phone, dd it in,
    and check the chunk in place. A USB disconnect at any point waits for the phone and retries."""
    digest = chunk_digest(image, off, count, index, total)
    if in_place(block, off, count, digest):
        log('chunk %d of %d: darwin blocks %d..%d already written whole; skipped (resume)' % (
            index, total, block + off, block + off + count - 1))
        return
    fd, local = tempfile.mkstemp(prefix='darwin-write-chunk-')
    try:
        with os.fdopen(fd, 'wb') as out, open(image, 'rb') as f:
            f.seek(off * BS)
            left = count * BS
            while left > 0:
                b = f.read(min(1 << 20, left))
                if not b:
                    raise Refused('%s ended inside chunk %d of %d' % (image, index, total))
                out.write(b)
                left -= len(b)
        last = ''
        for attempt in range(1, ATTEMPTS + 1):
            try:
                wait_for_device('chunk %d of %d, attempt %d' % (index, total, attempt))
                r = subprocess.run(['adb', 'push', local, TMP], capture_output=True, text=True, timeout=1800)
                if r.returncode != 0:
                    raise Refused('push: %s' % (r.stderr.strip() or r.stdout.strip() or 'exit %d' % r.returncode))
                there = phone('sha256sum %s\n' % TMP).split()[0]
                if there != digest:
                    raise Refused('sha256 on the phone is %s, not %s' % (there, digest))
                dd = ('dd if=%s of=%s bs=%d seek=%d count=%d conv=notrunc,fsync'
                      % (TMP, DEV, BS, block + off, count))
                out = phone(guarded(dd))
                if not in_place(block, off, count, digest):
                    raise Refused('the chunk in place does not sha256 to %s' % digest)
                log('chunk %d of %d: darwin blocks %d..%d written and verified (%s)' % (
                    index, total, block + off, block + off + count - 1, ' '.join(out.split())))
                return
            except subprocess.TimeoutExpired:
                last = 'push timed out'
            except Refused as e:
                last = str(e)
                if in_place(block, off, count, digest):     # the dd landed before the drop
                    log('chunk %d of %d: darwin blocks %d..%d written whole despite: %s' % (
                        index, total, block + off, block + off + count - 1, last))
                    return
            if attempt < ATTEMPTS:
                log('chunk %d of %d: attempt %d failed (%s); waiting, then trying again' % (
                    index, total, attempt, last[-300:]))
                try:
                    wait_for_device('chunk %d of %d' % (index, total))
                except Refused:
                    pass                                    # the next attempt waits again, then refuses
                time.sleep(backoff(attempt))
        raise Refused('chunk %d of %d never arrived whole after %d attempts (%s); re-run the same '
                      'command to resume -- chunks already written are skipped'
                      % (index, total, ATTEMPTS, last[-300:]))
    finally:
        os.unlink(local)
        try:
            phone('rm -f %s\n' % TMP)
        except Refused:
            pass                                            # a leftover chunk file harms nothing; next push overwrites


def cmd_plan(image, block, write=False):
    count = prepare(image, block)
    who = identity()
    digest = sha256_file(image)
    pieces = chunks(count)
    dd = ('dd if=%s of=%s bs=%d seek=BLOCK count=CHUNK conv=notrunc,fsync, %d chunks of at most %d blocks'
          % (TMP, DEV, BS, len(pieces), CHUNK_BLOCKS))
    log('%s: %s (%d blocks, sha256 %s) at darwin blocks %d..%d (bytes %d..%d); %s; would run: %s' % (
        'write' if write else 'plan', image, count, digest, block, block + count - 1, block * BS,
        (block + count) * BS - 1, who, dd))
    if not write:
        return
    if os.environ.get('DARWIN_WRITE') != 'yes':
        raise Refused('DARWIN_WRITE=yes is not set: nothing written')
    identity()                                       # once more, right before the write
    for index, (off, n) in enumerate(pieces, 1):
        write_chunk(image, block, off, n, index, len(pieces))
    back = phone_sum(block, count)
    log('read back blocks %d..%d: sha256 %s -- %s' % (block, block + count - 1, back,
                                                      'the same' if back == digest else 'DIFFERENT'))
    if back != digest:
        raise Refused('what was read back is not what was written')


def cmd_zero(block, count):
    blocks_ok(block, count)
    who = identity()
    dd = 'dd if=/dev/zero of=%s bs=%d seek=%d count=%d conv=notrunc,fsync' % (DEV, BS, block, count)
    log('zero: darwin blocks %d..%d; %s; runs: %s' % (block, block + count - 1, who, dd))
    if os.environ.get('DARWIN_WRITE') != 'yes':
        raise Refused('DARWIN_WRITE=yes is not set: nothing written')
    out = phone(guarded(dd))
    log('dd: ' + ' '.join(out.split()))
    back, want = phone_sum(block, count), sha256_zeros(count * BS)
    log('read back blocks %d..%d: %s' % (block, block + count - 1, 'zeros' if back == want else 'NOT ZEROS ' + back))
    if back != want:
        raise Refused('what was read back is not zeros')


def cmd_selftest():
    """The refusals: each must refuse, and none of them reaches the phone's dd."""
    ok = True
    for count, size, want in ((1, 4, [(0, 1)]), (4, 4, [(0, 4)]), (9, 4, [(0, 4), (4, 4), (8, 1)]),
                              (1372072, CHUNK_BLOCKS, None)):
        got = chunks(count, size)
        good = got == want if want is not None else (
            sum(n for _, n in got) == count and all(n <= size for _, n in got)
            and [off for off, _ in got] == [sum(n for _, n in got[:i]) for i in range(len(got))])
        log('selftest: %d blocks in chunks of %d: %d chunks, %s' % (count, size, len(got),
                                                                    'covering it exactly' if good else 'WRONG'))
        ok &= good
    for block, count, why in ((SYSTEM_END - 1, 2, 'one block into the kernel\'s part'),
                              (SYSTEM_END, 1, 'the kernel\'s first block'),
                              (BLOCKS - 100, 256, 'past darwin\'s end'), (BLOCKS, 1, 'right after darwin'),
                              (-1, 1, 'before darwin'), (0, 0, 'nothing'), (10 ** 12, 1, 'far away')):
        try:
            blocks_ok(block, count)
            log('selftest: %s (blocks %d+%d) was NOT refused' % (why, block, count))
            ok = False
        except Refused as e:
            log('selftest: %s refused: %s' % (why, e))
    for s in ('-5', '1e6', '0x100', ''):
        try:
            number(s)
            ok = False
            log('selftest: block %r was NOT refused' % s)
        except Refused as e:
            log('selftest: block %r refused: %s' % (s, e))
    for text, want in (('adb: error: failed to read copy response: EOF', True),
                       ('adb: no devices/emulators found', True), ('device offline', True),
                       ('REFUSED: /dev/block/sda32 123', False), ('sha256sum: not found', False)):
        got = is_disconnect(text)
        log('selftest: %r is %sa disconnect' % (text, '' if got else 'not '))
        ok &= got == want
    log('selftest: backoff %s; chunk %d blocks (%d MiB), %d attempts, wait %d s' % (
        [backoff(i) for i in range(1, 7)], CHUNK_BLOCKS, CHUNK_BLOCKS * BS // (1 << 20), ATTEMPTS, WAIT_SECS))
    ok &= [backoff(i) for i in range(1, 7)] == [2, 5, 10, 20, 30, 30]
    raw = phone_bytes('dd if=%s bs=%d skip=1 count=3 2>/dev/null' % (UNIT, BS))
    log('selftest: the GPT read now: %s' % ('; '.join(check_gpt(raw)) or 'darwin as it was'))
    ok &= not check_gpt(raw)
    # the same GPT changed in one place at a time: each must be refused
    def entry_off(field):
        return BS + (PARTN - 1) * 128 + field
    for what, off, value in (('a type GUID byte', entry_off(0), None), ('a unique GUID byte', entry_off(20), None),
                             ('the first LBA', entry_off(32), struct.pack('<Q', FIRST - 8)),
                             ('the last LBA', entry_off(40), struct.pack('<Q', LAST + 1)),
                             ('the name', entry_off(56), 'Darwin'.encode('utf-16le'))):
        bad = bytearray(raw)
        if value is None:
            bad[off] ^= 0x01
        else:
            bad[off:off + len(value)] = value
        # with the table's CRC made right again, so that the field itself is what is caught
        n = struct.unpack_from('<I', bad, 80)[0]
        struct.pack_into('<I', bad, 88, binascii.crc32(bytes(bad[BS:BS + n * 128])) & 0xffffffff)
        h = bytearray(bad[:struct.unpack_from('<I', bad, 12)[0]])
        h[16:20] = b'\0\0\0\0'
        struct.pack_into('<I', bad, 16, binascii.crc32(bytes(h)) & 0xffffffff)
        problems = check_gpt(bytes(bad))
        log('selftest: GPT with %s changed: %s' % (what, '; '.join(problems) if problems else 'NOT refused'))
        ok &= bool(problems)
    bad = bytearray(raw)
    bad[BS + (PARTN - 1) * 128 + 40] ^= 0x01                 # without fixing the CRC: the CRC catches it
    problems = check_gpt(bytes(bad))
    log('selftest: GPT with a byte changed and the CRC left: %s' % ('; '.join(problems) or 'NOT refused'))
    ok &= bool(problems)
    log('selftest: %s' % ('every refusal refused, the GPT as it was' if ok else 'FAILED'))
    return ok


def main():
    a = sys.argv[1:]
    try:
        if a == ['check']:
            log('check: ' + identity())
        elif len(a) == 3 and a[0] == 'sum':
            block, count = number(a[1]), number(a[2])
            identity()
            log('sum: darwin blocks %d..%d: sha256 %s (zeros would be %s)' % (block, block + count - 1,
                                                                            phone_sum(block, count),
                                                                            sha256_zeros(count * BS)))
        elif len(a) == 3 and a[0] in ('plan', 'write'):
            cmd_plan(a[1], number(a[2]), write=(a[0] == 'write'))
        elif len(a) == 3 and a[0] == 'zero':
            cmd_zero(number(a[1]), number(a[2]))
        elif a == ['selftest']:
            sys.exit(0 if cmd_selftest() else 1)
        else:
            sys.exit(__doc__)
    except Refused as e:
        log('REFUSED %s: %s' % (' '.join(a), e))
        sys.exit(2)
    except KeyboardInterrupt:
        log('interrupted: re-run the same command to resume -- chunks already written are skipped')
        sys.exit(130)


if __name__ == '__main__':
    main()

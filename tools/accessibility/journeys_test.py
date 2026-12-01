#!/usr/bin/env python3
"""Regression tests for `route --journeys-format binary` and `motis-accessibility journeys-decode`.
Usage: journeys_test.py TMPDIR MOTIS_ACCESSIBILITY [--reference OTHER_MOTIS_ACCESSIBILITY] [-- ROUTE_ARGS...]

Standard library only. Without ROUTE_ARGS: both decoders (`journeys-decode` and journeys_bin.py, written
independently from the README format) on files written by journeys_bin.py's encoder: random rows with every
leg type, an empty file, every cut of a valid file (also at row boundaries) and malformed files.
ROUTE_ARGS are the arguments of a `route --journeys` run without --threads, --out, --origin-* and
--journeys* (for example --data DIR --n-origins N --access A.csv --egress E.csv --direct D.csv
--dep-start-unix-minutes T --max-travel-minutes CAP --reuse-state --with-transfers --with-egress-stop).
With them the script also checks the CLI: CSV (default and explicit) against binary on full, sparse and
empty origin selections, the encoder's bytes against the tool's, the matrix stream and the journey digest
across formats, option errors and a failed write. --reference adds the CSV of another build (for
example the commit before the binary option) as the expected default CSV.
"""
import json
import os
import random
import struct
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import journeys_bin as jb  # noqa: E402

fails = 0


def check(name, ok, detail=''):
    global fails
    print('%s %s %s' % ('PASS' if ok else 'FAIL', name, detail if not ok else ''))
    fails += 0 if ok else 1


def run(*cmd):
    return subprocess.run([str(c) for c in cmd], capture_output=True)


def read(p):
    with open(p, 'rb') as f:
        return f.read()


def write(p, data):
    with open(p, 'wb') as f:
        f.write(data)


def random_csv(rng, n):
    lines = [jb.CSV_HEADER]
    big = [0, 1, -1, 63, 64, -64, -65, 127, 128, (1 << 32) - 1, (1 << 63) - 1, -(1 << 63)]
    num = lambda: rng.choice(big) if rng.random() < 0.1 else rng.randrange(-5, 1 << rng.choice((7, 14, 21, 32)))
    for _ in range(n):
        head = ','.join(str(num()) for _ in range(5))
        if rng.random() < 0.2:
            lines.append(('%s,D+%d\n' % (head, num())).encode())
            continue
        legs = []
        for _ in range(rng.randrange(0, 9)):
            k = rng.choice('ARXF?')
            legs.append({'A': 'A%d>%d+%d', 'R': 'R%d/%d/%d/%d/%d', 'X': 'X%d+%d', 'F': 'F%d>%d+%d', '?': '?'}[k]
                        % tuple(num() for _ in range(jb.RECORDS[k.encode()][0])))
        legs.append('E%d+%d' % (num(), num()))
        lines.append(('%s,%s\n' % (head, ';'.join(legs))).encode())
    return b''.join(lines)


def row_boundaries(data):
    """Offsets right after each complete row (and the header) of a valid binary journey file."""
    out, pos = [len(jb.HEADER)], len(jb.HEADER)
    while data[pos:pos + 1] != b'Z':
        tag = data[pos:pos + 1]
        pos += 1
        for _ in range(jb.RECORDS[tag][0]):
            _, pos = jb.get_varint(data, pos)
        if tag in b'DE':
            out.append(pos)
    return out


def decoders(tool, tmp):
    py = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'journeys_bin.py')
    return (('journeys-decode', lambda i, o: run(tool, 'journeys-decode', '--in', i, '--out', o)),
            ('journeys_bin.py', lambda i, o: run(sys.executable, py, 'decode', i, o)))


def leftovers(tmp):
    return [f for f in os.listdir(tmp) if '.partial' in f]


def expect_rejected(name, decs, tmp, data, out):
    src = os.path.join(tmp, 'bad.bin')
    write(src, data)
    for dname, dec in decs:
        if os.path.exists(out):
            os.remove(out)
        r = dec(src, out)
        check('%s rejects %s, writes nothing' % (dname, name),
              r.returncode == 2 and not os.path.exists(out) and not leftovers(tmp), r.stderr[-300:])


def format_checks(tool, tmp):
    decs = decoders(tool, tmp)
    rng = random.Random(20261201)
    src, out = os.path.join(tmp, 'j.bin'), os.path.join(tmp, 'j.csv')
    for n in (1, 5, 300):
        csv = random_csv(rng, n)
        b = jb.encode(csv)
        write(src, b)
        for dname, dec in decs:
            r = dec(src, out)
            check('%s decodes %d random rows' % (dname, n), r.returncode == 0 and read(out) == csv, r.stderr[-300:])
    empty = jb.HEADER + b'Z' + struct.pack('<QQ', 0, 0)
    check('encoder writes the empty file', jb.encode(jb.CSV_HEADER) == empty)
    write(src, empty)
    for dname, dec in decs:
        r = dec(src, out)
        check('%s decodes a file without rows to the header line' % dname, r.returncode == 0 and read(out) == jb.CSV_HEADER, r.stderr[-300:])

    small = jb.encode(random_csv(rng, 6))
    bounds = row_boundaries(small)
    cuts = 0
    for n in range(len(small)):
        write(os.path.join(tmp, 'cut.bin'), small[:n])
        for dname, dec in decs:
            if os.path.exists(out):
                os.remove(out)
            r = dec(os.path.join(tmp, 'cut.bin'), out)
            cuts += r.returncode == 2 and not os.path.exists(out) and not leftovers(tmp)
    check('both decoders reject all %d cuts of a %d-byte file (%d at row boundaries)' % (len(small), len(small), len(bounds)),
          cuts == 2 * len(small), '%d of %d rejected' % (cuts, 2 * len(small)))

    body, z = small[len(jb.HEADER):-17], small[-17:]
    n_rows, n_bytes = struct.unpack('<QQ', z[1:])
    one_row = jb.encode(jb.CSV_HEADER + b'1,2,3,4,0,D+4\n')
    for name, bad in (
            ('an empty file', b''),
            ('a header only', jb.HEADER),
            ('a bad magic', b'VRJOURNX' + small[8:]),
            ('version 2', jb.MAGIC + struct.pack('<II', 2, 0) + small[16:]),
            ('a reserved field', jb.MAGIC + struct.pack('<II', 1, 1) + small[16:]),
            ('a CSV file', random_csv(rng, 3)),
            ('an unknown tag', jb.HEADER + b'Q' + body + z),
            ('a leg outside a row', jb.HEADER + b'A\x02\x02\x02' + body + b'Z' + struct.pack('<QQ', n_rows, n_bytes + 4)),
            ('an egress outside a row', jb.HEADER + b'E\x02\x02' + body + b'Z' + struct.pack('<QQ', n_rows, n_bytes + 3)),
            ('a row start inside a row', jb.HEADER + b'T\x00\x00\x00\x00\x00' + body + z),
            ('an end record inside a row', jb.HEADER + b'T\x00\x00\x00\x00\x00' + b'Z' + struct.pack('<QQ', 1, 6)),
            ('a trailing byte', small + b'\0'),
            ('a second end record', small + z),
            ('a wrong row count', jb.HEADER + body + b'Z' + struct.pack('<QQ', n_rows + 1, n_bytes)),
            ('a wrong byte count', jb.HEADER + body + b'Z' + struct.pack('<QQ', n_rows, n_bytes - 1)),
            ('a short end record', small[:-1]),
            ('an overlong integer', jb.HEADER + b'D\x80\x00' + one_row[17:-17] + b'Z' + struct.pack('<QQ', 1, len(one_row) - 33 + 1)),
            ('an integer longer than 64 bits', jb.HEADER + b'D' + b'\xff' * 9 + b'\x02' + one_row[17:-17] + b'Z' + struct.pack('<QQ', 1, len(one_row) - 33 + 10)),
            ('an 11-byte integer', jb.HEADER + b'D' + b'\x80' * 10 + b'\x00' + one_row[17:-17] + b'Z' + struct.pack('<QQ', 1, len(one_row) - 33 + 11))):
        expect_rejected(name, decs, tmp, bad, out)
    write(src, small)
    for dname, dec in decs:
        r = dec(src, src)
        check('%s refuses --out == --in' % dname, r.returncode == 2 and read(src) == small, r.stderr[-300:])
        link = os.path.join(tmp, 'hard.bin')
        os.link(src, link)
        r = dec(src, link)
        check('%s refuses a hard link to the input' % dname, r.returncode == 2 and read(src) == small, r.stderr[-300:])
        os.remove(link)
        write(out, b'sentinel')
        write(os.path.join(tmp, 'bad.bin'), small[:-3])
        r = dec(os.path.join(tmp, 'bad.bin'), out)
        check('%s leaves an existing OUT untouched on error' % dname, r.returncode == 2 and read(out) == b'sentinel' and not leftovers(tmp), r.stderr[-300:])
        os.remove(out)


def by_origin(csv):
    """Origin -> its contiguous block of lines; fails on a split origin."""
    lines = csv.split(b'\n')
    assert lines[0] + b'\n' == jb.CSV_HEADER and lines[-1] == b''
    blocks, prev = {}, None
    for line in lines[1:-1]:
        o = line.split(b',', 1)[0]
        if o != prev:
            assert o not in blocks, 'origin %s split' % o
            blocks[o], prev = [], o
        blocks[o].append(line)
    return blocks


def route_checks(tool, ref, tmp, base):
    decs = decoders(tool, tmp)
    out = os.path.join(tmp, 'dec.csv')

    def route(exe, name, sel, extra, threads=1):
        files = {k: os.path.join(tmp, '%s.%s' % (name, k)) for k in ('stream', 'journeys')}
        r = run(exe, 'route', *base, '--threads', threads, '--out', files['stream'], *sel, '--journeys-out', files['journeys'], *extra)
        res = json.loads(r.stderr.splitlines()[-1]) if r.returncode == 0 else None
        return r, res, files

    for sel_name, sel, extra in (('origins 0-39', ['--origin-from', '0', '--origin-to', '40'], []),
                                 ('every 7th of origins 0-99', ['--origin-from', '0', '--origin-to', '100'], ['--journeys-every', '7']),
                                 ('no origin selected (1-3, every 1000)', ['--origin-from', '1', '--origin-to', '4'], ['--journeys-every', '1000'])):
        rc, jc, fc = route(tool, 'c', sel, extra)
        re_, je, fe = route(tool, 'e', sel, extra + ['--journeys-format', 'csv'])
        rb, jbn, fb = route(tool, 'b', sel, extra + ['--journeys-format', 'binary'])
        ok = rc.returncode == re_.returncode == rb.returncode == 0
        check('%s: three runs succeed' % sel_name, ok, (rc.stderr + re_.stderr + rb.stderr)[-500:])
        if not ok:
            continue
        csv, binary = read(fc['journeys']), read(fb['journeys'])
        emitted = jc['journeys']['emitted']
        check('%s: %d rows, %d bytes CSV, %d bytes binary' % (sel_name, emitted, len(csv), len(binary)),
              csv.count(b'\n') == emitted + 1 and jbn['journeys']['emitted'] == emitted)
        if sel_name.startswith('no origin'):
            check('%s: nothing emitted, files hold only header and end record' % sel_name,
                  emitted == 0 and csv == jb.CSV_HEADER and binary == jb.HEADER + b'Z' + bytes(16))
        check('%s: explicit csv writes the default bytes' % sel_name, read(fe['journeys']) == csv)
        check('%s: timing JSON names the format' % sel_name,
              (jc['journeys']['format'], je['journeys']['format'], jbn['journeys']['format']) == ('csv', 'csv', 'binary'))
        same = lambda k: jc['journeys'][k] == jbn['journeys'][k]
        check('%s: journey digest, counts and invalid=0 equal across formats' % sel_name,
              all(same(k) for k in ('digest', 'journeys', 'legs', 'rides', 'labels')) and jbn['journeys']['invalid'] == 0)
        check('%s: matrix stream identical across formats' % sel_name, read(fc['stream']) == read(fb['stream']) == read(fe['stream']))
        check('%s: reference encoder of the CSV gives the binary bytes' % sel_name, jb.encode(csv) == binary)
        decoded = True
        for dname, dec in decs:
            r = dec(fb['journeys'], out)
            decoded &= r.returncode == 0 and read(out) == csv
            check('%s: %s gives the CSV bytes' % (sel_name, dname), r.returncode == 0 and read(out) == csv, r.stderr[-300:])
        if ref:
            rr, jr, fr = route(ref, 'r', sel, extra)
            check('%s: default CSV equals the reference build' % sel_name,
                  rr.returncode == 0 and read(fr['journeys']) == csv and read(fr['stream']) == read(fc['stream'])
                  and jr['journeys']['digest'] == jc['journeys']['digest'], rr.stderr[-300:])
        if emitted >= 2 and decoded:  # cut a file known to be valid
            bounds = row_boundaries(binary)
            for cut_name, n in (('before the end record', len(binary) - 17), ('after the first row', bounds[1]),
                                ('in the middle row boundary', bounds[len(bounds) // 2])):
                expect_rejected('%s: real file cut %s' % (sel_name, cut_name), decs, tmp, binary[:n], out)

    sel = ['--origin-from', '0', '--origin-to', '40']
    rc, jc, fc = route(tool, 'c4', sel, [], threads=4)
    rb, jbn, fb = route(tool, 'b4', sel, ['--journeys-format', 'binary'], threads=4)
    r = decs[0][1](fb['journeys'], out)
    check('4 threads: decoded binary equals CSV per origin',
          rc.returncode == rb.returncode == r.returncode == 0 and by_origin(read(out)) == by_origin(read(fc['journeys'])), r.stderr[-300:])

    stream = os.path.join(tmp, 'x.bin')
    for name, extra, want in (('--journeys-format without --journeys-out', ['--journeys', '--journeys-format', 'binary'], b'needs --journeys-out'),
                              ('an unknown --journeys-format', ['--journeys-out', os.path.join(tmp, 'x.j'), '--journeys-format', 'xml'], b'csv|binary'),
                              ('--journeys-format without a value', ['--journeys-out', os.path.join(tmp, 'x.j'), '--journeys-format'], b'csv|binary'),
                              ('a binary write failure', ['--journeys-out', '/dev/full', '--journeys-format', 'binary'], b'write failed'),
                              ('a CSV write failure', ['--journeys-out', '/dev/full'], b'write failed')):
        r = run(tool, 'route', *base, '--threads', '1', '--out', stream, *sel, *extra)
        check('route rejects %s (exit 2)' % name, r.returncode == 2 and want in r.stderr, r.stderr[-300:])

    # Errors of the default CSV path are those of the reference build; the binary format adds none.
    # Compared: exit status and the last stderr line (earlier lines are timestamped log output).
    err = lambda r: (r.returncode, r.stderr.rstrip(b'\n').rsplit(b'\n', 1)[-1])
    missing = os.path.join(tmp, 'no-such-dir', 'j')
    for name, extra in (('--journeys-out equal to --out', ['--journeys-out', stream]),
                        ('--journeys-out in a missing directory', ['--journeys-out', missing]),
                        ('--journeys with two departures', ['--journeys', '--dep-count', '2']),
                        ('--journeys-every 0', ['--journeys-out', os.path.join(tmp, 'x.j'), '--journeys-every', '0']),
                        ('an unknown option', ['--journeys-out', os.path.join(tmp, 'x.j'), '--no-such-option'])):
        r = run(tool, 'route', *base, '--threads', '1', '--out', stream, *sel, *extra)
        ok = r.returncode != 0
        if ref:
            rr = run(ref, 'route', *base, '--threads', '1', '--out', stream, *sel, *extra)
            ok &= err(rr) == err(r) and err(r)[1].startswith(b'error: ')
        check('route fails on %s as the reference does (exit %d)' % (name, r.returncode), ok, r.stderr[-300:])
        if extra[0] == '--journeys-out' and name.startswith('--journeys-out'):
            rb = run(tool, 'route', *base, '--threads', '1', '--out', stream, *sel, *extra, '--journeys-format', 'binary')
            check('route fails on %s in binary format the same way' % name, err(rb) == err(r), rb.stderr[-300:])

    # Corrupt real predecessors after the search. An earlier version returned
    # exit 3 but left a complete-looking file containing only the valid rows.
    for fmt in ('binary', 'csv'):
        target = os.path.join(tmp, 'previous-' + fmt)
        with open(target, 'wb') as f:
            f.write(b'previous result')
        r = run(tool, 'route', *base, '--threads', '1', '--out', stream,
                '--origin-from', '0', '--origin-to', '2000', '--journeys-tree', 'native',
                '--journeys-fault', 'walk-from', '--journeys-format', fmt, '--journeys-out', target)
        with open(target, 'rb') as f:
            previous = f.read(16)
        check('invalid journeys preserve previous ' + fmt, r.returncode == 3 and previous == b'previous result', r.stderr[-300:])


def main():
    argv = sys.argv[1:]
    base = []
    if '--' in argv:
        base = argv[argv.index('--') + 1:]
        argv = argv[:argv.index('--')]
    tmp, tool = argv[0], argv[1]
    ref = argv[argv.index('--reference') + 1] if '--reference' in argv else None
    os.makedirs(tmp, exist_ok=True)
    format_checks(tool, tmp)
    if base:
        route_checks(tool, ref, tmp, base)
    print('FAILURES %d' % fails)
    sys.exit(1 if fails else 0)


if __name__ == '__main__':
    main()

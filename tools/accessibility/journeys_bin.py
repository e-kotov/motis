#!/usr/bin/env python3
"""Reference reader and writer of the binary journey file (`route --journeys-format binary`).

Usage: journeys_bin.py decode IN.bin OUT.csv    binary journey file -> the CSV `--journeys-format csv` writes
       journeys_bin.py encode IN.csv OUT.bin    journey CSV -> binary journey file

Standard library only, written from the format description in README.md ("Journey file format"),
independently of the C++ writer and of `motis-accessibility journeys-decode`. Like that command,
`decode` checks the whole file, writes OUT only when it is valid and exits 2 on any error. It is
meant for tests and small files; use `journeys-decode` for large ones.
"""
import os
import re
import struct
import sys
import tempfile

MAGIC = b'VRJOURNY'
VERSION = 1
HEADER = MAGIC + struct.pack('<II', VERSION, 0)
CSV_HEADER = b'origin,dest,dep_unix_minutes,minutes,transfers,legs\n'

# tag -> (number of fields, CSV text with one {} per field)
RECORDS = {
    b'D': (6, '{},{},{},{},{},D+{}\n'),
    b'T': (5, '{},{},{},{},{},'),
    b'A': (3, 'A{}>{}+{};'),
    b'R': (5, 'R{}/{}/{}/{}/{};'),
    b'X': (2, 'X{}+{};'),
    b'F': (3, 'F{}>{}+{};'),
    b'?': (0, '?;'),
    b'E': (2, 'E{}+{}\n'),
}
ROW_START, LEGS, ROW_END, END = b'DT', b'ARXF?', b'E', b'Z'


class Invalid(Exception):
    pass


def put_varint(out, v):
    if not -(1 << 63) <= v < (1 << 63):
        raise ValueError('integer outside the signed 64-bit range: %d' % v)
    u = (v << 1) ^ (v >> 63)  # zigzag; Python's >> on a negative int is arithmetic
    u &= (1 << 64) - 1
    while u >= 0x80:
        out.append((u & 0x7F) | 0x80)
        u >>= 7
    out.append(u)


def get_varint(data, pos):
    """Returns (value, next position); raises Invalid on a cut, too long or overlong encoding."""
    u = 0
    for i in range(10):
        if pos + i >= len(data):
            raise Invalid('file ends inside a record at byte %d' % pos)
        c = data[pos + i]
        if i == 9 and c > 1:
            raise Invalid('integer longer than 64 bits at byte %d' % pos)
        u |= (c & 0x7F) << (7 * i)
        if not c & 0x80:
            if c == 0 and i > 0:
                raise Invalid('overlong integer encoding at byte %d' % pos)
            return (u >> 1) ^ -(u & 1), pos + i + 1
    raise AssertionError('unreachable')


def decode(data):
    """Binary journey file (bytes) -> CSV bytes."""
    if len(data) < len(HEADER):
        raise Invalid('file shorter than the %d-byte header' % len(HEADER))
    if data[:8] != MAGIC:
        raise Invalid('magic is not VRJOURNY')
    version, reserved = struct.unpack_from('<II', data, 8)
    if version != VERSION:
        raise Invalid('version %d (this reader reads %d)' % (version, VERSION))
    if reserved != 0:
        raise Invalid('reserved header field is not 0')
    out = [CSV_HEADER.decode()]
    pos, rows, in_row = len(HEADER), 0, False
    while True:
        if pos >= len(data):
            raise Invalid('file ends inside a row' if in_row else 'no end record (file cut or writer did not finish)')
        at, tag = pos, data[pos:pos + 1]
        pos += 1
        if tag not in RECORDS and tag != END:
            raise Invalid('unknown tag %d at byte %d' % (tag[0], at))
        if (tag in ROW_START or tag == END) == in_row:
            raise Invalid('%r %s a row at byte %d' % (tag.decode(), 'inside' if in_row else 'outside', at))
        if tag == END:
            if pos + 16 > len(data):
                raise Invalid('file ends inside the end record')
            n_rows, n_bytes = struct.unpack_from('<QQ', data, pos)
            if n_rows != rows:
                raise Invalid('end record counts %d rows, file has %d' % (n_rows, rows))
            if n_bytes != at - len(HEADER):
                raise Invalid('end record counts %d bytes, file has %d' % (n_bytes, at - len(HEADER)))
            if pos + 16 != len(data):
                raise Invalid('bytes after the end record')
            return ''.join(out).encode()
        n, text = RECORDS[tag]
        fields = []
        for _ in range(n):
            v, pos = get_varint(data, pos)
            fields.append(v)
        out.append(text.format(*fields))
        if tag in ROW_START:
            rows += 1
            in_row = tag == b'T'
        elif tag in ROW_END:
            in_row = False


LEG = re.compile(r'A(-?\d+)>(-?\d+)\+(-?\d+)|R(-?\d+)/(-?\d+)/(-?\d+)/(-?\d+)/(-?\d+)|X(-?\d+)\+(-?\d+)|F(-?\d+)>(-?\d+)\+(-?\d+)|(\?)')


def encode(csv):
    """Journey CSV (bytes) -> binary journey file. Raises ValueError on a line it cannot represent."""
    lines = csv.split(b'\n')
    if lines[0] + b'\n' != CSV_HEADER or lines[-1] != b'':
        raise ValueError('not a journey CSV (header line or final newline missing)')
    out = bytearray(HEADER)
    rows = 0
    for line in lines[1:-1]:
        s = line.decode()
        f = s.split(',')
        if len(f) != 6:
            raise ValueError('bad line %r' % s)
        head = [int(x) for x in f[:5]]
        legs = f[5]
        rows += 1
        m = re.fullmatch(r'D\+(-?\d+)', legs)
        if m:
            out += b'D'
            for v in head + [int(m[1])]:
                put_varint(out, v)
            continue
        out += b'T'
        for v in head:
            put_varint(out, v)
        parts = legs.split(';')
        m = re.fullmatch(r'E(-?\d+)\+(-?\d+)', parts[-1])
        if not m:
            raise ValueError('row does not end with an egress leg: %r' % s)
        for p in parts[:-1]:
            g = LEG.fullmatch(p)
            if not g:
                raise ValueError('bad leg %r in %r' % (p, s))
            tag = p[0].encode()
            out += tag
            vals = [x for x in g.groups() if x is not None and x != '?']
            assert len(vals) == RECORDS[tag][0]
            for v in vals:
                put_varint(out, int(v))
        out += b'E'
        put_varint(out, int(m[1]))
        put_varint(out, int(m[2]))
    payload = len(out) - len(HEADER)
    out += b'Z' + struct.pack('<QQ', rows, payload)
    return bytes(out)


def write_atomically(path, data):
    d = os.path.dirname(os.path.abspath(path))
    fd, tmp = tempfile.mkstemp(prefix=os.path.basename(path) + '.partial-', dir=d)
    try:
        with os.fdopen(fd, 'wb') as f:
            f.write(data)
        os.replace(tmp, path)
    except BaseException:
        os.unlink(tmp)
        raise


def main():
    if len(sys.argv) != 4 or sys.argv[1] not in ('decode', 'encode'):
        print(__doc__.strip().splitlines()[2], file=sys.stderr)
        sys.exit(2)
    cmd, src, dst = sys.argv[1:]
    try:
        with open(src, 'rb') as f:
            data = f.read()
        if os.path.exists(dst) and os.path.samefile(src, dst):
            raise Invalid('%s is the input file' % dst)
        write_atomically(dst, decode(data) if cmd == 'decode' else encode(data))
    except (Invalid, ValueError, OSError) as e:
        print('error: %s' % e, file=sys.stderr)
        sys.exit(2)


if __name__ == '__main__':
    main()

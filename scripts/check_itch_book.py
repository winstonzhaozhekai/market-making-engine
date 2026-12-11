#!/usr/bin/env python3
"""Check the C++ ITCH replay book against an independent rebuild.

Decodes the raw tape from the Nasdaq TotalView-ITCH 5.0 message layouts,
rebuilds one symbol's book, and compares it with bench/itch_book_dump: the
top 5 levels after every replay event, the whole book every N events and at
the end. Stops at the first difference.

    scripts/check_itch_book.py build/release/itch_book_dump \
        data/itch/10302019.AAPL.NASDAQ_ITCH50 AAPL [--full-every N]

The AAPL day takes ~70 s, almost all of it the C++ full-book dumps (up to
3,729 levels per side; a full dump is O(levels^2)). Raise N to go faster.
"""
import bisect
import collections
import struct
import subprocess
import sys

# ITCH 5.0 bodies (after the 2-byte length prefix). Every message starts with
# type(1) stock_locate(2) tracking(2) timestamp(6); fields below start at 11.
ADD = struct.Struct(">QcI8sI")        # ref, side, shares, stock, price
EXEC = struct.Struct(">QIQ")          # ref, shares, match
EXEC_PX = struct.Struct(">QIQcI")     # ref, shares, match, printable, price
CANCEL = struct.Struct(">QI")         # ref, canceled shares
DELETE = struct.Struct(">Q")          # ref
REPLACE = struct.Struct(">QQII")      # old ref, new ref, shares, price
TRADE = struct.Struct(">QcI8sIQ")     # ref, side, shares, stock, price, match
TOP = 5


class Book:
    def __init__(self):
        self.orders = {}                       # ref -> [is_bid, ticks, shares]
        self.levels = ({}, {})                 # per side: ticks -> [shares, orders]
        self.keys = ([], [])                   # sorted best-first: bids as -ticks
        self.anomalies = collections.Counter()

    def _level(self, is_bid, ticks, d_shares, d_orders):
        side = self.levels[is_bid]
        lvl = side.get(ticks)
        if lvl is None:
            lvl = side[ticks] = [0, 0]
            bisect.insort(self.keys[is_bid], -ticks if is_bid else ticks)
        lvl[0] += d_shares
        lvl[1] += d_orders
        if lvl[1] == 0:
            if lvl[0] != 0:
                self.anomalies["level emptied with shares left"] += 1
            del side[ticks]
            keys = self.keys[is_bid]
            del keys[bisect.bisect_left(keys, -ticks if is_bid else ticks)]

    def add(self, ref, is_bid, ticks, shares):
        if ref in self.orders:
            self.anomalies["duplicate order ref"] += 1
        self.orders[ref] = [is_bid, ticks, shares]
        self._level(is_bid, ticks, shares, 1)

    def reduce(self, ref, shares):
        o = self.orders[ref]
        if shares > o[2]:
            self.anomalies["reduce beyond remaining"] += 1
            shares = o[2]
        o[2] -= shares
        if o[2] == 0:
            del self.orders[ref]
            self._level(o[0], o[1], -shares, -1)
        else:
            self._level(o[0], o[1], -shares, 0)

    def delete(self, ref):
        o = self.orders.pop(ref)
        self._level(o[0], o[1], -o[2], -1)

    def top(self, is_bid):
        side = self.levels[is_bid]
        return [(abs(k), side[abs(k)][0]) for k in self.keys[is_bid][:TOP]]

    def full(self, is_bid):
        side = self.levels[is_bid]
        return [(abs(k), side[abs(k)][0], side[abs(k)][1]) for k in self.keys[is_bid]]


def to_ticks(price_x10000, anomalies):
    if price_x10000 % 100:
        anomalies["sub-cent price"] += 1
    return max(1, (price_x10000 + 50) // 100) if price_x10000 else 0


def events(tape, symbol, book, stats):
    """Yield (exchange_ns, msg_type, ref) of the last message of each replay event.

    An event is every book message sharing one exchange timestamp.
    """
    sym = symbol.encode().ljust(8)
    locate = None
    pending = None
    pos, end = 0, len(tape)
    while pos < end:
        length = int.from_bytes(tape[pos:pos + 2], "big")
        body = tape[pos + 2:pos + 2 + length]
        pos += 2 + length
        kind = body[0:1]
        if kind == b"R" and body[11:19] == sym:
            locate = int.from_bytes(body[1:3], "big")
        if locate is None or int.from_bytes(body[1:3], "big") != locate or kind in (b"R", b"S", b"H"):
            continue
        ns = int.from_bytes(body[5:11], "big")
        if pending and ns != pending[0]:
            yield pending
            pending = None
        stats["msg " + kind.decode()] += 1
        orders, an = book.orders, book.anomalies
        if kind in (b"A", b"F"):
            ref, side, shares, _, price = ADD.unpack_from(body, 11)
            book.add(ref, side == b"B", to_ticks(price, an), shares)
        elif kind == b"E":
            ref, shares, _ = EXEC.unpack_from(body, 11)
            if ref not in orders:
                an["execute unknown ref"] += 1
                continue
            book.reduce(ref, shares)
        elif kind == b"C":
            ref, shares, _, _, _ = EXEC_PX.unpack_from(body, 11)
            if ref not in orders:
                an["execute unknown ref"] += 1
                continue
            book.reduce(ref, shares)
        elif kind == b"X":
            ref, shares = CANCEL.unpack_from(body, 11)
            if ref not in orders:
                an["cancel unknown ref"] += 1
                continue
            book.reduce(ref, shares)
        elif kind == b"D":
            (ref,) = DELETE.unpack_from(body, 11)
            if ref in orders:
                book.delete(ref)
            else:
                an["delete unknown ref"] += 1
                continue
        elif kind == b"U":
            old, new, shares, price = REPLACE.unpack_from(body, 11)
            if old not in orders:
                an["replace unknown ref"] += 1
                continue
            is_bid = orders[old][0]
            book.delete(old)
            book.add(new, is_bid, to_ticks(price, an), shares)
        elif kind == b"P":
            ref, side, _, _, _, _ = TRADE.unpack_from(body, 11)
            stats["P side " + side.decode()] += 1
        else:
            continue
        pending = ns, kind.decode(), ref
    if pending:
        yield pending


def parse_top(field):
    return [tuple(map(int, t.split(":"))) for t in field.split()]


def main():
    args = sys.argv[1:]
    full_every = "1000"
    if "--full-every" in args:
        i = args.index("--full-every")
        full_every = args[i + 1]
        del args[i:i + 2]
    if len(args) != 3:
        sys.exit(__doc__)
    dump, tape_path, symbol = args
    with open(tape_path, "rb") as f:
        tape = f.read()

    book, stats = Book(), collections.Counter()
    proc = subprocess.Popen([dump, "--tape", tape_path, "--symbol", symbol, "--full-every", full_every],
                            stdout=subprocess.PIPE, text=True, bufsize=1 << 20)
    lines = iter(proc.stdout)
    n = full_checks = crossed = locked = max_levels = 0
    last = None

    def fail(what, ours, theirs):
        print(f"MISMATCH after event {n} ({last}): {what}\n  python: {ours}\n  c++:    {theirs}")
        proc.kill()
        sys.exit(1)

    def check_full(line):
        nonlocal full_checks
        is_bid = line[0] == "B"
        theirs = [tuple(map(int, t.split(":"))) for t in line[1:].split()]
        ours = book.full(is_bid)
        if ours != theirs:
            diff = next(i for i in range(max(len(ours), len(theirs)))
                        if i >= len(ours) or i >= len(theirs) or ours[i] != theirs[i])
            fail(f"full {'bid' if is_bid else 'ask'} book differs at depth {diff}",
                 ours[diff:diff + 3], theirs[diff:diff + 3])
        full_checks += 1

    line = next(lines, None)
    for ns, kind, ref in events(tape, symbol, book, stats):
        n += 1
        last = f"{kind} ref={ref} ns={ns}"
        if line is None or line[0] != "E":
            fail("c++ ran out of events", "more events", line)
        head, bids, asks = line.rstrip("\n").split("|")
        theirs_ns = int(head.split()[1])
        if theirs_ns != ns:
            fail("event timestamp", ns, theirs_ns)
        ours_b, ours_a = book.top(True), book.top(False)
        if ours_b != parse_top(bids):
            fail("top-5 bids", ours_b, parse_top(bids))
        if ours_a != parse_top(asks):
            fail("top-5 asks", ours_a, parse_top(asks))
        if ours_b and ours_a:
            crossed += ours_b[0][0] > ours_a[0][0]
            locked += ours_b[0][0] == ours_a[0][0]
        max_levels = max(max_levels, len(book.levels[True]), len(book.levels[False]))
        # Full-book lines describe the state after this event, before the next one applies.
        line = next(lines, None)
        while line is not None and line[0] in "BS":
            check_full(line)
            line = next(lines, None)

    if line is not None:
        fail("c++ has extra events", "end of tape", line.strip()[:120])
    if proc.wait() != 0:
        sys.exit(f"itch_book_dump exited with {proc.returncode}")

    print(f"OK: {n} events match (top {TOP} each), {full_checks} full-book sides match")
    print(f"max levels per side {max_levels}, resting orders at end {len(book.orders)}, "
          f"crossed {crossed}, locked {locked}")
    for key, value in sorted(stats.items()):
        print(f"  {key}: {value}")
    for key, value in sorted(book.anomalies.items()):
        print(f"  anomaly {key}: {value}")


if __name__ == "__main__":
    main()

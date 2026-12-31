"""Exercise the public replay executable with an irregularly spaced ITCH tape."""
import csv
import io
import struct
import subprocess
import sys
import tempfile
from pathlib import Path


def frame(kind, ns, payload):
    header = struct.pack(">HH", 42, 0) + ns.to_bytes(6, "big")
    body = kind + header + payload
    return struct.pack(">H", len(body)) + body


def add(ns, ref, side, price):
    return frame(b"A", ns, struct.pack(">QcI8sI", ref, side, 300, b"TEST    ", price))


def report(binary, path, *extra):
    return subprocess.run(
        [binary, "--tape", str(path), "--symbol", "TEST", *extra],
        text=True, capture_output=True,
    )


def rows(output, section):
    table = output.split("# section: " + section + "\n")[1].split("# section:")[0]
    return list(csv.DictReader(io.StringIO(table)))


def main(binary):
    start = 34_200_000_000_007
    directory = frame(b"R", start, b"TEST    " + bytes(20))
    tape = b"".join([
        directory, add(start, 1, b"B", 999900), add(start + 12, 2, b"S", 1000100),
        add(start + 200_000_000, 3, b"B", 999800),
        add(start + 700_000_000, 4, b"S", 1000200),
        frame(b"E", start + 1_200_000_000, struct.pack(">QIQ", 1, 300, 1)),
    ])
    with tempfile.TemporaryDirectory() as temp:
        path = Path(temp) / "sample.itch"
        path.write_bytes(tape)
        alias = Path(temp) / "report.csv"
        alias.symlink_to(path)
        for output in (alias, path):
            result = report(binary, path, "--report-path", str(output))
            assert result.returncode != 0 and path.read_bytes() == tape, result

        result = report(binary, path)
        assert result.returncode == 0, result.stderr
        summary = {r["metric"]: r["value"] for r in rows(result.stdout, "summary")}
        assert summary["strategy"] == "heuristic", summary
        assert summary["events_processed"] == "5", summary

        as_result = report(binary, path, "--strategy", "avellaneda-stoikov")
        assert as_result.returncode == 0, as_result.stderr
        as_summary = {r["metric"]: r["value"] for r in rows(as_result.stdout, "summary")}
        assert as_summary["strategy"] == "avellaneda-stoikov", as_summary
        # Two accepted posts. The execution leaves only our own bid at 99.99,
        # which must not count as market depth: the external mid is 99.995 and
        # bids round down, so the bid steps back to 99.98 (one amendment).
        assert summary["quotes_posted"] == "3", summary
        assert summary["fills_count"] == "0", summary
        pnl = rows(result.stdout, "pnl_trace")
        assert [int(row["ts_ns"]) for row in pnl] == [
            start, start + 1_000_000_000, start + 1_200_000_000,
        ], pnl
        assert pnl[0]["mid"] == "" and float(pnl[1]["mid"]) == 100.0, pnl
        inv = rows(result.stdout, "inventory_trace")
        assert [int(r["ts_ns"]) for r in inv] == [
            start + n * 100_000_000 for n in range(13)
        ], inv

        # A 5-share sell added at 99.98 trades with our 99.98 bid first.
        fill_ns = start + 1_234_567_891
        path.write_bytes(tape + frame(b"A", fill_ns, struct.pack(">QcI8sI", 5, b"S", 5, b"TEST    ", 999800)))
        result = report(binary, path)
        assert result.returncode == 0, result.stderr
        fills = rows(result.stdout, "fill_log")
        assert len(fills) == 1 and int(fills[0]["ts_ns"]) == fill_ns, fills
        summary = {r["metric"]: r["value"] for r in rows(result.stdout, "summary")}
        assert summary["final_inventory"] == "5" and summary["fills_count"] == "1", summary
        assert abs(float(summary["fill_rate"]) - 1 / int(summary["quotes_posted"])) < 1e-12
        # Bought 5 at 99.98 against a pre-trade external mid of 99.995.
        assert abs(float(summary["edge_pretrade_dollars"]) - 0.075) < 1e-9, summary
        # The tape starts after 09:30 and ends before 16:00.
        assert float(summary["pnl_premarket"]) == 0 and float(summary["pnl_postmarket"]) == 0, summary
        assert float(summary["pnl_rth"]) == float(summary["final_total_pnl"]), summary

        # The rebate is paid per share filled and is part of the final PnL.
        result = report(binary, path, "--maker-rebate", "0.002")
        assert result.returncode == 0, result.stderr
        paid = {r["metric"]: r["value"] for r in rows(result.stdout, "summary")}
        assert abs(float(paid["rebates"]) - 5 * 0.002) < 1e-12, paid
        assert abs(float(paid["final_total_pnl"]) - float(summary["final_total_pnl"]) - 0.01) < 1e-9, paid
        assert paid["risk_state"] == "Normal" and float(summary["rebates"]) == 0, paid
        assert report(binary, path, "--maker-rebate", "-1").returncode == 2

        # A quiet market is not stale data: after 10 s of silence the bid is
        # still there to be hit by the next sell.
        quiet_ns = start + 11_200_000_000
        path.write_bytes(tape + add(quiet_ns, 6, b"B", 999700) + frame(
            b"A", quiet_ns + 100_000_000, struct.pack(">QcI8sI", 7, b"S", 5, b"TEST    ", 999800)))
        result = report(binary, path)
        assert result.returncode == 0, result.stderr
        assert len(rows(result.stdout, "fill_log")) == 1, result.stdout

        # The halt can end the tape. A quiet reopening must let the maker repost
        # before the first crossing order, even with no other book updates.
        book = directory + add(start, 1, b"B", 999900) + add(start, 2, b"S", 1000100)
        for kind, halt, resume in [(b"H", b"H     ", b"T     "), (b"h", b"QH", b"QT")]:
            stopped = book + frame(kind, start + 1, b"TEST    " + halt)
            path.write_bytes(stopped)
            result = report(binary, path)
            assert result.returncode == 0, result.stderr
            assert int(rows(result.stdout, "inventory_trace")[-1]["ts_ns"]) == start + 1

            path.write_bytes(stopped + frame(kind, start + 2, b"TEST    " + resume)
                             + add(start + 3, 3, b"S", 999900))
            result = report(binary, path)
            assert result.returncode == 0, result.stderr
            summary = {r["metric"]: r["value"] for r in rows(result.stdout, "summary")}
            assert summary["events_processed"] == "4" and summary["fills_count"] == "1", summary

        for bad_end in (b"\x00", add(start - 1, 5, b"B", 999700)):
            path.write_bytes(tape + bad_end)
            result = report(binary, path)
            assert result.returncode != 0 and "# section: summary" not in result.stdout, result

        path.write_bytes(directory)
        result = report(binary, path)
        assert result.returncode == 0 and not rows(result.stdout, "pnl_trace"), result


if __name__ == "__main__":
    main(sys.argv[1])

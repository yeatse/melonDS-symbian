#!/usr/bin/env python3
"""Read an EKA2L1 per-thread, per-marker profile. No swap-to-frame inference."""
import argparse
import csv
import gzip
import math
from collections import defaultdict
from pathlib import Path


def read(path):
    opener = gzip.open if path.suffix == ".gz" else open
    with opener(path, "rt", newline="") as f:
        for row in csv.DictReader(f):
            yield {k: int(v) for k, v in row.items()}


def deltas(path, counts, start, end, pid=None):
    records = defaultdict(dict)
    pids = set()
    for row in read(path):
        if pid is not None and row["pid"] != pid:
            continue
        i = row["frame"]
        if start-1 <= i <= end:
            pids.add(row["pid"])
            assert row["tid"] not in records[i], "duplicate marker, select one process"
            records[i][row["tid"]] = row
    assert len(pids) == 1
    reference = {r["frame"]: r["arm9"] + r["arm7"] for r in read(counts)}
    result = []
    for i in range(start, end+1):
        prev, cur = records[i-1], records[i]
        assert cur and prev and prev.keys() <= cur.keys(), f"missing frame before or at {i}"
        t = next(iter(cur.values()))["present_tid"]
        assert t in prev and prev[t]["present_tid"] == t
        row = dict(frame=i, guest=reference[i])
        for key in ("wall_ns", "thread_ns", "process_ns"):
            row[key] = cur[t][key] - prev[t][key]
            assert row[key] >= 0
        for key in ("slots", "fallback", "svc", "quanta"):
            row[key] = sum(v[key] for v in cur.values()) - sum(v[key] for v in prev.values())
            assert row[key] >= 0
        row["main"] = cur[t]["slots"] - prev[t]["slots"]
        assert row["slots"] >= row["main"] > 0 and row["slots"] >= row["fallback"]
        result.append(row)
    return result


def quantile(values, q):
    return sorted(values)[math.ceil(len(values)*q)-1]


def summary(rows):
    def total(k):
        return sum(row[k] for row in rows)
    wall, slots, count = total("wall_ns"), total("slots"), len(rows)
    timing = {}
    if total("thread_ns") and total("process_ns"):
        timing = dict(thread_pct=round(total("thread_ns")/wall*100, 3),
                      process_pct=round(total("process_ns")/wall*100, 3),
                      wait_ms=round((wall-total("thread_ns"))/count/1e6, 4))
    return dict(start=rows[0]["frame"], end=rows[-1]["frame"], frames=count,
                fps=round(count * 1e9 / wall, 3), arm_per_frame=round(slots/count),
                main_per_frame=round(total("main")/count),
                arm_per_ds=round(slots/total("guest"), 3) if total("guest") else None,
                guest=total("guest"), fallback=total("fallback"),
                svc=total("svc"), quanta=total("quanta"),
                p99_slots=quantile([r["slots"] for r in rows], 0.99),
                **timing,
                **{"wall_p"+str(q): round(quantile([r["wall_ns"] for r in rows],q/100)/1e6,3)
                   for q in (50,90,95,99)})


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("profile", type=Path)
    p.add_argument("counts", type=Path)
    p.add_argument("--pid", type=int)
    p.add_argument("--start", type=int, default=9601)
    p.add_argument("--end", type=int, default=12600)
    p.add_argument("--windows", type=Path)
    args = p.parse_args()
    rows = deltas(args.profile,args.counts,args.start,args.end,args.pid)
    print(summary(rows))
    if args.windows:
        with args.windows.open('w',newline='') as out:
            writer = csv.DictWriter(out, fieldnames=list(summary(rows)))
            writer.writeheader()
            for j in range(0,len(rows),120):
                writer.writerow(summary(rows[j:j+120]))


if __name__ == "__main__":
    main()

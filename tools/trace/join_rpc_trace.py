#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Join the two endpoints of the four-point RPC link-latency trace.

The brpc side (src/brpc/rpc_link_trace.cpp) flushes one TSV row per timestamped
point, on each endpoint independently:

    point<TAB>cid<TAB>port<TAB>ts_ns

    point=1 (T1) client Socket::Write(req) entry      [client clock]
    point=2 (T2) client rsp wire-arrival (received_us) [client clock]
    point=3 (T3) server req wire-arrival (received_us) [server clock]
    point=4 (T4) server Socket::Write(rsp) entry       [server clock]

This tool joins the client log (points 1,2) with the server log (points 3,4)
on correlation_id and computes, per RPC:

    e2e        = T2 - T1            (client clock, full RPC latency)
    server_prc = T4 - T3            (server clock, parse+biz+serialize)
    link_time  = e2e - server_prc   (clock-skew-free communication-stack time)

Because T1/T2 share the client clock and T3/T4 share the server clock, the
unknown skew theta between the two machines cancels in link_time
(NTP-roundtrip style). No clock sync is required.

Usage:
    join_rpc_trace.py --client rpc_trace_<pid_c>.log --server rpc_trace_<pid_s>.log
                      [--csv out.csv] [--top N]
"""
import argparse
import sys
from collections import defaultdict

POINT_T1, POINT_T2, POINT_T3, POINT_T4 = 1, 2, 3, 4


def load(path, want_points):
    """Return {cid: {point: ts_ns}} for the wanted points.

    Keeps the LAST occurrence of each (cid, point) -- a cid is unique per RPC
    on a connection, and a repeated point for the same cid only happens if the
    ring overflowed and re-emitted, in which case the newest is authoritative.
    """
    table = defaultdict(dict)
    n_bad = 0
    with open(path, "r") as f:
        for line in f:
            line = line.rstrip("\n")
            if not line:
                continue
            parts = line.split("\t")
            if len(parts) != 4:
                n_bad += 1
                continue
            try:
                point = int(parts[0])
                cid = int(parts[1])
                ts = int(parts[3])
            except ValueError:
                n_bad += 1
                continue
            if point in want_points:
                table[cid][point] = ts
    return table, n_bad


def pct(sorted_vals, q):
    """Percentile with linear interpolation; q in [0,100]."""
    if not sorted_vals:
        return 0.0
    if len(sorted_vals) == 1:
        return float(sorted_vals[0])
    k = (len(sorted_vals) - 1) * (q / 100.0)
    lo = int(k)
    hi = min(lo + 1, len(sorted_vals) - 1)
    frac = k - lo
    return sorted_vals[lo] + (sorted_vals[hi] - sorted_vals[lo]) * frac


def describe(name, vals_us):
    if not vals_us:
        print("  %-12s: (no samples)" % name)
        return
    s = sorted(vals_us)
    n = len(s)
    print("  %-12s: n=%-8d avg=%9.2f  p50=%9.2f  p90=%9.2f  p99=%9.2f  "
          "p999=%9.2f  max=%9.2f  (us)" % (
              name, n, sum(s) / n, pct(s, 50), pct(s, 90),
              pct(s, 99), pct(s, 99.9), s[-1]))


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--client", required=True, help="client rpc_trace_*.log (T1/T2)")
    ap.add_argument("--server", required=True, help="server rpc_trace_*.log (T3/T4)")
    ap.add_argument("--csv", default="", help="optional per-RPC CSV output path")
    ap.add_argument("--top", type=int, default=0,
                    help="print the N slowest RPCs by link_time")
    args = ap.parse_args()

    client, bad_c = load(args.client, {POINT_T1, POINT_T2})
    server, bad_s = load(args.server, {POINT_T3, POINT_T4})

    rows = []          # (cid, e2e_us, server_prc_us, link_us)
    only_client = 0    # cids with T1/T2 but no matching server T3/T4
    only_server = 0
    incomplete_c = 0   # cids missing T1 or T2
    incomplete_s = 0

    for cid, cp in client.items():
        if POINT_T1 not in cp or POINT_T2 not in cp:
            incomplete_c += 1
            continue
        sp = server.get(cid)
        if not sp or POINT_T3 not in sp or POINT_T4 not in sp:
            only_client += 1
            continue
        t1, t2 = cp[POINT_T1], cp[POINT_T2]
        t3, t4 = sp[POINT_T3], sp[POINT_T4]
        e2e = t2 - t1
        sprc = t4 - t3
        link = e2e - sprc
        rows.append((cid, e2e / 1000.0, sprc / 1000.0, link / 1000.0))

    for cid, sp in server.items():
        if cid not in client:
            if POINT_T3 in sp and POINT_T4 in sp:
                only_server += 1
            else:
                incomplete_s += 1

    print("=" * 72)
    print("Four-point RPC link-latency join")
    print("=" * 72)
    print("client log: %s  (%d cids, %d bad lines)" % (args.client, len(client), bad_c))
    print("server log: %s  (%d cids, %d bad lines)" % (args.server, len(server), bad_s))
    print("joined RPCs: %d" % len(rows))
    if incomplete_c or incomplete_s or only_client or only_server:
        print("  dropped: incomplete_client=%d incomplete_server=%d "
              "only_client=%d only_server=%d" % (
                  incomplete_c, incomplete_s, only_client, only_server))
    print("-" * 72)

    e2e = [r[1] for r in rows]
    sprc = [r[2] for r in rows]
    link = [r[3] for r in rows]
    describe("e2e", e2e)
    describe("server_prc", sprc)
    describe("link_time", link)

    # Residual check: link_time must be physically positive (it is the sum of
    # d_req + d_rsp). A systematically negative or ~0 value signals a bug.
    neg = sum(1 for v in link if v < 0)
    if link:
        print("-" * 72)
        print("sanity: link_time<0 count=%d (%.1f%%)  -- expect ~0; theta cancels "
              "so this should be physically positive" % (neg, 100.0 * neg / len(link)))
        overhead = [l - s for l, s in zip(link, sprc)]  # noqa: F841 (kept for clarity)

    if args.top > 0 and rows:
        print("-" * 72)
        print("Top %d slowest RPCs by link_time:" % min(args.top, len(rows)))
        print("  %-22s %12s %12s %12s" % ("cid", "e2e(us)", "server(us)", "link(us)"))
        for cid, e, s, l in sorted(rows, key=lambda r: r[3], reverse=True)[:args.top]:
            print("  %-22d %12.2f %12.2f %12.2f" % (cid, e, s, l))

    if args.csv:
        with open(args.csv, "w") as f:
            f.write("cid,e2e_us,server_prc_us,link_us\n")
            for cid, e, s, l in rows:
                f.write("%d,%.2f,%.2f,%.2f\n" % (cid, e, s, l))
        print("-" * 72)
        print("wrote per-RPC CSV: %s (%d rows)" % (args.csv, len(rows)))

    return 0


if __name__ == "__main__":
    sys.exit(main())

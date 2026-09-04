#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Join the two endpoints of the four-point RPC link-latency trace, and
optionally align ubsocket per-packet delivery records onto RPCs through the
byte-offset bridge (phase 3: per-segment latency attribution).

brpc rpc_trace_<pid>.log -- one TSV row per timestamped point:
    6-col (current):  point cid port fd ts_ns byte_cursor
    5-col:            point cid port ts_ns byte_cursor   (fd=-1; no pkt join)
    4-col (legacy):   point cid port ts_ns               (fd=-1, bc=0)

    point=1 (T1) client Socket::Write(req) entry       [client clock]
    point=2 (T2) client rsp wire-arrival (received_us)  [client clock]
    point=3 (T3) server req wire-arrival (received_us)  [server clock]
    point=4 (T4) server Socket::Write(rsp) entry        [server clock]

ubsocket ubs_pkt_trace_<pid>.log -- one TSV row per delivered segment:
    fd<TAB>sn<TAB>byte_cursor<TAB>ts_ns                 [endpoint-local clock]

Byte-offset bridge: on a UB-native connection, brpc's byte_cursor (RX bytes
consumed at message cut-out) and ubsocket's byte_cursor (cumulative bytes
delivered by ubs_poll) count the same byte stream, both starting at 0 at
connection birth. So on the same fd every segment belongs to the first
message whose end cursor reaches it -- mapping cid <-> SN set with no wire
change. Approximations (fine for a diagnostic): a segment spanning two
messages is attributed to the later one; fd reuse across sequential
connections in one log can confuse the bridge.

Per-RPC numbers (us; server clock = S, client clock = C):
    e2e        = T2 - T1                        full RPC latency         (C)
    server_prc = T4 - T3                        parse+biz+serialize      (S)
    link_time  = e2e - server_prc               communication stack (skew-free)
    req_tail   = T3 - ts(last req segment)      delivery -> msg cut-out  (S)
    rsp_tail   = T2 - ts(last rsp segment)      delivery -> msg cut-out  (C)
    wire_resid = link_time - req_tail - rsp_tail   wire+queue residual

Usage:
    join_rpc_trace.py --client rpc_trace_c.log --server rpc_trace_s.log \
        [--client-pkt ubs_pkt_trace_c.log] [--server-pkt ubs_pkt_trace_s.log] \
        [--csv out.csv] [--top N]
"""
import argparse
import sys
from collections import defaultdict

POINT_T1, POINT_T2, POINT_T3, POINT_T4 = 1, 2, 3, 4


def load_brpc(path, want_points):
    """Return ({cid: {point: (ts_ns, fd, byte_cursor)}}, n_bad).

    Keeps the LAST occurrence of each (cid, point) -- a cid is unique per RPC
    on a connection, and a repeated point for the same cid only happens if the
    ring overflowed and re-emitted, in which case the newest is authoritative.
    """
    table = defaultdict(dict)
    n_bad = 0
    with open(path, "r") as f:
        for line in f:
            parts = line.rstrip("\n").split("\t")
            if len(parts) not in (4, 5, 6):
                n_bad += 1
                continue
            try:
                point = int(parts[0])
                cid = int(parts[1])
                if len(parts) == 6:
                    fd, ts, bc = int(parts[3]), int(parts[4]), int(parts[5])
                elif len(parts) == 5:
                    fd, ts, bc = -1, int(parts[3]), int(parts[4])
                else:
                    fd, ts, bc = -1, int(parts[3]), 0
            except ValueError:
                n_bad += 1
                continue
            if point in want_points:
                table[cid][point] = (ts, fd, bc)
    return table, n_bad


def load_pkt(path):
    """Return ({fd: [(byte_cursor, sn, ts_ns)] sorted by byte_cursor}, n_bad)."""
    per_fd = defaultdict(list)
    n_bad = 0
    with open(path, "r") as f:
        for line in f:
            parts = line.rstrip("\n").split("\t")
            if len(parts) != 4:
                n_bad += 1
                continue
            try:
                fd = int(parts[0])
                sn = int(parts[1])
                bc = int(parts[2])
                ts = int(parts[3])
            except ValueError:
                n_bad += 1
                continue
            per_fd[fd].append((bc, sn, ts))
    for fd in per_fd:
        per_fd[fd].sort()
    return per_fd, n_bad


def assign_segments(brpc_table, point, pkt_per_fd):
    """Map cid -> [(sn, ts_ns)] via the byte-offset bridge.

    Per fd, walk brpc RX records (sorted by byte_cursor) and ubs segments
    (sorted by byte_cursor) with two pointers: a segment belongs to the
    first message whose end cursor reaches it. Returns
    ({cid: [(sn, ts_ns)]}, n_msgs_no_fd, n_tail_segs_past_last_msg).
    """
    msgs_by_fd = defaultdict(list)  # fd -> [(byte_cursor, cid)]
    no_fd = 0
    for cid, pts in brpc_table.items():
        rec = pts.get(point)
        if rec is None:
            continue
        _ts, fd, bc = rec
        if fd < 0:
            no_fd += 1
            continue
        msgs_by_fd[fd].append((bc, cid))
    cid_segs = {}
    tail_segs = 0
    for fd, msgs in msgs_by_fd.items():
        msgs.sort()
        segs = pkt_per_fd.get(fd, [])
        i = 0
        cur = []
        for bc, cid in msgs:
            while i < len(segs) and segs[i][0] <= bc:
                cur.append((segs[i][1], segs[i][2]))
                i += 1
            cid_segs[cid] = cur
            cur = []
        tail_segs += len(segs) - i  # delivered bytes of an in-flight message
    return cid_segs, no_fd, tail_segs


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


def describe(name, vals, unit="us"):
    if not vals:
        print("  %-12s: (no samples)" % name)
        return
    s = sorted(vals)
    n = len(s)
    print("  %-12s: n=%-8d avg=%9.2f  p50=%9.2f  p90=%9.2f  p99=%9.2f  "
          "p999=%9.2f  max=%9.2f  (%s)" % (
              name, n, sum(s) / n, pct(s, 50), pct(s, 90),
              pct(s, 99), pct(s, 99.9), s[-1], unit))


def fmt_sns(segs, cap=8):
    sns = [str(sn) for sn, _ts in segs]
    if len(sns) > cap:
        return ",".join(sns[:cap]) + ",...(+%d)" % (len(sns) - cap)
    return ",".join(sns)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--client", required=True, help="client rpc_trace_*.log (T1/T2)")
    ap.add_argument("--server", required=True, help="server rpc_trace_*.log (T3/T4)")
    ap.add_argument("--client-pkt", default="",
                    help="client ubs_pkt_trace_*.log (response segments)")
    ap.add_argument("--server-pkt", default="",
                    help="server ubs_pkt_trace_*.log (request segments)")
    ap.add_argument("--csv", default="", help="optional per-RPC CSV output path")
    ap.add_argument("--top", type=int, default=0,
                    help="print the N slowest RPCs by link_time")
    args = ap.parse_args()

    client, bad_c = load_brpc(args.client, {POINT_T1, POINT_T2})
    server, bad_s = load_brpc(args.server, {POINT_T3, POINT_T4})

    # Phase-3 byte-offset bridge: cid -> per-SN delivery segments.
    req_map, rsp_map = {}, {}
    bridge_notes = []
    if args.server_pkt:
        pkt_s, bad_ps = load_pkt(args.server_pkt)
        req_map, nofd_s, tail_s = assign_segments(server, POINT_T3, pkt_s)
        bridge_notes.append(
            "server-pkt: %s (%d fds, %d bad lines); req segs aligned to %d cids"
            " (msgs_without_fd=%d, tail_segs_inflight=%d)" % (
                args.server_pkt, len(pkt_s), bad_ps, len(req_map), nofd_s, tail_s))
    if args.client_pkt:
        pkt_c, bad_pc = load_pkt(args.client_pkt)
        rsp_map, nofd_c, tail_c = assign_segments(client, POINT_T2, pkt_c)
        bridge_notes.append(
            "client-pkt: %s (%d fds, %d bad lines); rsp segs aligned to %d cids"
            " (msgs_without_fd=%d, tail_segs_inflight=%d)" % (
                args.client_pkt, len(pkt_c), bad_pc, len(rsp_map), nofd_c, tail_c))

    rows = []          # dict per joined RPC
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
        t1 = cp[POINT_T1][0]
        t2 = cp[POINT_T2][0]
        t3 = sp[POINT_T3][0]
        t4 = sp[POINT_T4][0]
        row = {
            "cid": cid,
            "e2e": (t2 - t1) / 1000.0,
            "sprc": (t4 - t3) / 1000.0,
            "link": ((t2 - t1) - (t4 - t3)) / 1000.0,
        }
        req_segs = req_map.get(cid)
        if req_segs:
            row["req_nseg"] = len(req_segs)
            row["req_span"] = (req_segs[-1][1] - req_segs[0][1]) / 1000.0
            row["req_tail"] = (t3 - req_segs[-1][1]) / 1000.0
            row["req_segs"] = req_segs
        rsp_segs = rsp_map.get(cid)
        if rsp_segs:
            row["rsp_nseg"] = len(rsp_segs)
            row["rsp_span"] = (rsp_segs[-1][1] - rsp_segs[0][1]) / 1000.0
            row["rsp_tail"] = (t2 - rsp_segs[-1][1]) / 1000.0
            row["rsp_segs"] = rsp_segs
        if "req_tail" in row and "rsp_tail" in row:
            row["wire_resid"] = row["link"] - row["req_tail"] - row["rsp_tail"]
        rows.append(row)

    for cid, sp in server.items():
        if cid not in client:
            if POINT_T3 in sp and POINT_T4 in sp:
                only_server += 1
            else:
                incomplete_s += 1

    print("=" * 72)
    print("Four-point RPC link-latency join" +
          (" + per-segment attribution" if bridge_notes else ""))
    print("=" * 72)
    print("client log: %s  (%d cids, %d bad lines)" % (args.client, len(client), bad_c))
    print("server log: %s  (%d cids, %d bad lines)" % (args.server, len(server), bad_s))
    for note in bridge_notes:
        print(note)
    print("joined RPCs: %d" % len(rows))
    if incomplete_c or incomplete_s or only_client or only_server:
        print("  dropped: incomplete_client=%d incomplete_server=%d "
              "only_client=%d only_server=%d" % (
                  incomplete_c, incomplete_s, only_client, only_server))
    print("-" * 72)

    describe("e2e", [r["e2e"] for r in rows])
    describe("server_prc", [r["sprc"] for r in rows])
    describe("link_time", [r["link"] for r in rows])
    if bridge_notes:
        print("-" * 72)
        describe("req_nseg", [float(r["req_nseg"]) for r in rows if "req_nseg" in r], unit="segs")
        describe("req_span", [r["req_span"] for r in rows if "req_span" in r])
        describe("req_tail", [r["req_tail"] for r in rows if "req_tail" in r])
        describe("rsp_nseg", [float(r["rsp_nseg"]) for r in rows if "rsp_nseg" in r], unit="segs")
        describe("rsp_span", [r["rsp_span"] for r in rows if "rsp_span" in r])
        describe("rsp_tail", [r["rsp_tail"] for r in rows if "rsp_tail" in r])
        describe("wire_resid", [r["wire_resid"] for r in rows if "wire_resid" in r])

    # Residual checks: link_time must be physically positive (d_req + d_rsp);
    # tails must be >= 0 (cut-out happens at/after last byte delivered).
    link = [r["link"] for r in rows]
    neg = sum(1 for v in link if v < 0)
    neg_rt = sum(1 for r in rows if r.get("req_tail", 0) < 0)
    neg_pt = sum(1 for r in rows if r.get("rsp_tail", 0) < 0)
    if link:
        print("-" * 72)
        print("sanity: link_time<0 count=%d (%.1f%%)  -- expect ~0; theta cancels "
              "so this should be physically positive" % (neg, 100.0 * neg / len(link)))
        if bridge_notes:
            print("sanity: req_tail<0 count=%d, rsp_tail<0 count=%d  -- expect ~0; "
                  "cut-out is at/after last segment delivery" % (neg_rt, neg_pt))

    if args.top > 0 and rows:
        print("-" * 72)
        print("Top %d slowest RPCs by link_time:" % min(args.top, len(rows)))
        hdr = "  %-22s %10s %10s %10s" % ("cid", "e2e(us)", "server(us)", "link(us)")
        if bridge_notes:
            hdr += "  %6s %10s %10s  %6s %10s %10s %12s" % (
                "reqseg", "reqspan", "reqtail", "rspseg", "rspspan", "rsptail", "wireresid")
        print(hdr)
        for r in sorted(rows, key=lambda x: x["link"], reverse=True)[:args.top]:
            line = "  %-22d %10.2f %10.2f %10.2f" % (r["cid"], r["e2e"], r["sprc"], r["link"])
            if bridge_notes:
                line += "  %6s %10s %10s  %6s %10s %10s %12s" % (
                    r.get("req_nseg", "-"),
                    "%.2f" % r["req_span"] if "req_span" in r else "-",
                    "%.2f" % r["req_tail"] if "req_tail" in r else "-",
                    r.get("rsp_nseg", "-"),
                    "%.2f" % r["rsp_span"] if "rsp_span" in r else "-",
                    "%.2f" % r["rsp_tail"] if "rsp_tail" in r else "-",
                    "%.2f" % r["wire_resid"] if "wire_resid" in r else "-")
            print(line)
            if "req_segs" in r:
                print("    req SNs (server): %s" % fmt_sns(r["req_segs"]))
            if "rsp_segs" in r:
                print("    rsp SNs (client): %s" % fmt_sns(r["rsp_segs"]))

    if args.csv:
        cols = ["cid", "e2e", "sprc", "link", "req_nseg", "req_span", "req_tail",
                "rsp_nseg", "rsp_span", "rsp_tail", "wire_resid"]
        names = {"e2e": "e2e_us", "sprc": "server_prc_us", "link": "link_us",
                 "req_span": "req_span_us", "req_tail": "req_tail_us",
                 "rsp_span": "rsp_span_us", "rsp_tail": "rsp_tail_us",
                 "wire_resid": "wire_resid_us"}
        with open(args.csv, "w") as f:
            f.write(",".join(names.get(c, c) for c in cols) + "\n")
            for r in rows:
                out = []
                for c in cols:
                    v = r.get(c, "")
                    out.append("%.2f" % v if isinstance(v, float) else str(v))
                f.write(",".join(out) + "\n")
        print("-" * 72)
        print("wrote per-RPC CSV: %s (%d rows)" % (args.csv, len(rows)))

    return 0


if __name__ == "__main__":
    sys.exit(main())

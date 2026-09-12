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

ubsocket ubs_pkt_trace_<pid>.log -- two row kinds share one file:
    P row: fd<TAB>sn<TAB>byte_cursor<TAB>ts_ns         [endpoint-local clock]
           one row per delivered segment (ubs_poll delivery stamp)
    S row: S<TAB>stage_id<TAB>fd<TAB>first_sn<TAB>ts_ns   (phase-4 stage event)
           entry timestamp of one pipeline stage along the bigdata TX/RX path

Byte-offset bridge: on a UB-native connection, brpc's byte_cursor (RX bytes
consumed at message cut-out) and ubsocket's byte_cursor (cumulative bytes
delivered by ubs_poll) count the same byte stream, both starting at 0 at
connection birth. So on the same fd every segment belongs to the first
message whose end cursor reaches it -- mapping cid <-> SN set with no wire
change. Approximations (fine for a diagnostic): a segment spanning two
messages is attributed to the later one; fd reuse across sequential
connections in one log can confuse the bridge.

Cursor-restart generations: a UMQ reconnect underneath a surviving brpc
socket resets the ubsocket-side cursor (sn/bc restart at 0) while brpc's
byte_cursor keeps counting, so one fd can carry several counter epochs in
one log. The bridge therefore splits each fd's P rows and brpc messages
into generations (a generation restarts when the ts-ordered byte_cursor
drops below half the running max), assigns every message to the nearest
pkt generation by timestamp, estimates the per-window cursor offset
delta = median(brpc_bc - ubs_bc) anchored on the last segment delivered
before each cut-out, and only then matches seg.bc + delta <= msg.bc. A
sanity window (--sanity-window-ms) rejects any cid whose assigned
segments fall outside msg_ts +/- window, so residual cross-generation
mismatches are dropped instead of poisoning the stats.

Stage events (phase 4): keyed by (fd, first_sn), first_sn is PER-OFFER (all
fragments of one offer share its first_sn in imm.user_data, so P rows of one
offer carry the same sn = first_sn). An RPC may span multiple offers; join
matches by membership: first_sn in rpc.sn_set. Segment duration =
ts(next) - ts(cur) within one (fd, first_sn) group sorted by ts; the group's
last RX event is closed by the bridge-assigned delivery stamp of the same sn
(the "delivered" endpoint). Because (fd, sn) keys repeat across cursor
generations, every event source is filtered to the RPC's own time window
(T1/T2/T3/T4 +/- sanity window, in the same endpoint's clock) before
grouping. Cross-log matching rides on the fd bridge brpc already records:
T1/T2 carry the client fd, T3/T4 the server fd. req and rsp SN spaces are
independent (each endpoint TX-counts its own) and never cross-matched.
Same-node same-clock bonus: ts(ReadCqe) - ts(UmqPostRead) is a per-offer
RDMA READ fabric measurement with no clock-skew concern.

Per-RPC numbers (us; server clock = S, client clock = C):
    e2e        = T2 - T1                        full RPC latency         (C)
    server_prc = T4 - T3                        parse+biz+serialize      (S)
    link_time  = e2e - server_prc               communication stack (skew-free)
    req_tail   = T3 - ts(last req segment)      delivery -> msg cut-out  (S)
    rsp_tail   = T2 - ts(last rsp segment)      delivery -> msg cut-out  (C)
    wire_resid = link_time - req_tail - rsp_tail   wire+queue residual
    stage_total/unattr                           phase-4 stage aggregates

Fabric vs Software decomposition (phase 6; every software term is a
same-node same-clock difference, so the fabric residual is theta-free):

    link_time = tx_req + rx_req + tx_rsp + rx_rsp + FAB_send      (identity)

    tx_req = ts(last UmqPostSend covering req SNs) - T1        (C)
             brpc TX entry + ubs TX software, request direction
    rx_req = T3 - ts(first RX event on req SNs)                (S)
             CQE-harvest queueing + wake + delivery + cut-out; on the
             bigdata path this term EMBEDS the RDMA READ fabric, which is
             separately measured by the UmqPostRead->ReadCqe pairs
             (FAB_read) and moved out of SW_total
    tx_rsp / rx_rsp : symmetric, response direction (S / C)
    FAB_send = link_time - tx_req - rx_req - tx_rsp - rx_rsp
             both cross-node SEND legs + any un-instrumented queueing
    SW_total      = tx_req + rx_req + tx_rsp + rx_rsp - FAB_read
    FABRIC_total  = FAB_send + FAB_read
    gap_t1_tx / gap_t4_tx = TrySenderPost - T1/T4 (batch-head SNs only)
    wake_req / wake_rsp   = first RX event -> last delivery (rx minus tail)

--split-fabric additionally estimates the inter-node clock offset
theta_hat = (median(S11_req - S3_req) - median(S11_rsp - S3_rsp)) / 2
(symmetric-traffic assumption, design doc 4.4 sliding-window idea reduced
to a global median) and reports per-direction APPROX leg latencies
fab_req = d_req - theta_hat, fab_rsp = d_rsp + theta_hat. Their sum equals
FAB_send exactly; the split carries the asymmetry error /2.

Usage:
    join_rpc_trace.py --client rpc_trace_c.log --server rpc_trace_s.log \
        [--client-pkt ubs_pkt_trace_c.log] [--server-pkt ubs_pkt_trace_s.log] \
        [--csv out.csv] [--top N] [--sanity-window-ms 50] [--split-fabric]
"""
import argparse
import sys
import bisect
from collections import defaultdict

POINT_T1, POINT_T2, POINT_T3, POINT_T4 = 1, 2, 3, 4

# Phase-4 stage ids (mirror of UbsStageId in ubs_pkt_trace.h). 0 is the
# synthetic "delivered" endpoint we append to RX groups from the bridge's
# delivery stamps.
STAGE_DELIVERED = 0
STAGE_NAMES = {
    STAGE_DELIVERED: "delivered",
    1: "TrySenderPost", 2: "FlushPendingOffer", 3: "UmqPostSend",
    4: "ReadCqe", 5: "HandleRxCtrl", 6: "DoReadOffer",
    7: "UmqPostRead", 8: "FinalizeIo", 9: "DeliverToRxQ",
    10: "SendSimpleCtrl", 11: "RxCqeData", 12: "RxNotify",
    13: "TxCqeSmallData", 14: "TxCqeBigdata",
    15: "RxEpollWake",
}
STAGE_UMQ_POST_SEND = 3
STAGE_TRY_SENDER_POST = 1
STAGE_UMQ_POST_READ, STAGE_READ_CQE = 7, 4
# Canonical display order for the aggregate table: event-pair segments are
# keyed (from_stage, to_stage); sort by this rank then by name.
# 11 (RxCqeData, inline-data CQE dispatch) ranks before 5 (HandleRxCtrl):
# both are "first RX-side sight" events, mutually exclusive per message kind
# (SMALL_DATA vs READ_OFFER).
_STAGE_ORDER = {sid: i for i, sid in enumerate(
    [1, 2, 3, 13, 14, 15, 11, 12, 5, 6, 7, 4, 8, 9, 10, STAGE_DELIVERED])}

# Direction split of stage ids: 1-3 are the TX pipeline (stamped in the
# sender's log), 4-11 the RX pipeline (receiver's log). Exact S rows are
# keyed (fd, first_sn), and on one connection both directions' SN spaces
# count up from 1, so the same key collides across directions in one log
# (e.g. a client req-TX SN equals a server rsp-TX SN carried in
# imm.user_data). Every group must accept only its own direction's exact
# events -- otherwise it absorbs an opposite-direction event and fabricates
# a bogus cross-direction segment (UmqPostSend->RxCqeData spanning a whole
# round trip, RxCqeData->TrySenderPost, delivered->TrySenderPost, ...).
# Range events are direction-gated separately (TX only, see below).
_TX_STAGES = frozenset((1, 2, 3, 13, 14))
_RX_STAGES = frozenset((4, 5, 6, 7, 8, 9, 10, 11, 12, 15))
# Fabric decomposition anchor: excludes 15 (RxEpollWake) to preserve the
# original rx_first semantics — "first RX-side sight of data" — which for
# SMALL_DATA is stage 11 (RxCqeData) and for bigdata is stage 5 (HandleRxCtrl).
# Stage 15 is an epoll-wake timestamp, not a data-arrival event, so including
# it would pull rx_first earlier and inflate the FAB_send residual.
_RX_FABRIC_ANCHOR_STAGES = frozenset((4, 5, 6, 7, 8, 9, 10, 11, 12))

# READ-fabric event pairs (bigdata path): UmqPostRead->ReadCqe is the RDMA
# READ wire round trip; ReadCqe->ReadCqe is per-WR CQE arrival scatter --
# both are fabric-side time measured inside one rx term.
_FABRIC_READ_PAIRS = frozenset(((7, 4), (4, 4)))

# Cursor-restart detection floor: a generation must have counted at least
# this many bytes before a >50% cursor drop is treated as a reconnect.
# Guards against false splits from out-of-order stamps near connection birth.
GEN_MIN_BYTES = 1024

# A window whose estimated cursor offset is below this floor is treated as
# delta=0 (shared birth). The delta anchor also picks up brpc's read-ahead
# lead (at cut-out time the ubs delivery cursor runs ahead of the brpc
# consumption cursor by the unconsumed remainder of the last read burst --
# observed 16-21KB here); that remainder is NOT a coordinate offset (both
# cursors count the same stream positions from connection birth) and must
# not shift the assignment. Genuine reconnect offsets accumulate the whole
# pre-reconnect stream (MBs) and pass the floor easily.
OFFSET_FLOOR_BYTES = 65536

# Tight-anchor selection for the delta estimator: a message whose anchor
# segment was delivered within this window around the cut-out stamp was cut
# out right behind its own delivery (read-ahead remainder ~ 0), so its
# sample is accurate to segment quantization instead of burst size.
DELTA_TIGHT_NS = 200_000
DELTA_MIN_TIGHT = 16

# Probe windows for the brpc-cursor-restart check at a pkt generation
# boundary: the reconnect gap can be seconds wide (before), while the new
# generation's first cut-outs arrive within milliseconds (after).
RESTART_PROBE_BEFORE_NS = 10_000_000_000
RESTART_PROBE_AFTER_NS = 1_000_000_000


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
    """Parse one ubs_pkt_trace log (P rows + phase-4 S rows).

    Returns (pkt_rows, stage_events, range_events, n_bad):
      pkt_rows:     {fd: [(ts_ns, bc, sn)]} P rows, unsorted (the bridge
                    splits them into cursor generations and sorts per gen)
      stage_events: {(fd, first_sn): [(ts_ns, stage_id)]} from S rows with
                    sn_count == 0 (exact single-SN events)
      range_events: {fd: [(ts_ns, first_sn, end_sn, stage_id)]} from S rows
                    with sn_count > 0 (batch-covering UmqPostSend; end_sn =
                    first_sn + sn_count - 1), sorted by ts. Cursor restarts
                    make first_sn non-monotonic across a whole fd, so ranges
                    are indexed by ts and sliced per RPC time window instead
                    of bisected by sn.
    """
    pkt_rows = defaultdict(list)
    stage_events = defaultdict(list)
    range_events = defaultdict(list)
    n_bad = 0
    with open(path, "r") as f:
        for line in f:
            parts = line.rstrip("\n").split("\t")
            if parts[0] == "S":
                if len(parts) not in (5, 6):
                    n_bad += 1
                    continue
                try:
                    stage_id = int(parts[1])
                    fd = int(parts[2])
                    first_sn = int(parts[3])
                    ts = int(parts[4])
                    sn_count = int(parts[5]) if len(parts) == 6 else 0
                except ValueError:
                    n_bad += 1
                    continue
                if sn_count > 0:
                    range_events[fd].append((ts, first_sn,
                                             first_sn + sn_count - 1,
                                             stage_id))
                else:
                    stage_events[(fd, first_sn)].append((ts, stage_id))
                continue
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
            pkt_rows[fd].append((ts, bc, sn))
    for fd in range_events:
        range_events[fd].sort()
    return pkt_rows, stage_events, range_events, n_bad


def split_by_cursor(rows):
    """Split (ts, bc, payload) rows into cursor-restart generations.

    Rows are sorted by (ts, bc) -- messages cut out of one read burst share
    the same received_us stamp, and an arbitrary tie order would fake >50%
    cursor drops; within equal ts the cursor order is the true order. A new
    generation starts whenever bc then drops below half the running max (and
    the max passed GEN_MIN_BYTES). Within one connection generation the
    cumulative byte cursor only grows, so such a drop is a counter restart
    (UMQ/brpc reconnect on a reused fd). Returns a list of generations, each
    a sorted list of the input tuples.
    """
    rows.sort(key=lambda r: (r[0], r[1]))
    gens = []
    cur = []
    max_bc = 0
    for r in rows:
        bc = r[1]
        if cur and max_bc >= GEN_MIN_BYTES and bc * 2 < max_bc:
            gens.append(cur)
            cur = []
            max_bc = 0
        cur.append(r)
        if bc > max_bc:
            max_bc = bc
    if cur:
        gens.append(cur)
    return gens


def build_pkt_gens(pkt_rows):
    """{fd: [(t0, t1, segs_by_bc, seg_ts_list, seg_bc_by_ts)]} per generation.

    segs_by_bc: [(bc, sn, ts)] sorted by bc for the bridge walk.
    seg_ts_list/seg_bc_by_ts: parallel ts-sorted columns for delta estimation
    (bisect on delivery time).
    """
    out = {}
    for fd, rows in pkt_rows.items():
        gens = []
        for gen in split_by_cursor(list(rows)):
            t0, t1 = gen[0][0], gen[-1][0]
            segs_by_bc = sorted((bc, sn, ts) for ts, bc, sn in gen)
            seg_ts_list = [ts for ts, _bc, _sn in gen]
            seg_bc_by_ts = [bc for _ts, bc, _sn in gen]
            gens.append((t0, t1, segs_by_bc, seg_ts_list, seg_bc_by_ts))
        gens.sort()
        out[fd] = gens
    return out


def estimate_delta(msgs, seg_ts_list, seg_bc_by_ts, slack_ns, sanity_ns,
                   max_samples=4096):
    """Cursor offset delta = brpc_bc - ubs_bc for one (msg_gen, pkt_gen)
    window. Anchor per message on the last segment delivered within
    [msg_ts - sanity, msg_ts + slack]. A sample equals delta_true minus the
    brpc read-ahead remainder R (bytes delivered but not yet cut out) at
    that anchor, so samples are biased LOW by R (0..burst size, tens of KB
    under load -- far above the per-segment accuracy the walk needs).
    Messages whose anchor segment landed within DELTA_TIGHT_NS of the
    cut-out stamp were cut out right behind their own delivery (R ~ 0):
    prefer the median of those tight samples; fall back to all samples."""
    if not seg_ts_list:
        return 0, 0
    samples = []
    tight = []
    step = max(1, len(msgs) // max_samples)
    for ts, bc, _cid in msgs[::step]:
        i = bisect.bisect_right(seg_ts_list, ts + slack_ns) - 1
        if i < 0:
            continue
        age = ts - seg_ts_list[i]
        if age > sanity_ns:
            continue
        s = bc - seg_bc_by_ts[i]
        samples.append(s)
        if -slack_ns <= age <= DELTA_TIGHT_NS:
            tight.append(s)
    picked = tight if len(tight) >= DELTA_MIN_TIGHT else samples
    if not picked:
        return 0, 0
    picked.sort()
    n = len(picked)
    med = picked[n // 2] if n % 2 else (picked[n // 2 - 1] + picked[n // 2]) // 2
    return med, n


def theta_cluster(ds, width_s=1.0):
    """Median of the densest width_s-window over sorted samples.

    T3-T1 of a genuine join equals the (constant) inter-node clock offset
    theta plus sub-second link time, so same-run joins form a tight cluster;
    cross-process/cross-run false joins (cid values repeat across brpc
    processes -- bthread_id slots are reused deterministically) scatter
    seconds-to-minutes away. Returns (theta_hat, cluster_n)."""
    if not ds:
        return None, 0
    best_i, best_j = 0, 0
    j = 0
    for i in range(len(ds)):
        while ds[i] - ds[j] > width_s * 1e9:
            j += 1
        if (i - j + 1) > (best_i - best_j + 1):
            best_i, best_j = i, j
    win = ds[best_j:best_i + 1]
    return win[len(win) // 2], len(win)


def brpc_restarted_near(msgs, msg_ts, t0):
    """True if the brpc byte_cursor restarted around pkt-generation boundary
    t0 (full reconnect: both sides reborn, shared birth, delta = 0).

    Compares bc LEVELS in asymmetric windows around t0 instead of the single
    straddling pair: the new generation's first cut-outs (us-granularity
    received_us) can precede the first P-row stamp by microseconds, and the
    old generation's tail cut-outs can follow it, so a point comparison at
    t0 lands on either side by chance. The reconnect gap itself can be
    seconds long, hence the wide before-window."""
    i = bisect.bisect_left(msg_ts, t0)
    lo = bisect.bisect_left(msg_ts, t0 - RESTART_PROBE_BEFORE_NS)
    hi = bisect.bisect_right(msg_ts, t0 + RESTART_PROBE_AFTER_NS)
    before, after = msgs[lo:i], msgs[i:hi]
    if not before or not after:
        return False
    bc_before = max(m[1] for m in before)
    bc_after = min(m[1] for m in after)
    return bc_before >= GEN_MIN_BYTES and bc_after * 2 < bc_before


def assign_segments(brpc_table, point, pkt_gens_by_fd, sanity_ns):
    """Map cid -> [(sn, ts_ns)] via the generation-aware byte-offset bridge.

    Per fd: split brpc messages into cursor generations, assign each message
    to the nearest pkt generation by timestamp, estimate the window's cursor
    offset delta, then walk messages (by bc) and segments (by bc + delta)
    with two pointers: a segment belongs to the first message whose end
    cursor reaches it. A cid whose assigned segments fall outside
    msg_ts +/- sanity_ns is dropped entirely (cross-generation residue).

    Returns (cid_segs, stats) with stats keys: msgs_without_fd,
    msgs_no_pkt_gen, tail_segs_inflight, sanity_rejected, n_pkt_gens,
    deltas (list of (fd, t0, delta, n_samples)).
    """
    msgs_by_fd = defaultdict(list)  # fd -> [(ts, bc, cid)]
    no_fd = 0
    for cid, pts in brpc_table.items():
        rec = pts.get(point)
        if rec is None:
            continue
        ts, fd, bc = rec
        if fd < 0:
            no_fd += 1
            continue
        msgs_by_fd[fd].append((ts, bc, cid))
    cid_segs = {}
    stats = {
        "msgs_without_fd": no_fd,
        "msgs_no_pkt_gen": 0,
        "tail_segs_inflight": 0,
        "sanity_rejected": 0,
        "n_pkt_gens": 0,
        "deltas": [],
    }
    slack_ns = 100_000  # cut-out stamp vs delivery stamp skew allowance:
    # received_us is stamped slightly BEFORE the read that triggers delivery
    # (observed -2..-6us tails), so the anchor is the last segment delivered
    # within [msg_ts - sanity, msg_ts + slack]. Keep slack small: a larger
    # one reaches into the NEXT message's segments in dense streams and
    # biases the delta median low.
    for fd, msgs in msgs_by_fd.items():
        pkt_gens = pkt_gens_by_fd.get(fd, [])
        stats["n_pkt_gens"] += len(pkt_gens)
        if not pkt_gens:
            stats["msgs_no_pkt_gen"] += len(msgs)
            continue
        msgs.sort()
        msg_ts = [m[0] for m in msgs]
        # Per-pkt-gen cursor offset delta = brpc_bc - ubs_bc:
        #   gen 0     : anchor median (snapped to 0 below OFFSET_FLOOR);
        #               catches birth mismatches (e.g. a TCP socket upgraded
        #               to UB mid-life: brpc bc already huge, ubs starts 0)
        #   gen k > 0 : EXACT cumulative -- the stream loses no bytes across
        #               a umq reconnect, so delta_k = delta_{k-1} + maxbc of
        #               gen k-1; if brpc's cursor also restarted at that
        #               boundary (full reconnect, both sides reborn) delta = 0.
        #               The anchor median is kept only as a cross-check note:
        #               it is biased low by brpc's read-ahead remainder
        #               (~burst bytes), which at gen-3 rates here shifts
        #               message boundaries by milliseconds.
        gen_delta = []
        prev_delta, prev_maxbc = 0, 0
        for gi, (t0, t1, segs_by_bc, seg_ts_list, seg_bc_by_ts) in \
                enumerate(pkt_gens):
            maxbc = segs_by_bc[-1][0] if segs_by_bc else 0
            lo = bisect.bisect_left(msg_ts, t0 - sanity_ns)
            hi = bisect.bisect_right(msg_ts, t1 + sanity_ns)
            d_anchor, n_smp = estimate_delta(msgs[lo:hi], seg_ts_list,
                                             seg_bc_by_ts, slack_ns,
                                             sanity_ns)
            if gi == 0:
                delta = d_anchor if abs(d_anchor) >= OFFSET_FLOOR_BYTES else 0
                how = "anchor"
            else:
                if brpc_restarted_near(msgs, msg_ts, t0):
                    delta, how = 0, "brpc-restart"
                    if abs(d_anchor) >= OFFSET_FLOOR_BYTES:
                        how += ",anchor-differs(%d)" % d_anchor
                else:
                    delta, how = prev_delta + prev_maxbc, "cumulative"
                    if abs(d_anchor - delta) >= OFFSET_FLOOR_BYTES:
                        # cumulative chain contradicted by the local
                        # alignment (a restart went undetected, or P rows
                        # were lost to ring overflow): fall back to the
                        # anchor median rather than shifting every message
                        # boundary by the chain error.
                        delta = (d_anchor if abs(d_anchor)
                                 >= OFFSET_FLOOR_BYTES else 0)
                        how = "anchor-fallback(%d)" % (prev_delta + prev_maxbc)
                    else:
                        how += ",anchor-ok"
            gen_delta.append((delta, how, n_smp))
            prev_delta, prev_maxbc = delta, maxbc
        for msg_gen in split_by_cursor(list(msgs)):
            # bucket messages by nearest pkt generation (ts interval)
            buckets = defaultdict(list)
            for m in msg_gen:
                best, best_d = None, None
                for gi, (t0, t1, _s, _tl, _bl) in enumerate(pkt_gens):
                    d = 0 if t0 <= m[0] <= t1 else min(abs(m[0] - t0),
                                                       abs(m[0] - t1))
                    if best_d is None or d < best_d:
                        best, best_d = gi, d
                buckets[best].append(m)
            for gi, win_msgs in buckets.items():
                t0, t1, segs_by_bc, seg_ts_list, seg_bc_by_ts = pkt_gens[gi]
                delta, how, n_smp = gen_delta[gi]
                stats["deltas"].append((fd, t0, delta, "%s n=%d" % (how, n_smp)))
                win_msgs.sort(key=lambda m: m[1])  # by bc for the walk
                i = 0
                for ts, bc, cid in win_msgs:
                    cur = []
                    while i < len(segs_by_bc) and segs_by_bc[i][0] + delta <= bc:
                        seg_bc, sn, seg_ts = segs_by_bc[i]
                        cur.append((sn, seg_ts))
                        i += 1
                    if cur and any(abs(s_ts - ts) > sanity_ns
                                   for _sn, s_ts in cur):
                        stats["sanity_rejected"] += 1
                        continue
                    cid_segs[cid] = cur
                stats["tail_segs_inflight"] += len(segs_by_bc) - i
    return cid_segs, stats


def prep_ranges(range_events):
    """Pre-index range events per fd for windowed membership queries.

    Returns {fd: (ts_list, ranges)} where ranges is the ts-sorted list of
    (ts, first_sn, end_sn, stage_id) and ts_list the parallel bisect column.
    Cursor restarts break sn monotonicity across a whole fd, so queries slice
    the RPC's time window first, then test interval membership linearly
    inside the slice (bounded: ranges posted within one sanity window)."""
    return {fd: ([r[0] for r in rs], rs) for fd, rs in range_events.items()}


def _match_ranges(prepped, sn, t_lo, t_hi):
    """Yield (stage_id, ts) for range events covering sn within [t_lo,t_hi]."""
    if prepped is None:
        return
    ts_list, ranges = prepped
    i = bisect.bisect_left(ts_list, t_lo)
    j = bisect.bisect_right(ts_list, t_hi)
    for k in range(i, j):
        ts, first, end, sid = ranges[k]
        if first <= sn <= end:
            yield sid, ts


def collect_stage_groups(stage_events, ranges_prep, seg_ts_by_sn, fd, sn_set,
                         close_rx, t_lo, t_hi):
    """Pick the (fd, first_sn) stage groups whose first_sn is in sn_set.

    Returns [(first_sn, [(ts_ns, stage_id)])] with each group's events sorted
    by ts. Three event sources per group, ALL filtered to the RPC's own time
    window [t_lo, t_hi] (same endpoint clock) because (fd, sn) keys repeat
    across cursor generations and would otherwise merge events of unrelated
    connections/RPCs:
      - exact S rows keyed (fd, sn), filtered to the group's direction
        (_TX_STAGES for TX groups, _RX_STAGES for RX groups): both
        directions' SN spaces overlap numerically on one fd, so an
        unfiltered lookup would absorb opposite-direction events sharing the
        same (fd, sn) key and fabricate cross-direction segments;
      - batch RANGE events (UmqPostSend, one record per posted batch):
        matched by interval membership sn in [first_sn, end_sn], TX groups
        only (close_rx=False). RX groups must NOT see them -- same-fd SN
        values of the opposite direction overlap numerically;
      - for RX groups (close_rx=True) a synthetic STAGE_DELIVERED endpoint
        from the bridge-assigned delivery stamps of the same sn (seg_ts_by_sn,
        already generation-correct) -- the last-fragment delivery closes the
        "last stage -> ubs_poll delivery" wake segment.
    A group is created whenever any source contributes (SMALL_DATA segments
    have no exact TX event but are covered by the batch range; their RX
    group carries RxCqeData + delivered). ranges_prep is the output of
    prep_ranges (or None)."""
    groups = []
    allow = _RX_STAGES if close_rx else _TX_STAGES
    prepped = ranges_prep.get(fd) if (ranges_prep and not close_rx) else None
    for sn in sn_set:
        evs = [e for e in stage_events.get((fd, sn), ())
               if e[1] in allow and t_lo <= e[0] <= t_hi]
        for sid, ts in _match_ranges(prepped, sn, t_lo, t_hi):
            evs.append((ts, sid))
        if close_rx and sn in seg_ts_by_sn:
            evs.append((seg_ts_by_sn[sn], STAGE_DELIVERED))
        if not evs:
            continue
        evs.sort()
        groups.append((sn, evs))
    return groups


def iter_seg_durations(evs, sanity_us=None):
    """Yield (from_stage, to_stage, dur_us) for adjacent events (ts-sorted).
    Pairs beyond +/- sanity_us are cross-generation/misattribution residue
    and are skipped."""
    for i in range(len(evs) - 1):
        dur = (evs[i + 1][0] - evs[i][0]) / 1000.0
        if sanity_us is not None and abs(dur) > sanity_us:
            continue
        yield evs[i][1], evs[i + 1][1], dur


def seg_label(frm, to):
    tag = "  [READ wire]" if (frm, to) == (STAGE_UMQ_POST_READ, STAGE_READ_CQE) else ""
    return "%s->%s%s" % (STAGE_NAMES.get(frm, "?%d" % frm),
                         STAGE_NAMES.get(to, "?%d" % to), tag)


def _extreme_ts(groups, sids, pick):
    """Extreme (min/max via pick) ts over events whose stage id is in sids."""
    best = None
    for _sn, evs in groups:
        for ts, sid in evs:
            if sid in sids:
                best = ts if best is None else pick(best, ts)
    return best


def decompose_row(row, t1, t2, t3, t4):
    """Fill fabric-vs-software terms on a joined row from its stage groups.

    Every software term is a same-node same-clock difference; FAB_send is the
    theta-free residual of the link identity. Terms stay None when the
    required events are missing (no attribution, umq_post partial accept,
    sub-umq RX deployment without RxCqeData, ...)."""
    req_tx = row.get("req_tx_g") or ()
    req_rx = row.get("req_rx_g") or ()
    rsp_tx = row.get("rsp_tx_g") or ()
    rsp_rx = row.get("rsp_rx_g") or ()

    s3_req = _extreme_ts(req_tx, (STAGE_UMQ_POST_SEND,), max)
    s1_req = _extreme_ts(req_tx, (STAGE_TRY_SENDER_POST,), min)
    rx_first_req = _extreme_ts(req_rx, _RX_FABRIC_ANCHOR_STAGES, min)
    s3_rsp = _extreme_ts(rsp_tx, (STAGE_UMQ_POST_SEND,), max)
    s1_rsp = _extreme_ts(rsp_tx, (STAGE_TRY_SENDER_POST,), min)
    rx_first_rsp = _extreme_ts(rsp_rx, _RX_FABRIC_ANCHOR_STAGES, min)

    if s3_req is not None:
        row["tx_req"] = (s3_req - t1) / 1000.0
    if rx_first_req is not None:
        row["rx_req"] = (t3 - rx_first_req) / 1000.0
    if s3_rsp is not None:
        row["tx_rsp"] = (s3_rsp - t4) / 1000.0
    if rx_first_rsp is not None:
        row["rx_rsp"] = (t2 - rx_first_rsp) / 1000.0
    if s1_req is not None:
        row["gap_t1_tx"] = (s1_req - t1) / 1000.0
    if s1_rsp is not None:
        row["gap_t4_tx"] = (s1_rsp - t4) / 1000.0
    if rx_first_req is not None and row.get("req_segs"):
        row["wake_req"] = (max(ts for _sn, ts in row["req_segs"])
                           - rx_first_req) / 1000.0
    if rx_first_rsp is not None and row.get("rsp_segs"):
        row["wake_rsp"] = (max(ts for _sn, ts in row["rsp_segs"])
                           - rx_first_rsp) / 1000.0
    # measured READ fabric inside rx terms (bigdata path; 0 for SMALL_DATA)
    fab_read = 0.0
    have_rx = bool(req_rx or rsp_rx)
    if have_rx:
        for groups in (req_rx, rsp_rx):
            for _sn, evs in groups:
                for frm, to, dur in iter_seg_durations(evs,
                                                       row.get("sanity_us")):
                    if (frm, to) in _FABRIC_READ_PAIRS:
                        fab_read += dur
        row["fab_read"] = fab_read
    if s3_req is not None and rx_first_req is not None:
        row["d_req"] = (rx_first_req - s3_req) / 1000.0   # theta + fab leg
    if s3_rsp is not None and rx_first_rsp is not None:
        row["d_rsp"] = (rx_first_rsp - s3_rsp) / 1000.0   # -theta + fab leg
    terms = ("tx_req", "rx_req", "tx_rsp", "rx_rsp")
    if all(k in row for k in terms):
        sw = sum(row[k] for k in terms)
        row["fab_send"] = row["link"] - sw
        row["sw_total"] = sw - row.get("fab_read", 0.0)
        row["fabric_total"] = row["fab_send"] + row.get("fab_read", 0.0)


def print_stage_waterfall(row):
    """Per-RPC stage waterfall for --top: four direction groups, each offer
    group printed with per-event relative offsets and segment durations,
    followed by the fabric-vs-software decomposition line."""
    fd_c, fd_s = row.get("fd_c", -1), row.get("fd_s", -1)
    sanity_us = row.get("sanity_us")
    for label, gkey, fd in (("Client Send (req TX)", "req_tx_g", fd_c),
                            ("Server Recv (req RX)", "req_rx_g", fd_s),
                            ("Server Send (rsp TX)", "rsp_tx_g", fd_s),
                            ("Client Recv (rsp RX)", "rsp_rx_g", fd_c)):
        groups = row.get(gkey)
        if not groups:
            continue
        print("    %s fd=%d offers=%d:" % (label, fd, len(groups)))
        for sn, evs in groups:
            t0 = evs[0][0]
            print("      offer first_sn=%d:" % sn)
            for i, (ts, sid) in enumerate(evs):
                rel = (ts - t0) / 1000.0
                if i + 1 < len(evs):
                    dur = (evs[i + 1][0] - ts) / 1000.0
                    bad = sanity_us is not None and abs(dur) > sanity_us
                    tail = "  +%-9.2f-> %s%s" % (
                        dur, STAGE_NAMES.get(evs[i + 1][1], "?"),
                        "  [READ wire]" if (sid, evs[i + 1][1]) ==
                        (STAGE_UMQ_POST_READ, STAGE_READ_CQE) else "")
                    if bad:
                        tail += "  [>sanity, excluded]"
                else:
                    tail = ""
                print("        +%10.2fus  %-16s%s" %
                      (rel, STAGE_NAMES.get(sid, "?%d" % sid), tail))

    def f(key):
        return "%.2f" % row[key] if key in row else "-"
    if any(k in row for k in ("tx_req", "rx_req", "tx_rsp", "rx_rsp")):
        line = ("    fab vs sw: tx_req=%s rx_req=%s tx_rsp=%s rx_rsp=%s | "
                "SW_total=%s FAB_send=%s FAB_read=%s" % (
                    f("tx_req"), f("rx_req"), f("tx_rsp"), f("rx_rsp"),
                    f("sw_total"), f("fab_send"), f("fab_read")))
        if "fab_req" in row:
            line += " | fab_req=%s fab_rsp=%s (APPROX)" % (
                f("fab_req"), f("fab_rsp"))
        print(line)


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
    ap.add_argument("--sanity-window-ms", type=int, default=50,
                    help="time window (ms) around T1/T2/T3/T4 used to reject "
                         "cross-generation bridge/stage mismatches (default 50)")
    ap.add_argument("--split-fabric", action="store_true",
                    help="estimate the inter-node clock offset theta from "
                         "median cross-node stage gaps and report per-direction "
                         "APPROX fabric leg latencies (symmetric-traffic "
                         "assumption; their sum equals FAB_send exactly)")
    ap.add_argument("--theta-window-s", type=float, default=10.0,
                    help="keep joins whose T3-T1 is within this many seconds "
                         "of the densest theta cluster (default 10); rejects "
                         "cross-process/cross-run false joins caused by cid "
                         "reuse between brpc processes")
    ap.add_argument("--no-theta-filter", action="store_true",
                    help="disable the theta-cluster false-join filter")
    args = ap.parse_args()
    sanity_ns = args.sanity_window_ms * 1_000_000
    sanity_us = args.sanity_window_ms * 1000.0

    client, bad_c = load_brpc(args.client, {POINT_T1, POINT_T2})
    server, bad_s = load_brpc(args.server, {POINT_T3, POINT_T4})

    # Phase-3 byte-offset bridge: cid -> per-SN delivery segments.
    # Phase-4 stage events ride on the same logs (S rows; batch-covering
    # UmqPostSend rows carry sn_count and become range events).
    req_map, rsp_map = {}, {}
    stage_c, stage_s = {}, {}
    ranges_c, ranges_s = None, None
    bridge_notes = []
    if args.server_pkt:
        rows_s, stage_s, range_s, bad_ps = load_pkt(args.server_pkt)
        gens_s = build_pkt_gens(rows_s)
        ranges_s = prep_ranges(range_s)
        req_map, st_s = assign_segments(server, POINT_T3, gens_s, sanity_ns)
        bridge_notes.append(
            "server-pkt: %s (%d fds, %d pkt gens, %d stage keys, %d range fds, "
            "%d bad lines); req segs aligned to %d cids (msgs_without_fd=%d, "
            "msgs_no_pkt_gen=%d, tail_segs_inflight=%d, sanity_rejected=%d)" % (
                args.server_pkt, len(rows_s), st_s["n_pkt_gens"], len(stage_s),
                len(range_s), bad_ps, len(req_map), st_s["msgs_without_fd"],
                st_s["msgs_no_pkt_gen"], st_s["tail_segs_inflight"],
                st_s["sanity_rejected"]))
        odd = [d for d in st_s["deltas"] if abs(d[2]) >= OFFSET_FLOOR_BYTES]
        if odd:
            bridge_notes.append(
                "  cursor-offset windows (brpc bc - ubs bc, umq reconnect "
                "under a live brpc socket): %s" %
                ", ".join("fd=%d t0=%d delta=%d (%s)" % d for d in odd[:8]))
    if args.client_pkt:
        rows_c, stage_c, range_c, bad_pc = load_pkt(args.client_pkt)
        gens_c = build_pkt_gens(rows_c)
        ranges_c = prep_ranges(range_c)
        rsp_map, st_c = assign_segments(client, POINT_T2, gens_c, sanity_ns)
        bridge_notes.append(
            "client-pkt: %s (%d fds, %d pkt gens, %d stage keys, %d range fds, "
            "%d bad lines); rsp segs aligned to %d cids (msgs_without_fd=%d, "
            "msgs_no_pkt_gen=%d, tail_segs_inflight=%d, sanity_rejected=%d)" % (
                args.client_pkt, len(rows_c), st_c["n_pkt_gens"], len(stage_c),
                len(range_c), bad_pc, len(rsp_map), st_c["msgs_without_fd"],
                st_c["msgs_no_pkt_gen"], st_c["tail_segs_inflight"],
                st_c["sanity_rejected"]))
        odd = [d for d in st_c["deltas"] if abs(d[2]) >= OFFSET_FLOOR_BYTES]
        if odd:
            bridge_notes.append(
                "  cursor-offset windows (brpc bc - ubs bc, umq reconnect "
                "under a live brpc socket): %s" %
                ", ".join("fd=%d t0=%d delta=%d (%s)" % d for d in odd[:8]))
    have_stage = bool(stage_c or stage_s or ranges_c or ranges_s)

    rows = []          # dict per joined RPC
    only_client = 0    # cids with T1/T2 but no matching server T3/T4
    only_server = 0
    incomplete_c = 0   # cids missing T1 or T2
    incomplete_s = 0

    # Pass A: four-point rows + byte-bridge segments (no stage lookup yet).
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
            "fd_c": cp[POINT_T1][1],
            "fd_s": sp[POINT_T3][1],
            "sanity_us": sanity_us,
            "t1": t1, "t2": t2, "t3": t3, "t4": t4,
            "d_theta": t3 - t1,   # = theta + one-way req latency (ns)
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

    # Theta-cluster filter: cid values repeat across brpc processes (bthread_id
    # slots are reused deterministically), so a server log can "join" against
    # a client log from a DIFFERENT run/process. Genuine joins satisfy
    # T3-T1 = theta + O(link), one tight cluster; false joins scatter.
    theta_rejected = 0
    theta_hat_c = None
    if not args.no_theta_filter and len(rows) >= 3:
        ds = sorted(r["d_theta"] for r in rows)
        theta_hat_c, n_cluster = theta_cluster(ds)
        keep = [r for r in rows
                if abs(r["d_theta"] - theta_hat_c) <= args.theta_window_s * 1e9]
        theta_rejected = len(rows) - len(keep)
        rows = keep

    # Pass B: stage groups + fabric/software decomposition on surviving rows.
    if have_stage:
        for row in rows:
            if row["fd_c"] < 0 or row["fd_s"] < 0:
                continue
            t1, t2, t3, t4 = row["t1"], row["t2"], row["t3"], row["t4"]
            req_segs = row.get("req_segs")
            rsp_segs = row.get("rsp_segs")
            # Phase-4: match stage-event groups by (fd, first_sn in sn_set).
            # req TX events live in the client log (fd_c) but share the
            # sender's SN space with the server-log P rows that built req
            # sn_set; rsp is symmetric. RX groups get a delivery endpoint
            # from the bridge's own (generation-correct) segment stamps.
            # Every event source is filtered to the RPC's time window in the
            # OWNING endpoint's clock: TX req / RX rsp anchor on client-clock
            # T1/T2, RX req / TX rsp on server-clock T3/T4 (the two clocks
            # differ by an unknown boot offset, so windows never cross logs).
            if req_segs:
                req_sns = {sn for sn, _ts in req_segs}
                req_seg_ts = defaultdict(int)
                for sn, ts in req_segs:
                    req_seg_ts[sn] = max(req_seg_ts[sn], ts)
                row["req_tx_g"] = collect_stage_groups(
                    stage_c, ranges_c, None, row["fd_c"], req_sns, False,
                    t1 - sanity_ns, t1 + sanity_ns)
                row["req_rx_g"] = collect_stage_groups(
                    stage_s, None, req_seg_ts, row["fd_s"], req_sns, True,
                    t3 - sanity_ns, t3 + sanity_ns)
            if rsp_segs:
                rsp_sns = {sn for sn, _ts in rsp_segs}
                rsp_seg_ts = defaultdict(int)
                for sn, ts in rsp_segs:
                    rsp_seg_ts[sn] = max(rsp_seg_ts[sn], ts)
                row["rsp_tx_g"] = collect_stage_groups(
                    stage_s, ranges_s, None, row["fd_s"], rsp_sns, False,
                    t4 - sanity_ns, t4 + sanity_ns)
                row["rsp_rx_g"] = collect_stage_groups(
                    stage_c, None, rsp_seg_ts, row["fd_c"], rsp_sns, True,
                    t2 - sanity_ns, t2 + sanity_ns)
            segsum = defaultdict(float)
            for gkey in ("req_tx_g", "req_rx_g", "rsp_tx_g", "rsp_rx_g"):
                for _sn, evs in row.get(gkey, ()):
                    for frm, to, dur in iter_seg_durations(evs, sanity_us):
                        segsum[(frm, to)] += dur  # multi-offer RPC: sum
            if segsum:
                row["segsum"] = dict(segsum)
                row["stage_total"] = sum(segsum.values())
                row["unattr"] = row["link"] - row["stage_total"]
            decompose_row(row, t1, t2, t3, t4)

    for cid, sp in server.items():
        if cid not in client:
            if POINT_T3 in sp and POINT_T4 in sp:
                only_server += 1
            else:
                incomplete_s += 1

    # --split-fabric: theta_hat from medians of the two cross-node stage gaps.
    theta_hat = None
    if args.split_fabric:
        d_req = sorted(r["d_req"] for r in rows if "d_req" in r)
        d_rsp = sorted(r["d_rsp"] for r in rows if "d_rsp" in r)
        if d_req and d_rsp:
            theta_hat = (pct(d_req, 50) - pct(d_rsp, 50)) / 2.0
            for r in rows:
                if "d_req" in r:
                    r["fab_req"] = r["d_req"] - theta_hat
                if "d_rsp" in r:
                    r["fab_rsp"] = r["d_rsp"] + theta_hat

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
    if theta_hat_c is not None:
        print("  theta filter: densest T3-T1 cluster theta=%.3fs; kept window "
              "+/-%.0fs; theta_rejected=%d (cid values repeat across brpc "
              "processes -- rejected joins are cross-run/cross-process "
              "mismatches, NOT real RPCs)" % (
                  theta_hat_c / 1e9, args.theta_window_s, theta_rejected))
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

    # Phase-4 aggregate: per-event-pair segment durations (one sample per
    # adjacent pair inside one offer group; NOT per-RPC sums, so counts track
    # offer count). READ wire = UmqPostRead→ReadCqe, same-node same-clock.
    if have_stage:
        agg = defaultdict(list)
        n_groups = 0
        for r in rows:
            for gkey in ("req_tx_g", "req_rx_g", "rsp_tx_g", "rsp_rx_g"):
                for _sn, evs in r.get(gkey, ()):
                    n_groups += 1
                    for frm, to, dur in iter_seg_durations(evs, sanity_us):
                        agg[(frm, to)].append(dur)
        if agg:
            print("-" * 72)
            print("Stage segments (per event-pair, us; %d offer groups matched):"
                  % n_groups)
            for frm, to in sorted(agg, key=lambda k: (
                    _STAGE_ORDER.get(k[0], 99), _STAGE_ORDER.get(k[1], 99))):
                describe(seg_label(frm, to), agg[(frm, to)])
            describe("stage_total", [r["stage_total"] for r in rows
                                     if "stage_total" in r])
            describe("unattr", [r["unattr"] for r in rows if "unattr" in r])
            print("  note: unattr = link_time - Σ stage segments = cross-node "
                  "OFFER SEND legs + brpc-internal gaps (T1→TX entry, etc.)")

    # Phase-6 aggregate: fabric vs software decomposition. The identity uses
    # only same-node same-clock terms, so FAB_send is theta-free; percentages
    # are against the mean link_time of the full-identity subset.
    full = [r for r in rows if "fab_send" in r]
    if full:
        link_avg = sum(r["link"] for r in full) / len(full)

        def describe_pct(name, vals):
            if not vals:
                describe(name, [])
                return
            share = 100.0 * (sum(vals) / len(vals)) / link_avg if link_avg else 0.0
            describe(name, vals, unit="us, %.1f%% of link avg" % share)

        print("-" * 72)
        print("Fabric vs Software breakdown (per-RPC, us; identity: link_time =")
        print("  tx_req + rx_req + tx_rsp + rx_rsp + FAB_send; FAB_read is the")
        print("  measured UmqPostRead->ReadCqe subset inside rx terms):")
        describe_pct("tx_req", [r["tx_req"] for r in full])
        describe_pct("rx_req", [r["rx_req"] for r in full])
        describe_pct("tx_rsp", [r["tx_rsp"] for r in full])
        describe_pct("rx_rsp", [r["rx_rsp"] for r in full])
        describe_pct("SW_total", [r["sw_total"] for r in full])
        describe_pct("FAB_send", [r["fab_send"] for r in full])
        if any("fab_read" in r and r["fab_read"] > 0 for r in full):
            describe_pct("FAB_read", [r["fab_read"] for r in full])
        describe_pct("FABRIC_total", [r["fabric_total"] for r in full])
        describe("link_ref", [r["link"] for r in full])
        n_no_req = sum(1 for r in rows if "rx_req" not in r and "tx_req" not in r)
        n_no_rsp = sum(1 for r in rows if "rx_rsp" not in r and "tx_rsp" not in r)
        print("  coverage: full-identity RPCs = %d (%.1f%% of joined); "
              "no req-side terms=%d, no rsp-side terms=%d" % (
                  len(full), 100.0 * len(full) / len(rows) if rows else 0.0,
                  n_no_req, n_no_rsp))
        print("  sub-terms (diagnostics, partial coverage):")
        describe("gap_t1_tx", [r["gap_t1_tx"] for r in rows if "gap_t1_tx" in r])
        describe("gap_t4_tx", [r["gap_t4_tx"] for r in rows if "gap_t4_tx" in r])
        describe("wake_req", [r["wake_req"] for r in rows if "wake_req" in r])
        describe("wake_rsp", [r["wake_rsp"] for r in rows if "wake_rsp" in r])
        if theta_hat is not None:
            print("  --split-fabric: theta_hat=%.2fus (clock offset estimate, "
                  "symmetric-traffic assumption; per-RPC legs are APPROX, "
                  "their sum equals FAB_send):" % theta_hat)
            describe("fab_req", [r["fab_req"] for r in rows if "fab_req" in r],
                     unit="us APPROX")
            describe("fab_rsp", [r["fab_rsp"] for r in rows if "fab_rsp" in r],
                     unit="us APPROX")
        neg = {k: sum(1 for r in full if r.get(k, 0) < 0)
               for k in ("tx_req", "rx_req", "tx_rsp", "rx_rsp", "fab_send")}
        if any(neg.values()):
            print("  sanity: negative decomposition terms: %s -- expect ~0 "
                  "(stage misattribution or batch posted before T1)" %
                  " ".join("%s=%d" % kv for kv in neg.items() if kv[1]))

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
                  "cut-out is at/after last segment delivery (small negatives "
                  "come from received_us being stamped before the read that "
                  "triggers delivery)" % (neg_rt, neg_pt))

    if args.top > 0 and rows:
        print("-" * 72)
        print("Top %d slowest RPCs by link_time:" % min(args.top, len(rows)))
        hdr = "  %-22s %10s %10s %10s" % ("cid", "e2e(us)", "server(us)", "link(us)")
        if bridge_notes:
            hdr += "  %6s %10s %10s  %6s %10s %10s %12s" % (
                "reqseg", "reqspan", "reqtail", "rspseg", "rspspan", "rsptail", "wireresid")
        if have_stage:
            hdr += " %10s %10s" % ("stage_tot", "unattr")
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
            if have_stage:
                line += " %10s %10s" % (
                    "%.2f" % r["stage_total"] if "stage_total" in r else "-",
                    "%.2f" % r["unattr"] if "unattr" in r else "-")
            print(line)
            if "req_segs" in r:
                print("    req SNs (server): %s" % fmt_sns(r["req_segs"]))
            if "rsp_segs" in r:
                print("    rsp SNs (client): %s" % fmt_sns(r["rsp_segs"]))
            if have_stage and ("segsum" in r or "tx_req" in r):
                print_stage_waterfall(r)

    if args.csv:
        cols = ["cid", "e2e", "sprc", "link", "req_nseg", "req_span", "req_tail",
                "rsp_nseg", "rsp_span", "rsp_tail", "wire_resid",
                "stage_total", "unattr",
                "tx_req", "rx_req", "tx_rsp", "rx_rsp",
                "sw_total", "fab_send", "fab_read", "fabric_total",
                "gap_t1_tx", "gap_t4_tx", "wake_req", "wake_rsp",
                "fab_req", "fab_rsp"]
        names = {"e2e": "e2e_us", "sprc": "server_prc_us", "link": "link_us",
                 "req_span": "req_span_us", "req_tail": "req_tail_us",
                 "rsp_span": "rsp_span_us", "rsp_tail": "rsp_tail_us",
                 "wire_resid": "wire_resid_us", "stage_total": "stage_total_us",
                 "unattr": "unattr_us",
                 "tx_req": "tx_req_us", "rx_req": "rx_req_us",
                 "tx_rsp": "tx_rsp_us", "rx_rsp": "rx_rsp_us",
                 "sw_total": "sw_total_us", "fab_send": "fab_send_us",
                 "fab_read": "fab_read_us", "fabric_total": "fabric_total_us",
                 "gap_t1_tx": "gap_t1_tx_us", "gap_t4_tx": "gap_t4_tx_us",
                 "wake_req": "wake_req_us", "wake_rsp": "wake_rsp_us",
                 "fab_req": "fab_req_us", "fab_rsp": "fab_rsp_us"}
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

#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Synthetic end-to-end test for join_rpc_trace.py phase-3 bridge,
phase-4 stage events (S rows), phase-6 cursor-restart generations and the
fabric-vs-software decomposition."""
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
JOIN = os.path.join(HERE, "join_rpc_trace.py")

# brpc 6-col: point cid port fd ts_ns byte_cursor
client_rpc = "\n".join([
    "1\t100\t5000\t9\t1000000\t0",      # T1 cid100
    "2\t100\t5000\t9\t1500000\t300",    # T2 cid100, rsp ends at bc=300
    "1\t101\t5000\t9\t2000000\t0",      # T1 cid101
    "2\t101\t5000\t9\t2400000\t600",    # T2 cid101, rsp ends at bc=600
    "bad line",
    "1\t999\t5000\t9\t50\t0",           # cid999 T1/T2 on client only
    "2\t999\t5000\t9\t100\t100",        #   -> only_client
])
server_rpc = "\n".join([
    "3\t100\t8000\t7\t9000000\t1000",   # T3 cid100, req ends at bc=1000
    "4\t100\t8000\t7\t9200000\t0",      # T4 cid100
    "3\t101\t8000\t7\t9400000\t1500",   # T3 cid101, req ends at bc=1500
    "4\t101\t8000\t7\t9450000\t0",      # T4 cid101
    "3\t998\t8000\t7\t100\t50\textra",  # malformed -> bad
])
# ubs pkt: fd sn byte_cursor ts_ns
server_pkt = "\n".join([
    "7\t1\t500\t8900000",               # seg1 -> cid100
    "7\t2\t1000\t8950000",              # seg2 -> cid100 (bc == msg bc)
    "7\t3\t1500\t9300000",              # seg3 -> cid101
    "7\t4\t1800\t9999999",              # tail: in-flight, unassigned
])
client_pkt = "\n".join([
    "9\t5\t300\t1450000",               # rsp seg -> cid100
    "9\t6\t600\t2380000",               # rsp seg -> cid101
])

# ---------------------------------------------------------------------------
# Phase-4 fixture: one bigdata RPC (cid200), one offer per direction.
# req offer first_sn=100 (2 fragments, P rows share sn=100), fd_c=9 / fd_s=7
# rsp offer first_sn=50  (1 fragment),                          fd_c=9 / fd_s=7
# link = e2e(1000us) - sprc(200us) = 800us
client_rpc4 = "\n".join([
    "1\t200\t5000\t9\t1000000\t0",      # T1
    "2\t200\t5000\t9\t2000000\t300",    # T2 (rsp bc=300)
])
server_rpc4 = "\n".join([
    "3\t200\t8000\t7\t9000000\t1000",   # T3 (req bc=1000)
    "4\t200\t8000\t7\t9200000\t0",      # T4
])
# client log: req TX stage events (fd=9, sn=100) + rsp RX events (fd=9, sn=50)
#             + rsp P row
client_pkt4 = "\n".join([
    "S\t1\t9\t100\t1010000",            # TrySenderPost
    "S\t2\t9\t100\t1015000",            # FlushPendingOffer   (+5us)
    "S\t3\t9\t100\t1017000",            # UmqPostSend         (+2us)
    "S\t5\t9\t50\t1950000",             # rsp RX chain (client clock)
    "S\t6\t9\t50\t1954000",             #   (+4us)
    "S\t7\t9\t50\t1957000",             #   (+3us)
    "S\t4\t9\t50\t1969000",             #   (+12us READ wire)
    "S\t8\t9\t50\t1976000",             #   (+7us)
    "S\t9\t9\t50\t1977000",             #   (+1us)
    "S\t10\t9\t50\t1978000",            #   (+1us)
    "9\t50\t300\t1980000",              # rsp P row: delivered (+2us wake)
])
# server log: req RX stage events (fd=7, sn=100) + rsp TX events (fd=7, sn=50)
#             + req P rows (both fragments carry sn=100)
server_pkt4 = "\n".join([
    "S\t5\t7\t100\t8900000",            # HandleRxCtrl
    "S\t6\t7\t100\t8904700",            # DoReadOffer         (+4.7us)
    "S\t7\t7\t100\t8908500",            # UmqPostRead         (+3.8us)
    "S\t4\t7\t100\t8923500",            # ReadCqe             (+15us READ wire)
    "S\t8\t7\t100\t8931800",            # FinalizeIo          (+8.3us)
    "S\t9\t7\t100\t8932900",            # DeliverToRxQ        (+1.1us)
    "S\t10\t7\t100\t8933800",           # SendSimpleCtrl      (+0.9us)
    "S\t1\t7\t50\t9210000",             # rsp TX chain (server clock)
    "S\t2\t7\t50\t9214000",             #   (+4us)
    "S\t3\t7\t50\t9216000",             #   (+2us)
    "7\t100\t600\t8934000",             # req P row frag1 (delivered)
    "7\t100\t1000\t8936300",            # req P row frag2 (delivered, +2.5us wake)
])


# ---------------------------------------------------------------------------
# Phase-5 fixture: SMALL_DATA RPCs with batch range events + RxCqeData.
# Two RPCs share ONE posted batch per direction (KeepWrite coalescing):
#   req batch (client): SNs 200,201 (cid300, 2 segs) + 202 (cid301, 1 seg)
#     -> ONE UmqPostSend row with sn_count=3 (range [200,202])
#   rsp batch (server): SNs 201 (cid300) + 202 (cid301)
#     -> ONE UmqPostSend row with sn_count=2 (range [201,202])
# rsp SN values deliberately overlap the req range numerically to prove
# direction isolation (RX groups must NOT absorb TX range events).
# link: cid300 = 1000-200 = 800us; cid301 = 1000-50 = 950us
client_rpc5 = "\n".join([
    "1\t300\t5000\t9\t1000000\t0",      # T1 cid300
    "2\t300\t5000\t9\t2000000\t150",    # T2 (rsp bc=150)
    "1\t301\t5000\t9\t1100000\t0",      # T1 cid301
    "2\t301\t5000\t9\t2100000\t300",    # T2 (rsp bc=300)
])
server_rpc5 = "\n".join([
    "3\t300\t8000\t7\t9000000\t1000",   # T3 cid300 (req bc=1000)
    "4\t300\t8000\t7\t9200000\t0",      # T4
    "3\t301\t8000\t7\t9100000\t1500",   # T3 cid301 (req bc=1500)
    "4\t301\t8000\t7\t9150000\t0",      # T4
])
client_pkt5 = "\n".join([
    "S\t1\t9\t200\t1010000",            # req batch TrySenderPost (entry_sn=200)
    "S\t3\t9\t200\t1017000\t3",         # req batch UmqPostSend range [200,202]
    "S\t11\t9\t201\t1950000",           # cid300 rsp RX CQE dispatch
    "9\t201\t150\t1955000",             # cid300 rsp P row (delivered, +5us)
    "S\t11\t9\t202\t1960000",           # cid301 rsp RX CQE dispatch
    "9\t202\t300\t1965000",             # cid301 rsp P row (delivered, +5us)
])
server_pkt5 = "\n".join([
    "S\t11\t7\t200\t8900000",           # cid300 req seg1 RX CQE
    "7\t200\t500\t8905000",             #   delivered (+5us)
    "S\t11\t7\t201\t8910000",           # cid300 req seg2 RX CQE
    "7\t201\t1000\t8915000",            #   delivered (+5us)
    "S\t11\t7\t202\t8920000",           # cid301 req RX CQE
    "7\t202\t1500\t8925000",            #   delivered (+5us)
    "S\t1\t7\t201\t9300000",            # rsp batch TrySenderPost (entry_sn=201)
    "S\t3\t7\t201\t9305000\t2",         # rsp batch UmqPostSend range [201,202]
])


# ---------------------------------------------------------------------------
# Phase-6 fixture A: cursor-restart generations + delta alignment.
# A UMQ reconnect under a surviving brpc socket resets the ubs-side cursor
# (sn/bc restart at 0) while brpc's bc keeps counting. Server fd 7:
#   pkt gen1: sn0/bc50000, sn1/bc100000, sn2/bc150000  (ts ~8.89e6..9.05e6)
#   pkt gen2: sn0/bc50000, sn1/bc100000                (ts ~70.0e6..70.1e6)
#   brpc T3:  cid400 bc100000, cid401 bc150000 (gen1 window)
#             cid402 bc250000 (gen2 window; delta = 250000-100000 = 150000,
#             above OFFSET_FLOOR_BYTES so it is applied, not snapped to 0)
# S11 keys (7,0)/(7,1) collide across generations -- the RPC time window
# must keep gen1 events out of cid402's group and vice versa (no bogus
# RxCqeData->RxCqeData pair spanning the ~61s restart gap).
client_rpc6 = "\n".join([
    "1\t400\t5000\t9\t1000000\t0",
    "2\t400\t5000\t9\t2000000\t300",
    "1\t401\t5000\t9\t1050000\t0",
    "2\t401\t5000\t9\t2500000\t600",
    "1\t402\t5000\t9\t60000000\t0",
    "2\t402\t5000\t9\t60500000\t900",
])
server_rpc6 = "\n".join([
    "3\t400\t8000\t7\t9000000\t100000",
    "4\t400\t8000\t7\t9200000\t0",
    "3\t401\t8000\t7\t9100000\t150000",
    "4\t401\t8000\t7\t9300000\t0",
    "3\t402\t8000\t7\t70200000\t250000",
    "4\t402\t8000\t7\t70300000\t0",
])
client_pkt6 = "\n".join([
    "S\t11\t9\t500\t1945000",
    "9\t500\t300\t1950000",
    "S\t11\t9\t501\t2445000",
    "9\t501\t600\t2450000",
    "S\t11\t9\t502\t60445000",
    "9\t502\t900\t60450000",
])
server_pkt6 = "\n".join([
    # pkt gen1 (bc 50000/100000/150000)
    "S\t11\t7\t0\t8888000",
    "7\t0\t50000\t8890000",
    "S\t11\t7\t1\t8893000",
    "7\t1\t100000\t8895000",
    "S\t11\t7\t2\t9048000",
    "7\t2\t150000\t9050000",
    # pkt gen2 after cursor restart (bc counts from 0 again)
    "S\t11\t7\t0\t69995000",
    "7\t0\t50000\t70000000",
    "S\t11\t7\t1\t70095000",
    "7\t1\t100000\t70100000",
])

# ---------------------------------------------------------------------------
# Phase-6 fixture B: fabric-vs-software decomposition identity.
# One SMALL_DATA RPC (cid500), server clock = client clock + 8ms (theta).
#   T1=1000000  S1_req=1002000  S3_req(range)=1007000     -> tx_req  = 7us
#   fab leg req = 15us -> S11_req=9022000, delivered=9027000, T3=9030000
#                                                          -> rx_req  = 8us
#   T4=9040000 (sprc=10us)  S1_rsp=9042000 S3_rsp=9046000 -> tx_rsp  = 6us
#   fab leg rsp = 10us -> S11_rsp=1056000, delivered=1061000, T2=1064000
#                                                          -> rx_rsp  = 8us
#   e2e=64us link=54us; identity: 7+8+6+8+FAB_send=54 -> FAB_send=25us
#   SW_total=29us FABRIC_total=25us (no READ on the small path)
#   --split-fabric: d_req=8015us d_rsp=-7990us theta_hat=8002.5us
#                   fab_req=fab_rsp=12.5us (APPROX, symmetric split)
client_rpc7 = "\n".join([
    "1\t500\t5000\t9\t1000000\t0",
    "2\t500\t5000\t9\t1064000\t300",
])
server_rpc7 = "\n".join([
    "3\t500\t8000\t7\t9030000\t1000",
    "4\t500\t8000\t7\t9040000\t0",
])
client_pkt7 = "\n".join([
    "S\t1\t9\t300\t1002000",
    "S\t3\t9\t300\t1007000\t1",     # UmqPostSend range [300,300]
    "S\t11\t9\t400\t1056000",
    "9\t400\t300\t1061000",
])
server_pkt7 = "\n".join([
    "S\t11\t7\t300\t9022000",
    "7\t300\t1000\t9027000",
    "S\t1\t7\t400\t9042000",
    "S\t3\t7\t400\t9046000\t1",     # UmqPostSend range [400,400]
])


# ---------------------------------------------------------------------------
# Phase-6 fixture C: theta-cluster false-join filter. cid values repeat
# across brpc processes (deterministic bthread_id slot reuse), so a server
# log from run B can "join" a client log from run A. Genuine joins have
# T3-T1 = theta + O(ms): cid600/602 cluster at ~8ms; cid601's T3 is 50s
# off (different run) and must be rejected.
client_rpc8 = "\n".join([
    "1\t600\t5000\t9\t1000000\t0",
    "2\t600\t5000\t9\t2000000\t300",
    "1\t601\t5000\t9\t1100000\t0",
    "2\t601\t5000\t9\t2100000\t450",
    "1\t602\t5000\t9\t1200000\t0",
    "2\t602\t5000\t9\t2200000\t600",
])
server_rpc8 = "\n".join([
    "3\t600\t8000\t7\t9000000\t1000",
    "4\t600\t8000\t7\t9200000\t0",
    "3\t601\t8000\t7\t50000000000\t1200",   # 50s off the theta cluster
    "4\t601\t8000\t7\t50000500000\t0",
    "3\t602\t8000\t7\t9300000\t1500",
    "4\t602\t8000\t7\t9400000\t0",
])


def write(d, name, content):
    p = os.path.join(d, name)
    with open(p, "w") as f:
        f.write(content + "\n")
    return p


def main():
    d = tempfile.mkdtemp(prefix="join_test_")
    c = write(d, "rpc_trace_c.log", client_rpc)
    s = write(d, "rpc_trace_s.log", server_rpc)
    cp = write(d, "ubs_pkt_trace_c.log", client_pkt)
    sp = write(d, "ubs_pkt_trace_s.log", server_pkt)
    csv = os.path.join(d, "out.csv")

    out = subprocess.run(
        [sys.executable, JOIN, "--client", c, "--server", s,
         "--client-pkt", cp, "--server-pkt", sp, "--top", "2", "--csv", csv],
        capture_output=True, text=True)
    print(out.stdout)
    if out.returncode != 0:
        print(out.stderr)
        return 1

    fails = []

    def check(name, cond):
        print(("PASS" if cond else "FAIL") + ": " + name)
        if not cond:
            fails.append(name)

    o = out.stdout
    check("joined 2 RPCs", "joined RPCs: 2" in o)
    check("only_client counted", "only_client=1" in o)
    check("req segs aligned to 2 cids", "req segs aligned to 2 cids" in o)
    check("tail segs inflight=1", "tail_segs_inflight=1" in o)
    # cid100: e2e=500us sprc=200us link=300us req_span=50us req_tail=50us
    # cid101: e2e=400us sprc=50us link=350us rsp_tail=20us
    check("top1 is cid101 (link 350us)", "101" in o.split("Top 2 slowest")[1].splitlines()[2])
    with open(csv) as f:
        lines = f.read().strip().splitlines()
    hdr = lines[0].split(",")
    check("csv header", hdr == ["cid", "e2e_us", "server_prc_us", "link_us",
                                "req_nseg", "req_span_us", "req_tail_us",
                                "rsp_nseg", "rsp_span_us", "rsp_tail_us",
                                "wire_resid_us", "stage_total_us", "unattr_us",
                                "tx_req_us", "rx_req_us", "tx_rsp_us",
                                "rx_rsp_us", "sw_total_us", "fab_send_us",
                                "fab_read_us", "fabric_total_us",
                                "gap_t1_tx_us", "gap_t4_tx_us",
                                "wake_req_us", "wake_rsp_us",
                                "fab_req_us", "fab_rsp_us"])
    r100 = {k: v for k, v in zip(hdr, lines[1].split(","))}
    r101 = {k: v for k, v in zip(hdr, lines[2].split(","))}
    check("cid100 link=300", r100["link_us"] == "300.00")
    check("cid100 req_nseg=2", r100["req_nseg"] == "2")
    check("cid100 req_span=50us", r100["req_span_us"] == "50.00")
    check("cid100 req_tail=50us", r100["req_tail_us"] == "50.00")
    check("cid100 rsp_tail=50us", r100["rsp_tail_us"] == "50.00")
    check("cid100 wire_resid=200us", r100["wire_resid_us"] == "200.00")
    check("cid100 no stage events -> empty cols",
          r100["stage_total_us"] == "" and r100["unattr_us"] == ""
          and r100["tx_req_us"] == "" and r100["fab_send_us"] == ""
          and r100["fabric_total_us"] == "")
    check("cid101 link=350", r101["link_us"] == "350.00")
    check("cid101 req_nseg=1", r101["req_nseg"] == "1")
    check("cid101 req_span=0", r101["req_span_us"] == "0.00")
    check("cid101 req_tail=100us", r101["req_tail_us"] == "100.00")
    check("cid101 rsp_tail=20us", r101["rsp_tail_us"] == "20.00")

    # ------------------------------------------------------------------
    # Phase-4 stage events: one bigdata RPC, one offer per direction.
    # stage_total = TX(5+2) + RX(4.7+3.8+15+8.3+1.1+0.9+2.5)
    #             + TX(4+2) + RX(4+3+12+7+1+1+2) = 79.3us
    # unattr = link(800) - 79.3 = 720.7us
    c4f = write(d, "rpc4_c.log", client_rpc4)
    s4f = write(d, "rpc4_s.log", server_rpc4)
    cp4 = write(d, "pkt4_c.log", client_pkt4)
    sp4 = write(d, "pkt4_s.log", server_pkt4)
    csv4 = os.path.join(d, "out4.csv")
    out4 = subprocess.run(
        [sys.executable, JOIN, "--client", c4f, "--server", s4f,
         "--client-pkt", cp4, "--server-pkt", sp4, "--top", "1", "--csv", csv4],
        capture_output=True, text=True)
    if out4.returncode != 0:
        print(out4.stderr)
        fails.append("phase4 run")
    else:
        o4 = out4.stdout
        print(o4)
        check("phase4 joined 1 RPC", "joined RPCs: 1" in o4)
        check("stage table present", "Stage segments (per event-pair" in o4)
        check("4 offer groups matched", "4 offer groups matched" in o4)
        check("READ wire row present", "UmqPostRead->ReadCqe  [READ wire]" in o4)
        check("READ wire avg=13.50", "avg=    13.50" in o4)
        check("delivered wake row", "SendSimpleCtrl->delivered" in o4)
        check("waterfall req TX group", "Client Send (req TX) fd=9 offers=1" in o4)
        check("waterfall req RX group", "Server Recv (req RX) fd=7 offers=1" in o4)
        check("waterfall rsp TX group", "Server Send (rsp TX) fd=7 offers=1" in o4)
        check("waterfall rsp RX group", "Client Recv (rsp RX) fd=9 offers=1" in o4)
        check("waterfall offer first_sn=100", "offer first_sn=100" in o4)
        with open(csv4) as f:
            l4 = f.read().strip().splitlines()
        h4 = l4[0].split(",")
        r200 = {k: v for k, v in zip(h4, l4[1].split(","))}
        check("cid200 req_nseg=2 (frags share first_sn)",
              r200["req_nseg"] == "2")
        check("cid200 stage_total=79.30", r200["stage_total_us"] == "79.30")
        check("cid200 unattr=720.70", r200["unattr_us"] == "720.70")

    # backward-compat: 4/5-col logs, no pkt logs
    c4 = write(d, "rpc_trace_c4.log", "\n".join([
        "1\t100\t5000\t1000000",
        "2\t100\t5000\t1500000\t300",
    ]))
    s4 = write(d, "rpc_trace_s4.log", "\n".join([
        "3\t100\t8000\t9000000\t1000",
        "4\t100\t8000\t9200000",
    ]))
    out2 = subprocess.run([sys.executable, JOIN, "--client", c4, "--server", s4],
                          capture_output=True, text=True)
    check("legacy 4/5-col join works", "joined RPCs: 1" in out2.stdout
          and "300.00" in out2.stdout)

    # ------------------------------------------------------------------
    # Phase-5: batch range events + RxCqeData (SMALL_DATA path).
    # cid300 stage_total = reqTX(7) + reqRX(5+5) + rspTX(5) + rspRX(5) = 27
    # cid301 stage_total = reqRX(5) + rspRX(5) = 10 (batch non-head SNs:
    # range event only, no adjacent pair)
    c5f = write(d, "rpc5_c.log", client_rpc5)
    s5f = write(d, "rpc5_s.log", server_rpc5)
    cp5 = write(d, "pkt5_c.log", client_pkt5)
    sp5 = write(d, "pkt5_s.log", server_pkt5)
    csv5 = os.path.join(d, "out5.csv")
    out5 = subprocess.run(
        [sys.executable, JOIN, "--client", c5f, "--server", s5f,
         "--client-pkt", cp5, "--server-pkt", sp5, "--top", "2", "--csv", csv5],
        capture_output=True, text=True)
    if out5.returncode != 0:
        print(out5.stderr)
        fails.append("phase5 run")
    else:
        o5 = out5.stdout
        print(o5)
        check("phase5 joined 2 RPCs", "joined RPCs: 2" in o5)
        check("range events counted (client)", "1 range fds" in o5)
        check("RxCqeData->delivered row", "RxCqeData->delivered" in o5)
        check("batch-head TrySenderPost->UmqPostSend row",
              "TrySenderPost->UmqPostSend" in o5)
        check("10 groups matched (6 cid300 + 4 cid301)",
              "10 offer groups matched" in o5)
        # Direction isolation: rsp SN 201/202 overlap the client req range
        # [200,202] numerically; RX groups must NOT absorb UmqPostSend.
        check("no cross-direction UmqPostSend->RxCqeData",
              "UmqPostSend->RxCqeData" not in o5)
        check("no cross-direction RxCqeData->UmqPostSend",
              "RxCqeData->UmqPostSend" not in o5)
        check("waterfall batch range offer first_sn=201",
              "offer first_sn=201" in o5)
        with open(csv5) as f:
            l5 = f.read().strip().splitlines()
        h5 = l5[0].split(",")
        rows5 = {r[0]: r for r in (ln.split(",") for ln in l5[1:])}
        r300 = dict(zip(h5, rows5["300"]))
        r301 = dict(zip(h5, rows5["301"]))
        check("cid300 stage_total=27.00", r300["stage_total_us"] == "27.00")
        check("cid300 unattr=773.00", r300["unattr_us"] == "773.00")
        check("cid301 stage_total=10.00", r301["stage_total_us"] == "10.00")
        check("cid301 unattr=940.00", r301["unattr_us"] == "940.00")

    # ------------------------------------------------------------------
    # Phase-6 A: cursor-restart generations + delta-aligned bridge.
    # cid402 lives in pkt gen2 (ubs cursor restarted, brpc kept counting):
    # its segs must be found via delta=2000, and cross-generation (fd,sn)
    # key collisions must not fabricate RxCqeData->RxCqeData pairs.
    c6f = write(d, "rpc6_c.log", client_rpc6)
    s6f = write(d, "rpc6_s.log", server_rpc6)
    cp6 = write(d, "pkt6_c.log", client_pkt6)
    sp6 = write(d, "pkt6_s.log", server_pkt6)
    csv6 = os.path.join(d, "out6.csv")
    out6 = subprocess.run(
        [sys.executable, JOIN, "--client", c6f, "--server", s6f,
         "--client-pkt", cp6, "--server-pkt", sp6, "--csv", csv6],
        capture_output=True, text=True)
    if out6.returncode != 0:
        print(out6.stderr)
        fails.append("phase6 gen run")
    else:
        o6 = out6.stdout
        print(o6)
        check("phase6 joined 3 RPCs", "joined RPCs: 3" in o6)
        check("phase6 2 pkt gens detected", "2 pkt gens" in o6)
        check("phase6 delta=150000 window noted", "delta=150000" in o6)
        check("phase6 no sanity rejects", "sanity_rejected=0" in o6)
        check("phase6 no cross-gen RxCqeData->RxCqeData",
              "RxCqeData->RxCqeData" not in o6)
        with open(csv6) as f:
            l6 = f.read().strip().splitlines()
        h6 = l6[0].split(",")
        rows6 = {r[0]: r for r in (ln.split(",") for ln in l6[1:])}
        r400 = dict(zip(h6, rows6["400"]))
        r402 = dict(zip(h6, rows6["402"]))
        check("cid400 req_nseg=2 (gen1)", r400["req_nseg"] == "2")
        check("cid400 req_tail=105us", r400["req_tail_us"] == "105.00")
        check("cid402 req_nseg=2 (gen2 via delta)", r402["req_nseg"] == "2")
        check("cid402 req_tail=100us", r402["req_tail_us"] == "100.00")

    # ------------------------------------------------------------------
    # Phase-6 B: fabric-vs-software decomposition identity + theta split.
    c7f = write(d, "rpc7_c.log", client_rpc7)
    s7f = write(d, "rpc7_s.log", server_rpc7)
    cp7 = write(d, "pkt7_c.log", client_pkt7)
    sp7 = write(d, "pkt7_s.log", server_pkt7)
    csv7 = os.path.join(d, "out7.csv")
    out7 = subprocess.run(
        [sys.executable, JOIN, "--client", c7f, "--server", s7f,
         "--client-pkt", cp7, "--server-pkt", sp7, "--top", "1",
         "--split-fabric", "--csv", csv7],
        capture_output=True, text=True)
    if out7.returncode != 0:
        print(out7.stderr)
        fails.append("phase7 decomp run")
    else:
        o7 = out7.stdout
        print(o7)
        check("phase7 joined 1 RPC", "joined RPCs: 1" in o7)
        check("phase7 breakdown section", "Fabric vs Software breakdown" in o7)
        check("phase7 coverage full", "full-identity RPCs = 1 (100.0%" in o7)
        check("phase7 theta_hat", "theta_hat=8002.50us" in o7)
        check("phase7 waterfall fab line", "fab vs sw:" in o7)
        with open(csv7) as f:
            l7 = f.read().strip().splitlines()
        h7 = l7[0].split(",")
        r500 = dict(zip(h7, l7[1].split(",")))
        for col, want in (("e2e_us", "64.00"), ("server_prc_us", "10.00"),
                          ("link_us", "54.00"),
                          ("tx_req_us", "7.00"), ("rx_req_us", "8.00"),
                          ("tx_rsp_us", "6.00"), ("rx_rsp_us", "8.00"),
                          ("sw_total_us", "29.00"), ("fab_send_us", "25.00"),
                          ("fab_read_us", "0.00"),
                          ("fabric_total_us", "25.00"),
                          ("gap_t1_tx_us", "2.00"), ("gap_t4_tx_us", "2.00"),
                          ("wake_req_us", "5.00"), ("wake_rsp_us", "5.00"),
                          ("req_tail_us", "3.00"), ("rsp_tail_us", "3.00"),
                          ("wire_resid_us", "48.00"),
                          ("fab_req_us", "12.50"), ("fab_rsp_us", "12.50")):
            check("cid500 %s=%s" % (col, want), r500[col] == want)
        check("cid500 identity sw+fabric=link",
              abs(float(r500["sw_total_us"]) + float(r500["fabric_total_us"])
                  - float(r500["link_us"])) < 1e-9)

    # ------------------------------------------------------------------
    # Phase-6 C: theta-cluster filter rejects cross-run false joins.
    c8f = write(d, "rpc8_c.log", client_rpc8)
    s8f = write(d, "rpc8_s.log", server_rpc8)
    csv8 = os.path.join(d, "out8.csv")
    out8 = subprocess.run(
        [sys.executable, JOIN, "--client", c8f, "--server", s8f,
         "--csv", csv8],
        capture_output=True, text=True)
    if out8.returncode != 0:
        print(out8.stderr)
        fails.append("phase6 theta-filter run")
    else:
        o8 = out8.stdout
        print(o8)
        check("theta filter kept 2 RPCs", "joined RPCs: 2" in o8)
        check("theta filter rejected 1", "theta_rejected=1" in o8)
        with open(csv8) as f:
            l8 = f.read().strip().splitlines()
        cids8 = {ln.split(",")[0] for ln in l8[1:]}
        check("cid601 dropped from csv", cids8 == {"600", "602"})
        # explicit opt-out keeps all three
        out8b = subprocess.run(
            [sys.executable, JOIN, "--client", c8f, "--server", s8f,
             "--no-theta-filter"],
            capture_output=True, text=True)
        check("--no-theta-filter keeps 3", "joined RPCs: 3" in out8b.stdout)

    print("\n%s" % ("ALL PASS" if not fails else "FAILURES: %s" % fails))
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())

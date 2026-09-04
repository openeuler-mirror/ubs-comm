#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Synthetic end-to-end test for join_rpc_trace.py phase-3 bridge."""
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
    "2\t999\t5000\t9\t100\t100",        # cid999 only on client -> only_client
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
    check("top1 is cid101 (link 350us)", "101" in o.split("Top 2 slowest")[1].splitlines()[1])
    with open(csv) as f:
        lines = f.read().strip().splitlines()
    hdr = lines[0].split(",")
    check("csv header", hdr == ["cid", "e2e_us", "server_prc_us", "link_us",
                                "req_nseg", "req_span_us", "req_tail_us",
                                "rsp_nseg", "rsp_span_us", "rsp_tail_us",
                                "wire_resid_us"])
    r100 = {k: v for k, v in zip(hdr, lines[1].split(","))}
    r101 = {k: v for k, v in zip(hdr, lines[2].split(","))}
    check("cid100 link=300", r100["link_us"] == "300.00")
    check("cid100 req_nseg=2", r100["req_nseg"] == "2")
    check("cid100 req_span=50us", r100["req_span_us"] == "50.00")
    check("cid100 req_tail=50us", r100["req_tail_us"] == "50.00")
    check("cid100 rsp_tail=50us", r100["rsp_tail_us"] == "50.00")
    check("cid100 wire_resid=200us", r100["wire_resid_us"] == "200.00")
    check("cid101 link=350", r101["link_us"] == "350.00")
    check("cid101 req_nseg=1", r101["req_nseg"] == "1")
    check("cid101 req_span=0", r101["req_span_us"] == "0.00")
    check("cid101 req_tail=100us", r101["req_tail_us"] == "100.00")
    check("cid101 rsp_tail=20us", r101["rsp_tail_us"] == "20.00")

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

    print("\n%s" % ("ALL PASS" if not fails else "FAILURES: %s" % fails))
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())

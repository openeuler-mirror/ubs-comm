#!/usr/bin/env python3
"""
SplitTrace 调用路径可视化工具

用法:
  python3 splittrace_visualizer.py <dir>
  python3 splittrace_visualizer.py <server.log> <client1.log> [client2.log] ...
  python3 splittrace_visualizer.py <dir> --trace-id 0x10000000002
  python3 splittrace_visualizer.py <dir> --sort-latency --top 10

功能:
  1. 解析多个日志文件，自动推断 server/client 角色
  2. cid trace 按 (cid, source, fd) 分组，同 cid+同 fd+不同 source 配对为一条 RPC
  3. seq_no trace 按 (source, trace_id) 隔离，不跨文件匹配
  4. 统计：最大/最小时延、平均值、P99/P999/P9999
  5. 按时延排序，支持选择特定 trace
  6. 生成 HTML 图形文件
"""

import sys
import re
import argparse
import os
import math
import json
from collections import defaultdict


POINT_INFO = {
    # PATH_UB_TX: 发送请求/响应 (PackRpcRequest → DoUbsNativeWrite → ubs_post)
    'BRPC_TX_SERIALIZE':    ('PackRpcRequest', 0),
    'BRPC_TX_SOCKET_WRITE': ('DoUbsNativeWrite', 1),
    'TX_POST_ENTRY':        ('ubs_post', 2),
    'TX_POST_ROUTE':        ('TrySenderPost', 3),
    'TX_POST_UMQ_POST':     ('TrySenderPost', 3),
    'TX_POST_EXIT':         ('ubs_post', 2),
    # PATH_UB_TX_ASYNC: TX CQE 异步回收 (epoll 线程)
    'TX_ASYNC_UMQ_POLL_BEGIN': ('TxCqePoller::PollUmqTx', 0),
    'TX_ASYNC_UMQ_POLL':       ('TxCqePoller::PollUmqTx', 0),
    'TX_ASYNC_PROCESS_CQE':    ('TxCqePoller::ProcessTxCqe', 1),
    'TX_ASYNC_BUF_FREE':       ('TxCqePoller::ProcessTxCqe', 1),
    # PATH_UB_RX: 接收请求/响应 (ProcessOneEvent → OnUbNativeMessages → ubs_poll)
    'RX_EPOLL_RUN_PROCESS_EVENT': ('ProcessOneEvent', 0),
    'RX_EPOLL_RUN_QUANTUM':  ('RxPollQuantum', 1),
    'BRPC_RX_EPOLL':         ('OnInputEvent', 2),
    'BRPC_RX_MSG_ENTRY':     ('OnUbNativeMessages', 3),
    'RX_POLL_ENTRY':         ('ubs_poll', 4),
    'RX_POLL_GET_AND_POP':   ('ubs_poll::GetAndPopQbuf', 5),
    'RX_POLL_DELIVER_SEG':   ('ubs_poll::AdoptQbufAsPollBlock', 5),
    'BRPC_RX_ADOPT':         ('DoUbsNativeRead', 4),
    'BRPC_RX_DISPATCH':      ('ProcessNewMessage', 4),
    # PATH_BRPC_PROC: 业务处理 (独立 bthread)
    'BRPC_PROC_SND_REQ':     ('PackRpcRequest', 0),
    'BRPC_PROC_RCV_REQ':     ('ProcessRpcRequest', 0),
    'BRPC_PROC_SND_RESP':    ('SendRpcResponse', 0),
    'BRPC_PROC_RCV_RESP':    ('ProcessRpcResponse', 0),
}
POINT_COLOR = '#ffffff'
MISSING_COLOR = '#666666'

# Call tree template: defines the full RPC call hierarchy in fixed order.
# Each phase: (phase_name, role, phase_label, [(point_name, func_name, indent), ...])
# role 'a' = originating node (client), 'b' = responding node (server)
# The actual source name for each role is determined at runtime.
CALL_TREE_TEMPLATE = [
    # Client 发送请求
    ('a_tx', 'a', '发送请求', [
        ('BRPC_PROC_SND_REQ',    'PackRpcRequest', 0),
        ('BRPC_TX_SERIALIZE',    'PackRpcRequest', 0),
        ('BRPC_TX_SOCKET_WRITE', 'DoUbsNativeWrite', 1),
        ('TX_POST_ENTRY',        'ubs_post', 2),
        ('TX_POST_ROUTE',        'TrySenderPost', 3),
        ('TX_POST_UMQ_POST',     'TrySenderPost', 3),
        ('TX_POST_EXIT',         'ubs_post', 2),
    ]),
    # Server 接收请求
    ('b_rx', 'b', '接收请求', [
        ('RX_EPOLL_RUN_PROCESS_EVENT', 'ProcessOneEvent', 0),
        ('RX_EPOLL_RUN_QUANTUM',  'RxPollQuantum', 1),
        ('BRPC_RX_EPOLL',         'OnInputEvent', 2),
        ('BRPC_RX_MSG_ENTRY',     'OnUbNativeMessages', 3),
        ('RX_POLL_ENTRY',         'ubs_poll', 4),
        ('RX_POLL_GET_AND_POP',   'ubs_poll::GetAndPopQbuf', 5),
        ('RX_POLL_DELIVER_SEG',   'ubs_poll::AdoptQbufAsPollBlock', 5),
        ('BRPC_RX_ADOPT',         'DoUbsNativeRead', 4),
        ('BRPC_RX_DISPATCH',      'ProcessNewMessage', 4),
    ]),
    # Server 处理请求
    ('b_rx_proc', 'b', '处理请求', [
        ('BRPC_PROC_RCV_REQ', 'ProcessRpcRequest', 0),
    ]),
    # Server 发送响应
    ('b_tx', 'b', '发送响应', [
        ('BRPC_PROC_SND_RESP',   'SendRpcResponse', 0),
        ('BRPC_TX_SERIALIZE',    'PackRpcRequest', 0),
        ('BRPC_TX_SOCKET_WRITE', 'DoUbsNativeWrite', 1),
        ('TX_POST_ENTRY',        'ubs_post', 2),
        ('TX_POST_ROUTE',        'TrySenderPost', 3),
        ('TX_POST_UMQ_POST',     'TrySenderPost', 3),
        ('TX_POST_EXIT',         'ubs_post', 2),
    ]),
    # Client 接收响应
    ('a_rx', 'a', '接收响应', [
        ('RX_EPOLL_RUN_PROCESS_EVENT', 'ProcessOneEvent', 0),
        ('RX_EPOLL_RUN_QUANTUM',  'RxPollQuantum', 1),
        ('BRPC_RX_EPOLL',         'OnInputEvent', 2),
        ('BRPC_RX_MSG_ENTRY',     'OnUbNativeMessages', 3),
        ('RX_POLL_ENTRY',         'ubs_poll', 4),
        ('RX_POLL_GET_AND_POP',   'ubs_poll::GetAndPopQbuf', 5),
        ('RX_POLL_DELIVER_SEG',   'ubs_poll::AdoptQbufAsPollBlock', 5),
        ('BRPC_RX_ADOPT',         'DoUbsNativeRead', 4),
        ('BRPC_RX_DISPATCH',      'ProcessNewMessage', 4),
    ]),
    # Client 处理响应
    ('a_rx_proc', 'a', '处理响应', [
        ('BRPC_PROC_RCV_RESP', 'ProcessRpcResponse', 0),
    ]),
]

# Flatten template into a set of all known point names
TEMPLATE_POINT_NAMES = set()
for _, _, _, pts in CALL_TREE_TEMPLATE:
    for pname, _, _ in pts:
        TEMPLATE_POINT_NAMES.add(pname)

FUNC_PALETTE = [
    '#e6194B',  # 红
    '#3cb44b',  # 绿
    '#ffe119',  # 黄
    '#4363d8',  # 蓝
    '#f58231',  # 橙
    '#911eb4',  # 紫
    '#42d4f4',  # 青
    '#f032e6',  # 品红
    '#bfef45',  # 亮绿
    '#fabed4',  # 粉
]

FUNC_COLOR_MAP = {}

def assign_func_colors(traces):
    """Assign colors to functions by first appearance order across all traces."""
    FUNC_COLOR_MAP.clear()
    order = []
    for key, pts in traces.items():
        if len(pts) < 2:
            continue
        sorted_pts = sorted(pts, key=lambda x: x['ts'])
        for p in sorted_pts:
            func = POINT_INFO.get(p['point'], ('unknown', 0))[0]
            if func not in FUNC_COLOR_MAP:
                FUNC_COLOR_MAP[func] = FUNC_PALETTE[len(order) % len(FUNC_PALETTE)]
                order.append(func)

def get_func_color(func_name):
    return FUNC_COLOR_MAP.get(func_name, '#888888')


def infer_source(filename):
    base = os.path.basename(filename)
    return os.path.splitext(base)[0]


def extract_short_names(filenames):
    """Extract distinctive short names from a list of filenames.

    Strips common prefix/suffix segments (split by - and _) to find the
    distinctive part of each filename.

    E.g. ['auto-master-brpc63_server.log', 'auto-master-brpc91_server.log']
      -> {'auto-master-brpc63_server.log': 'brpc63',
          'auto-master-brpc91_server.log': 'brpc91'}
    """
    bases = [os.path.splitext(os.path.basename(f))[0] for f in filenames]
    if len(bases) == 1:
        return {filenames[0]: bases[0]}

    segs_list = [re.split(r'[-_]', b) for b in bases]

    # Find common prefix length (in segments)
    n = min(len(s) for s in segs_list)
    prefix_len = 0
    for i in range(n):
        if all(segs_list[0][i] == s[i] for s in segs_list):
            prefix_len = i + 1
        else:
            break

    # Find common suffix length (in segments)
    suffix_len = 0
    for i in range(1, n - prefix_len + 1):
        if all(segs_list[0][-i] == s[-i] for s in segs_list):
            suffix_len = i
        else:
            break

    result = {}
    for fname, segs in zip(filenames, segs_list):
        if suffix_len > 0:
            distinctive = segs[prefix_len:-suffix_len]
        else:
            distinctive = segs[prefix_len:]
        short = '_'.join(distinctive) if distinctive else os.path.splitext(os.path.basename(fname))[0]
        result[fname] = short
    return result


def is_correlation_id(tid_hex):
    try:
        return (int(tid_hex, 16) >> 32) != 0
    except ValueError:
        return False


def parse_log(filename, source):
    """Parse log, return {raw_key: [{path, point, ts, fd, source}]}
    raw_key for cid: ('cid', cid, source, fd)
    raw_key for seq: (source, tid)
    """
    traces = defaultdict(list)
    header_re = re.compile(r'===(\w+) fd=(\d+) trace_id=0x([0-9a-fA-F]+)(?:\s+local=([^\s]+))?(?:\s+remote=([^\s]+))?')
    point_re = re.compile(r'(\w+),ts=(\d+)(?:,count=(\d+))?(?:,time=([^\s]+))?')
    cur_tid = None
    cur_path = None
    cur_fd = None
    cur_local = None
    cur_remote = None

    with open(filename, 'r', errors='replace') as f:
        for line in f:
            clean = re.sub(r'^[IWEF]\d+\s+[\d:]+\s+\d+\]\s*', '', line.strip())
            m = header_re.search(clean)
            if m:
                cur_path = m.group(1)
                cur_fd = int(m.group(2))
                cur_tid = m.group(3)
                cur_local = m.group(4) or ''
                cur_remote = m.group(5) or ''
                continue
            m = point_re.search(clean)
            if m and cur_tid:
                if is_correlation_id(cur_tid):
                    key = ('cid', cur_tid, source, cur_fd)
                else:
                    # Include path in key: seq_no is per-direction and can be
                    # reused across different paths (e.g. TX_POST_ASYNC on the
                    # epoll thread vs BRPC_TX on a bthread). Without path in
                    # the key, unrelated traces get merged.
                    key = (source, cur_tid, cur_path)
                traces[key].append({
                    'path': cur_path,
                    'point': m.group(1),
                    'ts': int(m.group(2)),
                    'count': int(m.group(3)) if m.group(3) else 1,
                    'time': m.group(4) or '',
                    'fd': cur_fd,
                    'source': source,
                    'local': cur_local,
                    'remote': cur_remote,
                })
    return traces


def estimate_and_align_clocks(raw_traces):
    """Estimate clock offset between sources using paired traces and align.

    Different nodes have unrelated TSC epochs (cpuwide_time_ns), so cross-node
    paired traces show a huge constant offset. For each trace_id appearing in two
    sources, offset = min_ts(srcA) - min_ts(srcB); the median over all trace_ids is
    the node clock offset. All points of the later-epoch source are shifted so
    both sources share one epoch.

    Mutates raw_traces in place. Returns the applied offset in ns (or 0).
    """
    tid_min = defaultdict(dict)  # tid -> {source: min_ts}
    for key, pts in raw_traces.items():
        if not pts:
            continue
        if key[0] == 'cid':
            _, tid, source, fd = key
        else:
            source, tid, path = key
        m = min(p['ts'] for p in pts)
        prev = tid_min[tid].get(source)
        if prev is None or m < prev:
            tid_min[tid][source] = m

    pair_offsets = defaultdict(list)  # (srcA, srcB) -> [offsets]
    for tid, src_ts in tid_min.items():
        if len(src_ts) < 2:
            continue
        sources = sorted(src_ts.keys())
        for i in range(len(sources)):
            for j in range(i + 1, len(sources)):
                a, b = sources[i], sources[j]
                pair_offsets[(a, b)].append(src_ts[a] - src_ts[b])

    if not pair_offsets:
        return 0
    (a, b), offsets = max(pair_offsets.items(), key=lambda kv: len(kv[1]))
    offsets = sorted(offsets)
    offset = offsets[len(offsets) // 2]  # median: srcA epoch - srcB epoch
    # sanity: offsets must be consistent (constant TSC skew), else alignment is meaningless
    spread = offsets[-1] - offsets[0]
    if abs(offset) < spread * 2 and abs(offset) > 1_000_000:
        print(f"警告: 节点时钟偏差不稳定 (median={offset/1e9:.3f}s, spread={spread/1e9:.3f}s), 跳过对齐")
        return 0
    if abs(offset) < 1_000:  # < 1us: nothing to fix
        return 0
    for key, pts in raw_traces.items():
        if key[0] == 'cid':
            src = key[2]
        else:
            src = key[0]
        if src == b:
            for p in pts:
                p['ts'] += offset
    print(f"时钟对齐: {b} 落后 {a} {offset/1e9:.3f}s, 已将 {b} 时间戳平移对齐")
    return offset


def pair_rpc_traces(raw_traces):
    """Pair traces into RPC flows using (src_addr, dst_addr, CID) 3D matching.

    Simple approach:
    1. Group cid points by (local, remote, cid) — each direction is a separate group
    2. Pair (A→B, cid) with (B→A, cid) by reversing addresses, merge all points
    3. seq_no traces: standalone, no cross-node pairing
    4. build_call_path_json fills the template and computes deltas

    No fd grouping, no time-gap clustering, no cid-reuse filtering.
    The raw data is already correctly tagged with (local, remote, cid) by
    the tracing code. Just match and fill.
    """
    # Step 1: Group cid points by (local, remote, cid)
    cid_groups = defaultdict(list)
    seq_groups = defaultdict(list)

    for key, pts in raw_traces.items():
        for p in pts:
            local = p.get('local', '')
            remote = p.get('remote', '')
            if key[0] == 'cid':
                _, tid, source, fd = key
                cid_groups[(local, remote, tid)].append(p)
            else:
                source, tid, path = key
                seq_groups[(local, remote, source, tid, path)].append(p)

    # Step 2: Pair (A→B, cid) with (B→A, cid), merge all points
    rpc_traces = {}
    rpc_seq = 0
    paired_keys = set()

    for (local, remote, tid), pts in cid_groups.items():
        if (local, remote, tid) in paired_keys:
            continue
        paired_keys.add((local, remote, tid))

        reverse_key = (remote, local, tid)
        if reverse_key in cid_groups and reverse_key not in paired_keys:
            paired_keys.add(reverse_key)
            all_pts = list(pts) + list(cid_groups[reverse_key])
        else:
            all_pts = list(pts)

        rpc_traces[('rpc', tid, rpc_seq)] = all_pts
        rpc_seq += 1

    # Step 3: seq_no traces — standalone
    for (local, remote, source, tid, path), pts in seq_groups.items():
        all_pts_sorted = sorted(pts, key=lambda x: x['ts'])
        if path in ('TX_POST_ASYNC', 'PATH_TX_POST_ASYNC') and len(all_pts_sorted) > 4:
            clusters = [[all_pts_sorted[0]]]
            for p_prev, p_cur in zip(all_pts_sorted, all_pts_sorted[1:]):
                if p_cur['ts'] - p_prev['ts'] > 1_000_000:
                    clusters.append([p_cur])
                else:
                    clusters[-1].append(p_cur)
            for cluster in clusters:
                rpc_traces[('rpc', tid, rpc_seq)] = cluster
                rpc_seq += 1
        else:
            rpc_traces[('rpc', tid, rpc_seq)] = all_pts_sorted
            rpc_seq += 1

    return rpc_traces


def compute_network_latency(call_path):
    """Compute cross-node network latency using four-point subtraction:
    [(client RX_EPOLL_RUN_PROCESS_EVENT - client TX_POST_EXIT) -
     (server TX_POST_EXIT - server RX_EPOLL_RUN_PROCESS_EVENT)] / 2

    Returns network latency in ns, or None if any of the 4 points is missing.
    """
    # Find the 4 required points by name + role
    client_tx_post_exit = None
    client_rx_process_event = None
    server_rx_process_event = None
    server_tx_post_exit = None

    # Determine node_a (client) and node_b (server) from PROC points
    node_a = ''
    node_b = ''
    for p in call_path:
        if p.get('missing'):
            continue
        pt = p.get('point', '')
        src = p.get('source', '')
        if pt == 'BRPC_PROC_SND_REQ' or pt == 'BRPC_PROC_RCV_RESP':
            if not node_a:
                node_a = src
        elif pt == 'BRPC_PROC_RCV_REQ' or pt == 'BRPC_PROC_SND_RESP':
            if not node_b:
                node_b = src

    for p in call_path:
        if p.get('missing') or not p.get('ts'):
            continue
        pt = p.get('point', '')
        src = p.get('source', '')
        ts = int(p['ts'])
        if pt == 'TX_POST_EXIT' and src == node_a:
            client_tx_post_exit = ts
        elif pt == 'RX_EPOLL_RUN_PROCESS_EVENT' and src == node_a:
            client_rx_process_event = ts
        elif pt == 'RX_EPOLL_RUN_PROCESS_EVENT' and src == node_b:
            server_rx_process_event = ts
        elif pt == 'TX_POST_EXIT' and src == node_b:
            server_tx_post_exit = ts

    if None in (client_tx_post_exit, client_rx_process_event,
                server_rx_process_event, server_tx_post_exit):
        return None

    client_span = client_rx_process_event - client_tx_post_exit
    server_span = server_tx_post_exit - server_rx_process_event
    network_ns = (client_span - server_span) / 2
    return network_ns


def compute_latency(traces):
    latencies = []
    for key, pts in traces.items():
        if len(pts) < 2:
            continue
        call_path = build_call_path_json(pts)
        if not call_path:
            continue
        # Latency = first→last non-missing ts on node_a (originating node)
        orig_source = call_path[0].get('source', '') if not call_path[0].get('missing') else ''
        if not orig_source:
            # Find first non-missing point
            for p in call_path:
                if not p.get('missing') and p.get('ts'):
                    orig_source = p.get('source', '')
                    break
        same_node_pts = [p for p in call_path if not p.get('missing') and p.get('ts') and p.get('source', '') == orig_source]
        if len(same_node_pts) < 2:
            continue
        latency_ns = int(same_node_pts[-1]['ts']) - int(same_node_pts[0]['ts'])
        network_ns = compute_network_latency(call_path)
        sources = sorted(set(p.get('source', '') for p in pts))
        latencies.append((key, latency_ns, len(pts), '+'.join(sources), network_ns))
    return latencies


def percentile(sorted_vals, p):
    if not sorted_vals:
        return 0
    idx = int(math.ceil(len(sorted_vals) * p / 100.0)) - 1
    idx = max(0, min(idx, len(sorted_vals) - 1))
    return sorted_vals[idx]


def build_call_path_json(points):
    """Build call path from fixed template, filling in actual timestamps.

    The template defines the full call hierarchy. Log points are matched to
    template slots by (source, point_name). Points not found in the log are
    marked as missing (shown in gray). Extra log points not in the template
    are appended at the end.
    """
    if not points:
        return []

    # Determine node_a (originating node / client) and node_b (server)
    # using multiple signals from the trace data — never assume from
    # file names or order. Signals:
    #   BRPC_PROC_SND_REQ  → node_a (client sends request)
    #   BRPC_PROC_RCV_RESP → node_a (client receives response)
    #   BRPC_PROC_RCV_REQ  → node_b (server receives request)
    #   BRPC_PROC_SND_RESP → node_b (server sends response)
    # Use any available signal; if multiple exist, they must agree.
    all_sources = set(p.get('source', '') for p in points)
    node_a = ''
    node_b = ''

    for p in points:
        pt = p.get('point', '')
        src = p.get('source', '')
        if pt == 'BRPC_PROC_SND_REQ' or pt == 'BRPC_PROC_RCV_RESP':
            if node_a and node_a != src:
                pass  # conflict — keep first
            elif not node_a:
                node_a = src
        elif pt == 'BRPC_PROC_RCV_REQ' or pt == 'BRPC_PROC_SND_RESP':
            if node_b and node_b != src:
                pass  # conflict — keep first
            elif not node_b:
                node_b = src

    # If only one of node_a/node_b was determined, the other is the remaining source
    if node_a and not node_b:
        for s in sorted(all_sources):
            if s != node_a:
                node_b = s
                break
    elif node_b and not node_a:
        for s in sorted(all_sources):
            if s != node_b:
                node_a = s
                break
    elif not node_a and not node_b:
        # No PROC signals — fall back to address matching with BRPC_TX_SERIALIZE
        tx_entry_pts = [p for p in points if p['point'] == 'BRPC_TX_SERIALIZE']
        if tx_entry_pts:
            all_locals = set(p.get('local', '') for p in points if p.get('local'))
            for p in tx_entry_pts:
                src = p.get('source', '')
                remote = p.get('remote', '')
                if remote in all_locals:
                    node_a = src
                    break
            if not node_a:
                node_a = tx_entry_pts[0].get('source', '')
            for s in sorted(all_sources):
                if s != node_a:
                    node_b = s
                    break
        else:
            # Last resort: first source by sorted order
            sorted_sources = sorted(all_sources)
            if sorted_sources:
                node_a = sorted_sources[0]
                if len(sorted_sources) > 1:
                    node_b = sorted_sources[1]

    from collections import deque
    lookup = defaultdict(deque)
    for p in points:
        lookup[(p.get('source', ''), p['point'])].append(p)
    for key in lookup:
        lookup[key] = deque(sorted(lookup[key], key=lambda x: x['ts']))

    consumed = set()
    result = []
    last_ts = None
    last_source = None

    for phase_name, role, phase_label, template_pts in CALL_TREE_TEMPLATE:
        source = node_a if role == 'a' else node_b
        for pname, func, indent in template_pts:
            key = (source, pname)
            if key in lookup and lookup[key]:
                p = lookup[key].popleft()
                consumed.add(id(p))
                ts = p['ts']
                if last_ts is not None and last_source == source:
                    delta = ts - last_ts
                else:
                    delta = None
                last_ts = ts
                last_source = source
                result.append({
                    'point': pname,
                    'ts': str(ts),
                    'count': p.get('count', 1),
                    'time': p.get('time', ''),
                    'delta_ns': delta if delta is not None else 0,
                    'delta_us': round(delta / 1000.0, 1) if delta is not None else None,
                    'missing': False,
                    'fd': p['fd'],
                    'func': func,
                    'indent': indent,
                    'point_color': POINT_COLOR,
                    'func_color': get_func_color(func),
                    'source': source,
                    'local': p.get('local', ''),
                    'remote': p.get('remote', ''),
                    'phase': phase_name,
                    'phase_label': phase_label,
                    'role': role,
                })
            else:
                result.append({
                    'point': pname,
                    'ts': None,
                    'count': 0,
                    'time': '',
                    'delta_ns': 0,
                    'delta_us': None,
                    'missing': True,
                    'fd': 0,
                    'func': func,
                    'indent': indent,
                    'point_color': MISSING_COLOR,
                    'func_color': '#666666',
                    'source': source,
                    'local': '',
                    'remote': '',
                    'phase': phase_name,
                    'phase_label': phase_label,
                    'role': role,
                })

    extra = [p for p in points if id(p) not in consumed]
    extra.sort(key=lambda x: x['ts'])
    for p in extra:
        func, indent = POINT_INFO.get(p['point'], ('unknown', 0))
        if last_ts is not None and last_source == p.get('source', ''):
            delta = p['ts'] - last_ts
        else:
            delta = None
        last_ts = p['ts']
        last_source = p.get('source', '')
        result.append({
            'point': p['point'],
            'ts': str(p['ts']),
            'count': p.get('count', 1),
            'time': p.get('time', ''),
            'delta_ns': delta if delta is not None else 0,
            'delta_us': round(delta / 1000.0, 1) if delta is not None else None,
            'missing': False,
            'fd': p['fd'],
            'func': func,
            'indent': indent,
            'point_color': POINT_COLOR,
            'func_color': get_func_color(func),
            'source': p.get('source', ''),
            'local': p.get('local', ''),
            'remote': p.get('remote', ''),
            'phase': 'extra',
            'phase_label': '额外',
            'role': 'a' if p.get('source', '') == node_a else 'b',
        })

    # Post-process: compute one-way network latency using four-point
    # subtraction and attach to cross-node boundary points.
    #
    # Formula: [(client_rx_proc - client_tx_exit) - (server_tx_exit - server_rx_proc)] / 2
    #   = one-way network latency (request + response average)
    #
    # Attach to:
    #   server RX_EPOLL_RUN_PROCESS_EVENT: delta = one-way (client TX_POST_EXIT → server RX_EPOLL_RUN_PROCESS_EVENT)
    #   client RX_EPOLL_RUN_PROCESS_EVENT: delta = one-way (server TX_POST_EXIT → client RX_EPOLL_RUN_PROCESS_EVENT)
    client_tx_exit_ts = None
    client_rx_proc_ts = None
    server_rx_proc_ts = None
    server_tx_exit_ts = None
    for p in result:
        if p.get('missing') or not p.get('ts'):
            continue
        pt = p.get('point', '')
        src = p.get('source', '')
        ts = int(p['ts'])
        if pt == 'TX_POST_EXIT' and src == node_a:
            client_tx_exit_ts = ts
        elif pt == 'RX_EPOLL_RUN_PROCESS_EVENT' and src == node_a:
            client_rx_proc_ts = ts
        elif pt == 'RX_EPOLL_RUN_PROCESS_EVENT' and src == node_b:
            server_rx_proc_ts = ts
        elif pt == 'TX_POST_EXIT' and src == node_b:
            server_tx_exit_ts = ts

    if None not in (client_tx_exit_ts, client_rx_proc_ts, server_rx_proc_ts, server_tx_exit_ts):
        client_span = client_rx_proc_ts - client_tx_exit_ts
        server_span = server_tx_exit_ts - server_rx_proc_ts
        network_ns = (client_span - server_span) / 2
        network_us = round(network_ns / 1000.0, 1)
        for p in result:
            # Server RX: request direction (client TX_POST_EXIT → server RX_EPOLL_RUN_PROCESS_EVENT)
            if p.get('point') == 'RX_EPOLL_RUN_PROCESS_EVENT' and p.get('source') == node_b and not p.get('missing'):
                p['delta_us'] = network_us
                p['delta_ns'] = int(network_ns)
                p['network_delta'] = True
            # Client RX: response direction (server TX_POST_EXIT → client RX_EPOLL_RUN_PROCESS_EVENT)
            if p.get('point') == 'RX_EPOLL_RUN_PROCESS_EVENT' and p.get('source') == node_a and not p.get('missing'):
                p['delta_us'] = network_us
                p['delta_ns'] = int(network_ns)
                p['network_delta'] = True

    return result


def key_to_str(key):
    if key[0] == 'rpc':
        if len(key) > 2:
            return f"rpc:0x{key[1]}#{key[2]}"
        return f"rpc:0x{key[1]}"
    return f"{key[0]}:0x{key[1]}"


def key_tid(key):
    return key[1] if len(key) > 1 else ''


def generate_html(traces, latencies, initial_keys, output_file, max_embed=500, used_filenames=None):
    """Generate per-source HTML files with lazy-loaded trace details.

    - Traces are grouped by source (e.g. 'brpc63', 'brpc91').
    - Each source gets its own HTML file with all trace details embedded
      in <script type="application/json"> for lazy parsing.
    - used_filenames: set of already-used paths; collisions get _2, _3, ... suffix.
    - Returns a list of (source, html_file, stats) tuples.
    - Does NOT write index.html — caller is responsible.
    """
    output_dir = os.path.dirname(output_file) or '.'
    if used_filenames is None:
        used_filenames = set()

    # ---- Build lat_list (lightweight, all traces) ----
    lat_list = []
    for key, pts in traces.items():
        if len(pts) < 2:
            continue
        call_path = build_call_path_json(pts)
        if not call_path:
            continue
        orig_source = call_path[0].get('source', '') if not call_path[0].get('missing') else ''
        if not orig_source:
            for p in call_path:
                if not p.get('missing') and p.get('ts'):
                    orig_source = p.get('source', '')
                    break
        same_node_pts = [p for p in call_path if not p.get('missing') and p.get('ts') and p.get('source', '') == orig_source]
        if len(same_node_pts) < 2:
            continue
        total_ns = int(same_node_pts[-1]['ts']) - int(same_node_pts[0]['ts'])
        network_ns = compute_network_latency(call_path)
        sources = sorted(set(p.get('source', '') for p in pts))
        is_cross_node = len(sources) >= 2
        lat_list.append({
            'key': key_to_str(key),
            'tid': key_tid(key),
            'source': '+'.join(sources),
            'latency_us': round(total_ns / 1000.0, 1),
            'network_us': round(network_ns / 1000.0, 1) if network_ns is not None else None,
            'npoints': len(pts),
            'cross_node': is_cross_node,
        })
    lat_list.sort(key=lambda x: x['latency_us'], reverse=True)

    # Split into cross-node and single-node, keep top 500 each
    MAX_DISPLAY = 500
    cross_list = [item for item in lat_list if item['cross_node']][:MAX_DISPLAY]
    single_list = [item for item in lat_list if not item['cross_node']][:MAX_DISPLAY]
    # Combine for grouping: cross-node traces go to cross groups, single to single
    all_display = cross_list + single_list
    top_keys = set(item['key'] for item in all_display)

    assign_func_colors(traces)

    # ---- Group traces by source ----
    # Cross-node traces: group by 'source' (e.g. 'client+server')
    # Single-node traces: group by 'source' (e.g. 'client' or 'server')
    groups = defaultdict(lambda: {'lat_list': [], 'traces': {}, 'initial_keys': []})
    for item in all_display:
        groups[item['source']]['lat_list'].append(item)
    for key, pts in traces.items():
        ks = key_to_str(key)
        if ks not in top_keys:
            continue
        sources = sorted(set(p.get('source', '') for p in pts))
        src = '+'.join(sources)
        groups[src]['traces'][ks] = pts
    # initial_keys = top 20 from each group's lat_list
    for src, g in groups.items():
        g['initial_keys'] = [item['key'] for item in g['lat_list'][:20]]

    # ---- Generate per-source files ----
    generated_files = []
    for src, g in sorted(groups.items()):
        g['lat_list'].sort(key=lambda x: x['latency_us'], reverse=True)

        # Build JSON: all trace details for this group
        json_data = {}
        for ks, pts in g['traces'].items():
            call_path = build_call_path_json(pts)
            if not call_path:
                continue
            orig_source = call_path[0].get('source', '') if not call_path[0].get('missing') else ''
            if not orig_source:
                for p in call_path:
                    if not p.get('missing') and p.get('ts'):
                        orig_source = p.get('source', '')
                        break
            same_node_pts = [p for p in call_path if not p.get('missing') and p.get('ts') and p.get('source', '') == orig_source]
            if len(same_node_pts) < 2:
                continue
            total_ns = int(same_node_pts[-1]['ts']) - int(same_node_pts[0]['ts'])
            first_non_missing = next((p for p in call_path if not p.get('missing')), call_path[0])
            network_ns = compute_network_latency(call_path)
            json_data[ks] = {
                'source': src,
                'tid': None,
                'latency_us': round(total_ns / 1000.0, 1),
                'network_us': round(network_ns / 1000.0, 1) if network_ns is not None else None,
                'npoints': len(call_path),
                'fd': first_non_missing['fd'],
                'local': first_non_missing.get('local', ''),
                'remote': first_non_missing.get('remote', ''),
                'points': call_path,
            }
        tid_map = {item['key']: item['tid'] for item in g['lat_list']}
        for ks in json_data:
            json_data[ks]['tid'] = tid_map.get(ks, '')

        # Stats
        lat_vals = sorted([d['latency_us'] * 1000 for d in json_data.values()])
        stats = {}
        if lat_vals:
            stats = {
                'count': len(lat_vals),
                'min_us': round(lat_vals[0] / 1000.0, 1),
                'max_us': round(lat_vals[-1] / 1000.0, 1),
                'avg_us': round(sum(lat_vals) / len(lat_vals) / 1000.0, 1),
                'p99_us': round(percentile(lat_vals, 99) / 1000.0, 1),
                'p999_us': round(percentile(lat_vals, 99.9) / 1000.0, 1),
                'p9999_us': round(percentile(lat_vals, 99.99) / 1000.0, 1),
            }

        fname_base = f"{src.replace('+', '_')}_splittrace.html"
        html_file = os.path.join(output_dir, fname_base)
        if html_file in used_filenames:
            for seq in range(2, 100):
                candidate = os.path.join(output_dir, f"{src.replace('+', '_')}_{seq}_splittrace.html")
                if candidate not in used_filenames:
                    html_file = candidate
                    break
        used_filenames.add(html_file)
        generated_files.append((src, html_file, stats))

        _write_group_html(src, g, json_data, stats, html_file)

    print(f"\n生成文件:")
    for src, hf, st in generated_files:
        sz = os.path.getsize(hf) / 1024
        print(f"  {src}: {hf} ({st.get('count',0)} 条 trace, {sz:.0f}K)")

    return generated_files


def _write_group_html(src, g, json_data, stats, html_file):
    initial_keys_json = json.dumps(g['initial_keys'][:20])
    json_str = json.dumps(json_data, separators=(',', ':'))

    html = f"""<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>SplitTrace — {src}</title>
<style>
body {{ font-family: 'Cascadia Code', 'Consolas', monospace; margin: 20px; background: #1e1e1e; color: #d4d4d4; }}
h1 {{ color: #569cd6; }}
h2 {{ color: #4ec9b0; margin-top: 30px; border-bottom: 1px solid #333; padding-bottom: 5px; }}
.trace-card {{ background: #252526; border: 1px solid #3c3c3c; border-radius: 5px; padding: 15px; margin: 10px 0; }}
.point-row {{ display: flex; align-items: center; padding: 3px 0; font-size: 13px; }}
.point-name {{ min-width: 280px; }}
.point-ts {{ min-width: 340px; color: #9cdcfe; font-family: monospace; }}
.point-delta {{ min-width: 100px; text-align: right; }}
.point-bar {{ flex: 1; height: 16px; background: #2d2d30; border-radius: 3px; margin-left: 10px; min-width: 100px; }}
.point-bar-fill {{ height: 100%; border-radius: 3px; }}
.delta-low {{ color: #6a9955; }} .delta-mid {{ color: #dcdcaa; }} .delta-high {{ color: #f44747; }}
.summary {{ margin: 10px 0; font-size: 13px; color: #9cdcfe; }}
.stats-panel {{ background: #252526; border: 1px solid #3c3c3c; border-radius: 5px; padding: 15px; margin: 15px 0; }}
.stats-grid {{ display: grid; grid-template-columns: repeat(auto-fill, minmax(150px, 1fr)); gap: 10px; }}
.stat-item {{ background: #2d2d30; padding: 10px; border-radius: 5px; }}
.stat-label {{ font-size: 11px; color: #888; }} .stat-value {{ font-size: 18px; color: #4ec9b0; font-weight: bold; }}
.trace-list-container {{ max-height: 600px; overflow-y: auto; margin: 10px 0; border: 1px solid #3c3c3c; border-radius: 5px; }}
.trace-list {{ width: 100%; border-collapse: collapse; font-size: 13px; }}
.trace-list th {{ background: #2d2d30; color: #569cd6; padding: 8px; text-align: left; border-bottom: 2px solid #3c3c3c; position: sticky; top: 0; }}
.trace-list td {{ padding: 6px 8px; border-bottom: 1px solid #333; }}
.trace-list tr {{ cursor: pointer; }} .trace-list tr:hover {{ background: #2d2d30; }}
.latency-low {{ color: #6a9955; }} .latency-mid {{ color: #dcdcaa; }} .latency-high {{ color: #f44747; }}
.search-box {{ margin: 15px 0; }}
.search-box input {{ background: #2d2d30; border: 1px solid #3c3c3c; color: #d4d4d4; padding: 8px 12px; font-size: 14px; border-radius: 5px; font-family: monospace; width: 200px; }}
.search-box button {{ background: #0e639c; border: none; color: #fff; padding: 8px 16px; font-size: 14px; border-radius: 5px; cursor: pointer; margin-left: 5px; }}
.back-link {{ margin-bottom: 15px; }}
.back-link a {{ color: #569cd6; text-decoration: none; }}
</style>
</head>
<body>
<div class="back-link"><a href="index.html">← 返回索引</a></div>
<h1>SplitTrace — {src}</h1>
<div id="stats-panel"></div>
<div class="search-box">
  <input type="text" id="trace-id-input" placeholder="输入 trace_id (如 0x10000000002)" />
  <button onclick="showTraceById()">查看</button>
</div>
<div class="trace-list-container">
  <table class="trace-list"><thead><tr><th>排名</th><th>trace_id</th><th>时延(us)</th><th>网络时延(us)</th><th>Point数</th></tr></thead>
  <tbody id="trace-list-body"></tbody></table>
  <div id="list-more" style="text-align:center;padding:10px;cursor:pointer;color:#569cd6;display:none"></div>
</div>
<div id="trace-details"></div>
<script type="application/json" id="trace-json">{json_str}</script>
<script>
const latList = {json.dumps(g['lat_list'])};
const stats = {json.dumps(stats)};
const initialKeys = {initial_keys_json};
let traceCache = null;

function getTraces() {{
  if (traceCache === null) {{
    traceCache = JSON.parse(document.getElementById('trace-json').textContent);
  }}
  return traceCache;
}}

function renderStats() {{
  if (!stats.count) return;
  document.getElementById('stats-panel').innerHTML = `<div class="stats-panel"><h2 style="margin-top:0">时延统计 ({src})</h2><div class="stats-grid"><div class="stat-item"><div class="stat-label">Trace数量</div><div class="stat-value">${{stats.count}}</div></div><div class="stat-item"><div class="stat-label">最小</div><div class="stat-value">${{stats.min_us}}us</div></div><div class="stat-item"><div class="stat-label">最大</div><div class="stat-value">${{stats.max_us}}us</div></div><div class="stat-item"><div class="stat-label">平均</div><div class="stat-value">${{stats.avg_us}}us</div></div><div class="stat-item"><div class="stat-label">P99</div><div class="stat-value">${{stats.p99_us}}us</div></div><div class="stat-item"><div class="stat-label">P999</div><div class="stat-value">${{stats.p999_us}}us</div></div><div class="stat-item"><div class="stat-label">P9999</div><div class="stat-value">${{stats.p9999_us}}us</div></div></div></div>`;
}}

function renderTraceList() {{
  const tbody = document.getElementById('trace-list-body');
  const moreDiv = document.getElementById('list-more');
  let rendered = 0;
  function renderPage() {{
    let html = ''; const end = Math.min(rendered + 500, latList.length);
    for (let i = rendered; i < end; i++) {{
      const item = latList[i];
      const cls = item.latency_us < 50 ? 'latency-low' : (item.latency_us < 500 ? 'latency-mid' : 'latency-high');
      const netText = item.network_us !== null && item.network_us !== undefined ? item.network_us : 'N/A';
      html += `<tr onclick="showTrace('${{item.key}}')"><td>${{i+1}}</td><td>0x${{item.tid}}</td><td class="${{cls}}">${{item.latency_us}}</td><td>${{netText}}</td><td>${{item.npoints}}</td></tr>`;
    }}
    tbody.insertAdjacentHTML('beforeend', html); rendered = end;
    moreDiv.style.display = rendered < latList.length ? 'block' : 'none';
    if (rendered < latList.length) moreDiv.textContent = `点击加载更多 (${{rendered}}/${{latList.length}})`;
  }}
  renderPage(); moreDiv.onclick = renderPage;
}}

function showTrace(key) {{
  const traces = getTraces();
  const data = traces[key];
  if (data) {{
    document.getElementById('trace-details').innerHTML = renderTraceDetail(data);
    document.getElementById('trace-details').scrollIntoView({{behavior:'smooth'}});
  }} else {{
    document.getElementById('trace-details').innerHTML = `<p style="color:#f44747">未找到 trace key=${{key}}</p>`;
  }}
}}

function showTraceById() {{
  const input = document.getElementById('trace-id-input').value.trim().toLowerCase();
  if (!input) return;
  let tid = input.startsWith('0x') ? input.slice(2) : input;
  const traces = getTraces();
  for (const key of Object.keys(traces)) {{
    if (traces[key].tid === tid) {{
      document.getElementById('trace-details').innerHTML = renderTraceDetail(traces[key]);
      document.getElementById('trace-details').scrollIntoView({{behavior:'smooth'}});
      return;
    }}
  }}
  document.getElementById('trace-details').innerHTML = `<p style="color:#f44747">未找到 trace_id=0x${{tid}}</p>`;
}}

function renderTraceDetail(data) {{
  const pts = data.points;
  let html = `<h2>trace_id=0x${{data.tid}}</h2>`;
  html += `<div class="summary">共 ${{data.npoints}} 个 point, 总耗时 ${{data.latency_us}} us, 网络时延 ${{data.network_us !== null ? data.network_us : 'N/A'}} us, fd=${{data.fd}}, source={src}, local=${{data.local || 'N/A'}}, remote=${{data.remote || 'N/A'}}</div>`;
  html += '<div class="trace-card">';
  let maxDelta = 1; for (const p of pts) {{ if (p.delta_ns > maxDelta) maxDelta = p.delta_ns; }}
  let curFunc = null;
  let curPhase = null;
  for (let pi = 0; pi < pts.length; pi++) {{
    const p = pts[pi];
    const node = p.source || '';
    const nodeLabel = (p.local || '').split(':')[0] || node;
    const phaseLabel = p.phase_label || '';
    // New box when phase changes
    if (p.phase !== curPhase) {{
      if (curPhase !== null) html += '</div>';
      curPhase = p.phase;
      const tag = (p.role === 'a') ? '📤' : '📥';
      html += `<div style="border:1px solid #555;border-radius:6px;margin:12px 0;padding:8px 12px 4px 12px;background:#1a1a1a;"><div style="font-size:12px;color:#888;margin-bottom:4px;">${{tag}} 📍 ${{nodeLabel}} — ${{phaseLabel}}</div>`;
      curFunc = null;
    }}
    const ip = p.indent * 20;
    const isMissing = p.missing;
    const dc = isMissing ? '' : (p.delta_ns < 1000 ? 'delta-low' : (p.delta_ns < 10000 ? 'delta-mid' : 'delta-high'));
    const bw = isMissing ? 0 : (p.delta_ns > 0 ? Math.min(100, (p.delta_ns / maxDelta) * 100) : 0);
    const tsText = isMissing ? '— 未出现 —' : `${{p.ts}} (count=${{p.count}})${{p.time ? ' time=' + p.time : ''}}`;
    const deltaText = isMissing ? 'N/A' : (p.delta_us === null ? 'N/A' : (p.network_delta ? `净→${{p.delta_us}}us` : `+${{p.delta_us}}us`));
    const pointColor = isMissing ? '#666666' : p.point_color;
    const funcColor = isMissing ? '#666666' : p.func_color;
    if (p.func !== curFunc) {{ curFunc = p.func; html += `<div style="margin:8px 0 2px ${{ip}}px;font-size:13px;color:${{funcColor}};border-bottom:1px solid #333;padding-bottom:2px;">↳ ${{p.func}}()</div>`; }}
    html += `<div class="point-row" style="margin-left:${{ip+14}}px;${{isMissing ? 'opacity:0.5;' : ''}}"><span class="point-name" style="color:${{pointColor}}">${{p.point}}</span><span class="point-ts" style="${{isMissing ? 'color:#666;' : ''}}">${{tsText}}</span><span class="point-delta ${{dc}}" style="${{isMissing ? 'color:#666;' : ''}}">${{deltaText}}</span><div class="point-bar"><div class="point-bar-fill" style="width:${{bw}}%;background:${{pointColor}}"></div></div></div>`;
  }}
  if (curPhase !== null) html += '</div>';  // close last phase box
  html += '</div>'; return html;
}}

renderStats(); renderTraceList();
// Pre-render initial traces (forces lazy parse on first load)
let ih = ''; const traces = getTraces();
for (const k of initialKeys) {{ if (traces[k]) ih += renderTraceDetail(traces[k]); }}
if (ih) document.getElementById('trace-details').innerHTML = ih;
</script>
</body></html>"""
    with open(html_file, 'w') as f:
        f.write(html)


def _write_index_html(generated_files, output_dir, base_name):
    """Generate index.html linking to all per-source HTML files."""
    rows = []
    for src, html_file, stats in generated_files:
        html_basename = os.path.basename(html_file)
        count = stats.get('count', 0)
        avg = stats.get('avg_us', 0)
        p99 = stats.get('p99_us', 0)
        rows.append(f"""<tr onclick="window.location.href='{html_basename}'" style="cursor:pointer">
  <td>{src}</td><td>{count}</td><td>{avg}</td><td>{p99}</td><td>{html_basename}</td>
</tr>""")

    html = f"""<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>SplitTrace 索引</title>
<style>
body {{ font-family: 'Cascadia Code', 'Consolas', monospace; margin: 20px; background: #1e1e1e; color: #d4d4d4; }}
h1 {{ color: #569cd6; }}
table {{ width: 100%; border-collapse: collapse; font-size: 14px; margin: 15px 0; }}
th {{ background: #2d2d30; color: #569cd6; padding: 10px; text-align: left; border-bottom: 2px solid #3c3c3c; }}
td {{ padding: 8px 10px; border-bottom: 1px solid #333; }}
tr:hover {{ background: #2d2d30; }}
</style>
</head>
<body>
<h1>SplitTrace 可视化索引</h1>
<p>点击来源行查看详细 trace 数据。</p>
<table>
<thead><tr><th>来源</th><th>Trace数量</th><th>平均时延(us)</th><th>P99(us)</th><th>文件</th></tr></thead>
<tbody>
{chr(10).join(rows)}
</tbody>
</table>
</body></html>"""
    with open(os.path.join(output_dir, 'index.html'), 'w') as f:
        f.write(html)


def collect_log_files(paths):
    """Expand paths into a list of log files. Directories are scanned for *.log files."""
    log_files = []
    for p in paths:
        if os.path.isdir(p):
            for name in sorted(os.listdir(p)):
                if name.endswith('.log'):
                    log_files.append(os.path.join(p, name))
        elif os.path.isfile(p):
            log_files.append(p)
        else:
            print(f"警告: 跳过不存在的路径: {p}")
    if not log_files:
        print("错误: 未找到任何日志文件")
        sys.exit(1)
    return log_files


def extract_endpoints(filename, max_scan=5000):
    """Scan first N trace headers to extract local/remote IP:port pairs.

    Returns a set of (local_ip, remote_ip) tuples (IP only, no port).
    """
    endpoints = set()
    header_re = re.compile(r'===\w+ fd=\d+ trace_id=0x[0-9a-fA-F]+\s+local=([^\s]+)\s+remote=([^\s]+)')
    with open(filename) as f:
        scanned = 0
        for line in f:
            if scanned >= max_scan:
                break
            m = header_re.search(line)
            if m:
                local_ip = (m.group(1) or '').rsplit(':', 1)[0]
                remote_ip = (m.group(2) or '').rsplit(':', 1)[0]
                if local_ip and remote_ip:
                    endpoints.add((local_ip, remote_ip))
                scanned += 1
    return endpoints


def group_log_pairs(log_files):
    """Group log files by matching local/remote addresses.

    Two files are connected if file A's local IP appears in file B's remote
    IPs (or vice versa). Connected components via BFS naturally support 1:N
    relationships — e.g. one server file paired with multiple client files
    all end up in the same group. Unmatched files form singleton groups.

    Returns a list of groups, where each group is a list of file paths.
    """
    file_local_ips = {}
    file_remote_ips = {}
    for f in log_files:
        eps = extract_endpoints(f)
        file_local_ips[f] = set(local for local, _ in eps)
        file_remote_ips[f] = set(remote for _, remote in eps)

    # Build adjacency: A—B if their addresses cross-match
    adj = {f: set() for f in log_files}
    for i, fa in enumerate(log_files):
        for fb in log_files[i+1:]:
            if file_local_ips[fa] & file_remote_ips[fb] or \
               file_local_ips[fb] & file_remote_ips[fa]:
                adj[fa].add(fb)
                adj[fb].add(fa)

    # Connected components via BFS — 1:N files land in the same group
    visited = set()
    groups = []
    for f in log_files:
        if f in visited:
            continue
        group = []
        queue = [f]
        while queue:
            cur = queue.pop()
            if cur in visited:
                continue
            visited.add(cur)
            group.append(cur)
            queue.extend(adj[cur] - visited)
        groups.append(group)

    return groups


def main():
    parser = argparse.ArgumentParser(description='SplitTrace 调用路径可视化工具')
    parser.add_argument('paths', nargs='+', help='日志文件或目录 (目录自动扫描 *.log)')
    parser.add_argument('--trace-id', help='指定 trace_id')
    parser.add_argument('--sort-latency', action='store_true', help='按时延降序展示')
    parser.add_argument('--top', type=int, default=20, help='初始展示条数 (默认 20)')
    parser.add_argument('--output', default='/tmp/splittrace/splittrace.html', help='输出文件 (按 source 分组生成多个文件)')
    args = parser.parse_args()
    output_dir = os.path.dirname(args.output) or '.'
    os.makedirs(output_dir, exist_ok=True)

    log_files = collect_log_files(args.paths)
    print(f"找到 {len(log_files)} 个日志文件")

    # ---- Auto-group files into pairs by address matching ----
    groups = group_log_pairs(log_files)
    print(f"自动识别为 {len(groups)} 组:")
    for i, group in enumerate(groups):
        names = [os.path.basename(f) for f in group]
        print(f"  组 {i+1}: {names}")

    # ---- Process each group independently, flat output in output_dir ----
    all_generated = []  # (group_idx, source, html_file, stats, log_names)
    used_filenames = set()
    for gi, group in enumerate(groups):
        print(f"\n===== 处理组 {gi+1}: {[os.path.basename(f) for f in group]} =====")
        short_names = extract_short_names(group)
        raw_traces = defaultdict(list)
        for fname in group:
            source = short_names[fname]
            print(f"  解析 {os.path.basename(fname)} (source={source})...")
            ft = parse_log(fname, source)
            for k, v in ft.items():
                raw_traces[k].extend(v)
            print(f"    {len(ft)} 条 raw trace")

        # Source labels stay as short_names (from filenames) for file naming.
        # Node address info is available in local=/remote= fields for display.

        print("  时钟对齐...")
        estimate_and_align_clocks(raw_traces)

        print("  配对 RPC trace...")
        traces = pair_rpc_traces(raw_traces)
        print(f"  共 {len(traces)} 条 trace")

        latencies = compute_latency(traces)
        lat_vals = sorted([l[1] for l in latencies])
        if latencies:
            print(f"  时延统计:")
            print(f"    数量: {len(latencies)}, 平均: {sum(lat_vals)/len(lat_vals)/1000:.1f} us, P99: {percentile(lat_vals, 99)/1000:.1f} us")

        # initial_keys is now computed inside generate_html (top 500 only).
        # Pass empty list; generate_html handles it.
        if args.trace_id:
            tid = args.trace_id.lower().lstrip('0x')
            initial_keys = [k for k in traces.keys() if key_tid(k) == tid][:1]
        else:
            initial_keys = []

        group_output = os.path.join(output_dir, 'splittrace.html')
        gen = generate_html(traces, latencies, initial_keys, group_output, used_filenames=used_filenames)
        log_names = [os.path.basename(f) for f in group]
        for src, hf, st in gen:
            all_generated.append((gi+1, src, hf, st, log_names))

    # ---- Generate single flat index.html for all groups ----
    rows = []
    for gi, src, hf, st, log_names in all_generated:
        html_basename = os.path.basename(hf)
        count = st.get('count', 0)
        avg = st.get('avg_us', 0)
        p99 = st.get('p99_us', 0)
        group_label = f"组{gi}" if len(groups) > 1 else ''
        rows.append(f"""<tr onclick="window.location.href='{html_basename}'" style="cursor:pointer">
  <td>{group_label}</td><td>{src}</td><td>{count}</td><td>{avg}</td><td>{p99}</td><td>{', '.join(log_names)}</td>
</tr>""")

    html = f"""<!DOCTYPE html>
<html><head><meta charset="utf-8"><title>SplitTrace 索引</title>
<style>
body {{ font-family: 'Cascadia Code', 'Consolas', monospace; margin: 20px; background: #1e1e1e; color: #d4d4d4; }}
h1 {{ color: #569cd6; }}
table {{ width: 100%; border-collapse: collapse; font-size: 14px; margin: 15px 0; }}
th {{ background: #2d2d30; color: #569cd6; padding: 10px; text-align: left; border-bottom: 2px solid #3c3c3c; }}
td {{ padding: 8px 10px; border-bottom: 1px solid #333; }}
tr:hover {{ background: #2d2d30; }}
</style></head><body>
<h1>SplitTrace 可视化索引{f" — {len(groups)} 组" if len(groups) > 1 else ""}</h1>
<table>
<thead><tr><th>组</th><th>来源</th><th>Trace数量</th><th>平均时延(us)</th><th>P99(us)</th><th>日志文件</th></tr></thead>
<tbody>
{chr(10).join(rows)}
</tbody></table>
</body></html>"""
    with open(os.path.join(output_dir, 'index.html'), 'w') as f:
        f.write(html)
    print(f"\n索引: {os.path.join(output_dir, 'index.html')}")


if __name__ == '__main__':
    main()

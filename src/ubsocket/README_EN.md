# UBSocket

## 1 Introduction

The `UBSocket` communication acceleration library intercepts `POSIX Socket API` in TCP applications and converts TCP communication into UB high-performance communication, thereby accelerating communication. With `UBSocket`, traditional TCP applications or TCP communication libraries can quickly enable UB communication with minimal or even no modification to the source code. The communication acceleration capability of `UBSocket` has been verified on [bRPC](https://brpc.apache.org/zh/docs/overview/), achieving a performance improvement of over 40% compared to native TCP. In the future, more scenarios will be explored.

## 2 Compilation and Use

### 2.1 Underlying Dependencies

The running of `UBSocket` depends on UB hardware. In addition, `UBSocket` depends on the following software:

- `openssl` and `openssl-devel`
- [`libboundscheck`](https://atomgit.com/openeuler/libboundscheck)
- `urma`

Before compiling and using `UBSocket`, ensure that the software and hardware in the environment meet the requirements.

In `openEuler`, you can run the following commands to install software dependencies:

```shell
yum install -y openssl openssl-devel
yum install -y libboundscheck

# Installing kernel-mode URMA
modprobe ubcore  
modprobe uburma

# Installing user-mode URMA
yum install -y umdk-urma*

# Installing the compiler
yum install -y gcc gcc-c++

# Disabling NUMA balancing
echo 0 > /proc/sys/kernel/numa_balancing
echo "kernel.numa_balancing=0" >> /etc/sysctl.conf
sysctl -p
```

> Note:
>
> - Both the user-mode and kernel-mode URMA software packages need to be installed. URMA is closely related to the system. You are advised to refer to the URMA installation guide of the system. The preceding URMA installation is for reference only.
> - In a non-EulerOS system, the software source may not contain libboundscheck. You need to install libboundscheck using the source code.

### 2.2 Compilation

`UBSocket` belongs to the `UBS Comm` project and uses some common capabilities of the project. Before compiling the source code, download the `UBS Comm` source code and switch to the target branch or tag.

```shell
# Compiling ubsocket
cd ubs-comm/src/ubsocket
mkdir build && cd build
cmake .. -DBUILD_URMA_DLOPEN_BACKEND=ON
make -j32
```

After `UBSocket` is compiled, the `build/csrc/libubsocket.so` target compilation product is obtained.

> Note:
>
> - `urma` is the only UB backend of `UBSocket`. `BUILD_URMA_DLOPEN_BACKEND` must be `ON`. `liburma.so` is loaded at runtime through `dlopen`, and no pre-built backend library is required.
> - You can also build the whole project (including `UBSocket`) from the repository root by running `./build.sh` with `UBSOCKET_BUILD=on`.

### 2.3 Use

`UBSocket` hijacks the `POSIX Socket API` in TCP applications in `LD_PRELOAD` mode and converts it into UB communication. The source code of TCP applications does not need to be modified. Assume that the normal startup command for a TCP application is `./application`. You can run the following command to start the TCP application to use the `UBSocket` communication acceleration capability:

```shell
$ env LD_PRELOAD=/path/src/ubsocket/build/csrc/libubsocket.so \
./application
```

> Note:
> `UBSocket` selects the bonding device by default. To use a specific device, set `UBS_DEV_NAME` and `UBS_DEV_EID_INDEX`; run the `urma_admin show` command to query devices and EIDs.

## 3 Description of Configuration Items

When starting `UBSocket`, you can configure environment variables. The following table describes the environment variables.

Items marked "Development/debugging only" are for problem locating or tuning in the development and debugging phase; their defaults are the recommended values for production and should not be changed unless necessary.

| Name                      | Meaning                  | Value Range                                                    | Default Value | Mandatory                              |
| :------------------------- | :--------------------- | :----------------------------------------------------------- | :------ |----------------------------------|
| UBS_BUF_INIT_SIZE_MB | URMA IO buffer pool initial size in MB; increase as needed for unlimited-QPS workloads | [1, 65535] | 64 | No |
| UBS_BUF_DIRECT_INIT_SIZE_MB | URMA buffer initial size in MB; default follows the shared-buffer switch `UBS_CONN_SHARED_BUF_ENABLE` | [1, 65535]; may be rewritten when shared Jetty and `UBS_CONN_SHARED_BUF_ENABLE=1` | 64 | No |
| UBS_BUF_POOL_SPACE_SIZE | URMA buffer pool total space in GB; increase as needed for unlimited-QPS workloads | [2, 32] | 3 | No |
| UBS_BUF_SHRINK_ENABLE | Enable URMA buffer pool shrink. Development/debugging only | 0 = disabled, 1 = enabled | 1 | No |
| UBS_CONN_SHARED_BUF_ENABLE | Share connects send/recv buffer across connections | 0 = disabled, 1 = enabled; with shared Jetty may rewrite `UBS_BUF_DIRECT_INIT_SIZE_MB` | 1 | No |
| UBS_STAT_EXPORT_ENABLE | Enable background stat collection and file export | true, false | false | No |
| UBS_STAT_INTERVAL | Wait in seconds after each background stat collection and export cycle | [1, 300] | 120 | No |
| UBS_INLINE_DATA_THRESHOLD | Small/large packet dispatch budget in bytes (including the 24B message header): a writev whose total size is <= (value - 24) goes inline (WRITE_IN_BAND), otherwise it takes the large-IO path. Local policy only, both ends need not match. Capped at `UBS_CONN_SHARED_BUF_PAGE_SIZE` when `UBS_CONN_SHARED_BUF_ENABLE=1` (clamped at startup) | [256, 8192] | 6144 | No |
| UBS_JFS_ERR_TIMEOUT | JFS send timeout, passed as `jfs_cfg.err_timeout` when creating a JFS. Development/debugging only | [0, 31] | 9 | No |
| UBS_TX_MERGE_MAX_IOVCNT | Lower bound on the writev iov count for merge mode: fewer iovs skip merge and fall back to the threshold plan. Development/debugging only | [1, 65536] | 8 | No |
| UBS_CONN_SHARED_BUF_PAGE_COUNT | Per data jetty conn-buf page count = total send+recv pages (directions share one pool); each ctx owns jetties_per_ctx data jetties. Development/debugging only | [1, 32768] | 16384 | No |
| UBS_CONN_SHARED_BUF_RECV_PAGE_PERCENT | Percentage of the conn-buf pool reserved for RX; the rest is the SEND cap. Development/debugging only | [50, 95] | 75 | No |
| UBS_CONN_SHARED_BUF_PAGE_SIZE | Shared conn-buf send/recv page size in bytes; allowed 1024/2048/4096. Development/debugging only | {1024, 2048, 4096} | 2048 | No |
| UBS_POLL_BATCH_SIZE | Upper bound on the CQEs fetched per drain round by the aggregated poller. Development/debugging only | [16, 256] | 32 | No |
| UBS_FC_STAT_ENABLE | Enable flow-control slot-park KPI counters (flowControl block in the periodic stats dump). Off = zero data-plane cost | 0, 1 | 0 | No |
| UBS_PORT_COOLDOWN_SEC | Cooldown time (seconds) for a failed port. Development/debugging only | [1, 300] | 60 | No |
| UBS_PRE_ALLOC_SYSTEM_FD_NUM | `ubsocket_init` grows the process fd table up front to hold this fd number, avoiding multi-thread growth waits (RCU grace period) during connection setup. The default 400000 maps to the 524288 tier. Set 0 to disable. Development/debugging only | [0, 1048576] | 400000 | No |
| UBS_DEV_NAME | UB device name. When set, the device is selected exactly by `UBS_DEV_EID_INDEX`; when empty, the device is selected automatically (bonding device by default). Run `urma_admin show` to query devices when debugging raw devices | Non-empty device name or empty | empty | No |
| UBS_DEV_EID_INDEX | EID index selection, used together with `UBS_DEV_NAME` | [0, 256] | 0 | No |
| UBS_LINK_PRIORITY | link/jetty priority (SL), passed to jetty creation via CreateJfrJetty. -1 = not set (converted to UINT8_MAX and left to the lower layer's default). In brpc the gflag `ubsocket_link_priority` default 4 overrides it | [-1, 15] | -1 | No |
| UBS_EPOLL_MODE | poller thread model: poller = dedicated poller thread; epoll = integrated into epoll | poller, epoll | poller | No |
| UBS_POLLER_COUNT | Number of pollers created per context; only effective in POLLER mode | [1, 16] | 1 | No |
| UBS_POLLER_CQ_DEPTH | CQ depth; upper bound is the device `max_jfc_depth` | [4096, 4294967295] | 16384 | No |
| UBS_CONNECTS_BUF_DEFAULT_KB | Default send/recv buffer ring size in KB, negotiated via handshake. Must be a power of two; non-power-of-two values are rounded down (e.g. 200 -> 128). In brpc the gflag `ubsocket_connects_buf_default_kb` default 128 overrides it | [4, 256] | 64 | No |
| UBS_DIRECT_IO_ENABLE | Pass unmanaged fds (not registered in ubsocket) through to libc directly in accept/listen/connect/readv/writev/send instead of returning EBADF; for tools that create their own fds (e.g. rpc_dump) | false, true | false | No |
| UBS_TX_PLAN_MODE | TX plan builder selection: threshold = threshold batching (small packets inline, large packets via PRE_WRITE); merge = merge by mini block then large IO (experimental); compose = one message mixes inline small IO and PageBuffer large IO; auto = choose automatically from the iov size distribution. Development/debugging only | threshold, merge, compose, auto | auto | No |
| UBS_WRITE_LARGE_THRESHOLD | In one writev, large iovs are sent in batches instead of all together; this value caps the number of large iovs per batch (0 = flush each large iov individually) | [0, 1024] | 64 | No |
| UBS_WRITE_SMALL_THRESHOLD | Maximum number of small IO iovs merged into one INLINE batch; the current iov starts a new batch once adding it would exceed the value. Development/debugging only | [1, 32] | 16 | No |
| UBS_COMPOSE_MAX_SEND_BUF_UNITS | Upper bound of send_buf occupied by one PRE_WRITE_COMPOSE message (1 unit = 128B); larger messages are split. Development/debugging only | [1, 511] | 8 | No |
| UBS_COMPOSE_MAX_LARGE_64K_UNITS | Upper bound of large-IO payload carried by one compose message, in 64KB units (e.g. 16 = 1MB); larger messages are split. Development/debugging only | [4, 64] | 16 | No |
| UBS_RX_MAX_IN_FLIGHT | Receiver-side in-flight window: packets that arrived but are not yet consumed by readv; packets beyond this window are dropped directly; increase it when data volume and concurrency are high | [1, 32767] | 1024 | No |
| UBS_RX_QUEUE_TYPE | Storage layout of the receive data slots: array is a fixed-size per-connection array indexed by seq_no (lock-free); list is a sorted linked list of nodes taken from UrmaDataSlotPool (guarded by a per-connection spinlock). Read when a connection is created, so a change applies to new connections only | array, list | list | No |
| UBS_FLOW_CONTROL | Flow control mode: none = off; rx_fc = receiver-side large-message flow control (all connections share one in-flight RDMA READ WR credit pool); tx_fc = sender-side flow control (on by default; set `UBS_FC_TX_CREDIT_BYTES` to 0 to disable); tx_rx_fc = both directions. rx_fc is auto-disabled with a warning in busy_poll mode; tx_fc is unaffected. Development/debugging only | none, rx_fc, tx_fc, tx_rx_fc | tx_fc | No |
| UBS_FC_RX_CREDIT_READ_WRS | Process-level credit (WR count) of receiver-side large-message flow control: upper bound on in-flight RDMA READ WRs across all connections. Over-limit READ chains park and are submitted in batches as CQEs return credit. Only effective with `UBS_FLOW_CONTROL=rx_fc` or `tx_rx_fc`. Development/debugging only | [64, 8192] | 2048 | No |
| UBS_FC_RX_CREDIT_BYTES | Memory-side credit of receiver-side large-message flow control: upper bound on in-flight RDMA READ SGE bytes across all connections; with `UBS_FC_RX_CREDIT_READ_WRS` it bounds the same credit pool. Only effective with `UBS_FLOW_CONTROL=rx_fc` or `tx_rx_fc`. Development/debugging only | [1048576, 1073741824] | 8388608 | No |
| UBS_FC_TX_CREDIT_BYTES | Process-level byte credit of sender-side flow control: upper bound on the peer RDMA READ payload bytes promised by in-flight PRE_WRITE / PRE_WRITE_COMPOSE descriptors across all connections. Admission is all-or-nothing per batch; writers retry on the socket's EPOLLOUT wakeup. Only effective with `UBS_FLOW_CONTROL=tx_fc` or `tx_rx_fc`; 0 = unlimited. Development/debugging only | [0, 1073741824] | 8388608 | No |
| UBS_FC_TX_CREDIT_SHARD_CHUNK | Pre-borrow shard chunk in bytes. When > 0, a writer borrows the whole chunk from the pool into a thread-local atomic account and spends admissions from it. Only effective with `UBS_FC_TX_CREDIT_BYTES` > 0 and `UBS_FLOW_CONTROL=tx_fc` or `tx_rx_fc`; 0 = sharding disabled (admission takes the global pool path). Development/debugging only | [0, 1073741824] | 524288 | No |
| UBS_JETTY_POOL_MODE | Jetty working mode: shared Jetty or dedicated Jetty | shared, dedicated | shared | No |
| UBS_JETTY_POOL_SHARED_TX_COUNT | Only effective with shared Jetty; number of Jetties used for tx | [1, 1024] | 128 | No |
| UBS_JETTY_POOL_SHARED_RX_COUNT | Only effective with shared Jetty; number of Jetties used for rx | [4, 64] | 4 | No |
| UBS_CTRL_CHANNEL_MODE | Only effective with shared Jetty; control message channel mode: isolated = one send pJetty per ctx is reserved for control-plane WRITE_IMMs and separated from the data channel; shared = control and data messages share the channel | isolated, shared | isolated | No |
| UBS_CONNECTS_MODE | Connection establishment mode (server/client share one tier): sync = synchronous on both sides; half_async = server half-async thread pool (client falls back to sync); full_async = server full-async reactor + client full-async connect | sync, half_async, full_async | full_async | No |
| UBS_CONNECTS_POLL_THREAD_NUM | Unified connection-establishment thread count, shared by the half-async thread pool and the full-async connect dispatcher | [1, 4294967295] | 1 | No |
| UBS_PROF_ENABLE | Enable profiling tracepoints | true, false | false | No |
| UBS_PROF_MODE | Profiling mode: fast = 7 high-performance fields; ext = 11 fields including percentiles | fast, ext | fast | No |
| UBS_PROF_DUMP_INTERVAL_MIN | Profiling dump interval in minutes | [1, 5] | 1 | No |
| UBS_PROF_DUMP_FILE_PATH | Profiling dump output path (1 to 512 bytes) | [1, 512] | /tmp/ubsocket/profiling | No |
| UBS_STAT_FILE_PATH   | Output directory shared by the stat JSON and TXT files (1 to 512 bytes). | [1, 512]                                                    | /tmp/ubsocket/log | No                       |

> Note:
>
> - `UBSocket` supports bonding devices and common UDMA devices. You can run the `urma_admin show` command to view information about each device.
> - Common UDMA devices need to detect network topology connections and are complex to use. They are usually used for development and commissioning.
> - It is recommended that applications use bonding devices. `UBSocket` automatically selects bonding devices and routes, further simplifying use.

## 4 Others

The `bRPC` UB IOBuf block size is fixed at 64 KB. Use `UBS_BUF_INIT_SIZE_MB` (initial size) and `UBS_BUF_POOL_SPACE_SIZE` (total space) to configure the size of the `UBSocket` memory pool.

/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *      http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */
#ifndef UBS_COMM_GOLDEN_COMMON_H
#define UBS_COMM_GOLDEN_COMMON_H

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <unistd.h>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "golden_log.h"
#include "include/ubsocket.h"
#include "iobuf/ubsocket_iobuf.h"

namespace golden {

using ParamMap = std::map<std::string, std::string>;
static std::string program = "golden";

struct SubCmd {
    std::string name;
    std::string help_str;
};

#define SUB_CMD_MINUS_H "-h"
#define SUB_CMD_MINUS_V "-v"
#define SUB_CMD_PINGPONG "pp"
#define SUB_CMD_PINGPONG_EPOLL "pp-epoll"
#define SUB_CMD_DATA "data"
#define SUB_CMD_SHOW "show"
#define SUB_CMD_CONN "conn"

static SubCmd cmds[] = {{SUB_CMD_PINGPONG, "pingpong test to check if network is ok"},
                        {SUB_CMD_PINGPONG_EPOLL, "pingpong test using epoll to check if network is ok"},
                        {SUB_CMD_DATA, "pingpong test to check if data transfer is correct"},
                        {SUB_CMD_SHOW, "show device info e.g. UB and RoCE"},
                        {SUB_CMD_CONN, "concurrent connecting performance test for UB and RoCE"}};

/* for communication */
#define PARAM_ROLE "role"           /* server or client */
#define PARAM_IP "ip"               /* ip */
#define PARAM_PORT "port"           /* port */
#define PARAM_PROTOCOL "protocol"   /* protocol, tcp/ub_tp/ etc */
#define PARAM_DATA_SIZE "data-size" /* data size of single send */
#define PARAM_TIMES "times"         /* loop times */

/* for device show */
#define PARAM_DEVICE_TYPE "device-type"
#define PARAM_DEVICE_NAME "device-name"
#define PARAM_DEVICE_DETAIL "device-detail"

/* for connecting perf */
#define PARAM_CONN_DEV_NAME "device-name"
#define PARAM_CONN_DEV_EID "device-eid-index"
#define PARAM_CONN_THREAD "thread-count"

/* Upper bound of a pooled message buffer: the default mini block is 64KB, with 40B reserved
 * for the block header (the current Block is actually 32B: nshared4 + flags2 + abi_check2 +
 * size4 + cap4 + union8 + data8, leaving 8B for possible future gen/generation check fields),
 * so a single block yields 65496B. The library's zero-copy capacity is computed as
 * mini_block_size - sizeof(Block) (more permissive); reserving 40B here is more conservative and
 * always safe. Above this value ubsocket_iobuf_allocate returns nullptr and we fall back to heap
 * allocation (see AllocMsgBuf). */
constexpr size_t kPooledBlockHeaderReserved = 40;
constexpr size_t kMaxPooledMsgBufSize = (64 * 1024) - kPooledBlockHeaderReserved;
static_assert(sizeof(ock::ubs::Block) <= kPooledBlockHeaderReserved,
              "Block header exceeds reserved 40B, update kPooledBlockHeaderReserved");

/* Set the fd non-blocking (idempotent): return 0 if already non-blocking, -errno on failure. */
inline int SetNonBlocking(int fd) noexcept
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return -errno;
    }
    if ((flags & O_NONBLOCK) != 0) {
        return 0;
    }
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

/*
 * Allocate a message buffer preferring the UBSocket registered zero-copy pool:
 * The pooled branch placement-news a Block in the block header (the library's WriteZeroCopy
 * BuildBlockRefs reads block->data and IncRef/DecRef's the block), returning block->data as the
 * data area; when the pool is unavailable (TCP mode / above the block limit) fall back to malloc.
 * `pooled` reports the allocation source and must be released with FreeMsgBuf symmetrically.
 */
inline void *AllocMsgBuf(size_t size, bool usePool, bool &pooled) noexcept
{
    if (size == 0) {
        pooled = false;
        return nullptr;
    }
    /* usePool=false (pure TCP mode) goes straight to heap allocation, avoiding spurious library "unknown zcopy allocator type" warnings. */
    if (usePool && size <= kMaxPooledMsgBufSize) {
        void *head = ubsocket_iobuf_allocate(size, 0);
        if (head != nullptr) {
            auto *block = new (head)
                ock::ubs::Block(static_cast<char *>(head) + sizeof(ock::ubs::Block), static_cast<uint32_t>(size));
            pooled = true;
            return block->data;
        }
    }
    void *ptr = std::malloc(size);
    pooled = false;
    return ptr;
}

/* Recover the block header address from Block::data: AllocMsgBuf pools as [Block header][data], with data right after the header. */
inline ock::ubs::Block *BlockFromData(void *data) noexcept
{
    return static_cast<ock::ubs::Block *>(static_cast<void *>(static_cast<char *>(data) - sizeof(ock::ubs::Block)));
}

/*
 * Pooled branch: the pointer is Block::data; step back to the block header and DecRef
 * (destructs the Block and calls ubsocket_iobuf_deallocate when nshared goes 1 -> 0); heap branch frees directly.
 */
inline void FreeMsgBuf(void *addr, bool pooled) noexcept
{
    if (addr == nullptr) {
        return;
    }
    if (pooled) {
        BlockFromData(addr)->DecRef();
        return;
    }
    std::free(addr);
}

/*
 * UB large-message (PRE_WRITE) receive landing area. The library's ReadV (via the POSIX shim)
 * always carries the BRPC block flag; for PRE_WRITE messages it takes the ZeroCopyRead path:
 * it derives an "anchor block" from the iov[0] base address by block-boundary bit masking,
 * attaches the received data as an internal block chain after that anchor, and returns the total
 * chain length. The anchor must be pooled registered memory -- if iov[0] is heap/stack, the bit
 * mask yields a fake block header, so the data cannot be read and Block metadata gets written at
 * the fake block address (the root cause of issue #8).
 *
 * Therefore UB receive cannot readv directly into a contiguous heap buffer; instead each readv
 * uses a small pooled block as the "anchor/funnel", and after readv returns we walk the chain
 * after the anchor and copy the data into the caller's contiguous parse buffer. inline
 * (WRITE_IN_BAND) small messages do not take ZeroCopyRead: the library already copied the data
 * into the iov, so the anchor block's next is null and we can copy directly from anchor data.
 *
 * Returns: >0 bytes copied into dst; 0 EOF; -1 error (see errno).
 * With usePool=false (TCP mode) it degrades to a plain readv directly into dst.
 */
/* Anchor/funnel block size: must be >= the accumulated size of several inline small messages */
constexpr size_t kRecvAnchorSize = 8 * 1024;

inline ssize_t ReadvToContiguous(int fd, uint8_t *dst, size_t dstCap, bool usePool) noexcept
{
    if (!usePool) {
        struct iovec iov[1];
        iov[0].iov_base = dst;
        iov[0].iov_len = dstCap;
        return ubsocket_readv(fd, iov, 1);
    }

    bool anchorPooled = false;
    uint8_t *anchor = static_cast<uint8_t *>(AllocMsgBuf(kRecvAnchorSize, true, anchorPooled));
    if (anchor == nullptr || !anchorPooled) {
        /* Pool unavailable in UB mode: large messages cannot be received safely. After release, read directly in the most conservative way (inline only). */
        FreeMsgBuf(anchor, anchorPooled);
        struct iovec iov[1];
        iov[0].iov_base = dst;
        iov[0].iov_len = dstCap;
        return ubsocket_readv(fd, iov, 1);
    }

    auto *anchorBlock = BlockFromData(anchor);
    struct iovec iov[1];
    iov[0].iov_base = anchor;
    iov[0].iov_len = kRecvAnchorSize;

    ssize_t n = ubsocket_readv(fd, iov, 1);
    if (n <= 0) {
        FreeMsgBuf(anchor, anchorPooled);
        return n;
    }

    size_t copied = 0;
    ock::ubs::Block *chain = anchorBlock->GetNext();
    if (chain == nullptr) {
        /* inline small message: data was copied directly into the iov (the anchor data area) */
        copied = static_cast<size_t>(n) < dstCap ? static_cast<size_t>(n) : dstCap;
        std::memcpy(dst, anchor, copied);
    } else {
        /* PRE_WRITE large message: data hangs on the chain after the anchor block; copy it out block by block */
        anchorBlock->SetNext(nullptr); /* detach the chain first; chained blocks are DecRef'd uniformly afterwards */
        const size_t total = static_cast<size_t>(n);
        ock::ubs::Block *b = chain;
        while (b != nullptr) {
            ock::ubs::Block *next = b->GetNext();
            if (copied < total && copied < dstCap) {
                size_t remain = total - copied;
                size_t blen = b->cap < remain ? b->cap : remain;
                if (blen > dstCap - copied) {
                    /* truncate when dst is too small (upper layer judges short reads by message boundary) */
                    blen = dstCap - copied;
                }
                std::memcpy(dst + copied, b->data, blen);
                copied += blen;
            }
            b->SetNext(nullptr);
            b->DecRef(); /* the library transferred receive-block ownership to the caller; return it to the pool after consuming */
            b = next;
        }
    }

    FreeMsgBuf(anchor, anchorPooled);
    return static_cast<ssize_t>(copied);
}

/*
 * Large-payload send block chain: split one logical payload into several pooled blocks by the
 * mini-block limit (kMaxPooledMsgBufSize), one iov per block, and writev them together. Mirrors
 * brpc ubiobuf's append_to_registered_ub_pool packing (allocate blocks in a loop, push one
 * BlockRef per full block); the library's WriteZeroCopy BuildBlockRefs takes the block header per
 * iov, so multiple pooled blocks + multiple iovs natively support zero-copy. For <=64KB it
 * degrades to a single block, identical to the old behavior.
 *
 * Usage: Alloc(size, usePool) allocates and copies src; Iovs()/IovCount() feed writev; the
 * destructor releases automatically. Pooled blocks are released after writev returns: the
 * zero-copy path already IncRef'd on the library side, so DecRef here only drops the local
 * initial reference.
 */
class PooledIovChain {
public:
    PooledIovChain() noexcept = default;
    ~PooledIovChain() noexcept
    {
        Reset();
    }

    PooledIovChain(const PooledIovChain &) = delete;
    PooledIovChain &operator=(const PooledIovChain &) = delete;

    /* unordered_map value semantics require moves (e.g. clients_[fd] = state); after a move the source is an empty chain */
    PooledIovChain(PooledIovChain &&other) noexcept
        : iovs_(std::move(other.iovs_)),
          blocks_(std::move(other.blocks_)),
          totalLen_(other.totalLen_)
    {
        other.totalLen_ = 0;
    }
    PooledIovChain &operator=(PooledIovChain &&other) noexcept
    {
        if (this != &other) {
            Reset();
            iovs_ = std::move(other.iovs_);
            blocks_ = std::move(other.blocks_);
            totalLen_ = other.totalLen_;
            other.totalLen_ = 0;
        }
        return *this;
    }

    /* Allocate enough pooled blocks to hold len bytes and copy src into them. Returns false on failure after releasing. */
    bool Alloc(const void *src, size_t len, bool usePool) noexcept
    {
        Reset();
        const auto *bytes = static_cast<const uint8_t *>(src);
        size_t offset = 0;
        if (len == 0) {
            return false;
        }
        while (offset < len) {
            size_t chunk = len - offset;
            if (chunk > kMaxPooledMsgBufSize) {
                chunk = kMaxPooledMsgBufSize;
            }
            bool pooled = false;
            void *buf = AllocMsgBuf(chunk, usePool, pooled);
            if (buf == nullptr) {
                Reset();
                return false;
            }
            std::memcpy(buf, bytes + offset, chunk);
            struct iovec v;
            v.iov_base = buf;
            v.iov_len = chunk;
            iovs_.push_back(v);
            blocks_.push_back(std::make_pair(buf, pooled));
            offset += chunk;
        }
        totalLen_ = len;
        return true;
    }

    struct iovec *Iovs() noexcept
    {
        return iovs_.data();
    }
    int IovCount() const noexcept
    {
        return static_cast<int>(iovs_.size());
    }

    /* Locate the remaining segment after "offset bytes already sent" in the block chain, and output
     * one iov starting there. Returning false means offset reached the chain tail (should not happen;
     * the caller judges it as an error by message boundary). */
    bool RemainingFrom(size_t offset, struct iovec &out) const noexcept
    {
        for (const auto &v : iovs_) {
            if (offset < v.iov_len) {
                out.iov_base = static_cast<uint8_t *>(v.iov_base) + offset;
                out.iov_len = v.iov_len - offset;
                return true;
            }
            offset -= v.iov_len;
        }
        return false;
    }

    void Reset() noexcept
    {
        for (auto &b : blocks_) {
            FreeMsgBuf(b.first, b.second);
        }
        blocks_.clear();
        iovs_.clear();
        totalLen_ = 0;
    }

private:
    std::vector<struct iovec> iovs_;
    std::vector<std::pair<void *, bool>> blocks_;
    size_t totalLen_ = 0;
};

/* RAII wrapper around AllocMsgBuf/FreeMsgBuf that releases automatically on multiple return paths, used for small message buffers in pp/pp-epoll. */
class MsgBufGuard {
public:
    MsgBufGuard(size_t size, bool usePool) noexcept
    {
        addr_ = AllocMsgBuf(size, usePool, pooled_);
    }

    ~MsgBufGuard() noexcept
    {
        FreeMsgBuf(addr_, pooled_);
    }

    MsgBufGuard(const MsgBufGuard &) = delete;
    MsgBufGuard &operator=(const MsgBufGuard &) = delete;

    void *Get() const noexcept
    {
        return addr_;
    }

private:
    void *addr_ = nullptr;
    bool pooled_ = false;
};

enum ParamDataType : int8_t
{
    PDT_NONE = 0,
    PDT_INT64,
    PDT_STR,
    PDT_STR_ENUM,
    PDT_FLOAT,
    PDT_COUNT
};

struct Param {
    std::string name;
    ParamDataType dataType = PDT_NONE;
    bool required = false;

    struct {
        int64_t defaultValue = 0;
        int64_t min = 0;
        int64_t max = 0;
        int64_t value = 0;
    } int64Rule;

    struct {
        float defaultValue = 0.0f;
        float min = 0.0f;
        float max = 0.0f;
        float value = 0.0f;
    } floatRule;

    struct {
        std::string defaultValue;
        std::string allEnum;
        std::string value;
    } strRule;

    std::string help;

    Param() = default;
    Param(const std::string &n, ParamDataType t, bool r, int64_t dv, int64_t mi, int64_t ma, const std::string &h)
        : name(n),
          dataType(t),
          required(r),
          help(h)
    {
        int64Rule.defaultValue = dv;
        int64Rule.min = mi;
        int64Rule.max = ma;
        int64Rule.value = dv;
    }

    Param(const std::string &n, ParamDataType t, bool r, float dv, float mi, float ma, const std::string &h)
        : name(n),
          dataType(t),
          required(r),
          help(h)
    {
        floatRule.defaultValue = dv;
        floatRule.min = mi;
        floatRule.max = ma;
        floatRule.value = dv;
    }

    Param(const std::string &n, ParamDataType t, bool r, const std::string &defaultVal, const std::string &enumList,
          const std::string &h)
        : name(n),
          dataType(t),
          required(r),
          help(h)
    {
        strRule.defaultValue = defaultVal;
        strRule.allEnum = enumList;
        strRule.value = defaultVal;
    }

    bool IsValueValid() const noexcept
    {
        switch (dataType) {
            case PDT_INT64:
                return IsInt64ValueValid();

            case PDT_FLOAT:
                return IsFloatValueValid();
            case PDT_STR:
                return !strRule.value.empty();

            case PDT_STR_ENUM:
                return IsStrEnumValueValid(strRule.value);

            default:
                return false;
        }
    }

    bool SetValueFromString(const std::string &str) noexcept
    {
        switch (dataType) {
            case PDT_INT64:
                return SetInt64ValueFromString(str);
            case PDT_FLOAT:
                return SetFloatValueFromString(str);
            case PDT_STR:
            case PDT_STR_ENUM: {
                strRule.value = ToLowerCase(str);
                return true;
            }
            default:
                return false;
        }
    }

    std::string RequiredError() noexcept
    {
        switch (dataType) {
            case PDT_INT64:
                return "param '" + name + "' is required, type is number, range [" + std::to_string(int64Rule.min) +
                       "-" + std::to_string(int64Rule.max) + "]";
            case PDT_FLOAT:
                return "param '" + name + "' is required, type is float, range [" + std::to_string(floatRule.min) +
                       "-" + std::to_string(floatRule.max) + "]";
            case PDT_STR:
                return "param '" + name + "' is required, type is str, which should not be empty";
            case PDT_STR_ENUM: {
                return "param '" + name + "' is required, type is str, which should be one of '" + strRule.allEnum +
                       "'";
            }
            default:
                return "";
        }
    }

    std::string InvalidError() noexcept
    {
        switch (dataType) {
            case PDT_INT64:
                return "invalid value for param '" + name + "', type is number, range [" +
                       std::to_string(int64Rule.min) + "-" + std::to_string(int64Rule.max) + "]";
            case PDT_FLOAT:
                return "invalid value for param '" + name + "', type is float, range [" +
                       std::to_string(floatRule.min) + "-" + std::to_string(floatRule.max) + "]";
            case PDT_STR:
                return "invalid value for param '" + name + "', type is str, which should not be empty";
            case PDT_STR_ENUM: {
                return "invalid value for param '" + name + "',  type is str, which should be one of '" +
                       strRule.allEnum + "'";
            }
            default:
                return "";
        }
    }

    std::string HelpString() noexcept
    {
        std::string requiredStr = this->required ? "required, " : "optional, ";
        switch (dataType) {
            case PDT_INT64:
                return requiredStr + "type: number, range: [" + std::to_string(int64Rule.min) + "-" +
                       std::to_string(int64Rule.max) + "]" + (help.empty() ? "" : (", " + help));
            case PDT_FLOAT:
                return requiredStr + "type: number, range: [" + std::to_string(floatRule.min) + "-" +
                       std::to_string(floatRule.max) + "]" + (help.empty() ? "" : (", " + help));
            case PDT_STR:
                return requiredStr + "type: str, which should not be empty" + (help.empty() ? "" : (", " + help));
            case PDT_STR_ENUM: {
                return requiredStr + "type: str, which should be one of '" + strRule.allEnum + "'" +
                       (help.empty() ? "" : (", " + help));
            }
            default:
                return "";
        }
    }

private:
    bool SetInt64ValueFromString(const std::string &src) noexcept
    {
        std::string lower_str = ToLowerCase(src);
        int64_t val = 0;

        if (!StringToInt64(lower_str, val)) {
            return false;
        }

        int64Rule.value = val;
        return true;
    }

    bool SetFloatValueFromString(const std::string &src) noexcept
    {
        std::string lower_str = ToLowerCase(src);
        float val = 0.0f;

        if (!StringToFloat(lower_str, val)) {
            return false;
        }

        floatRule.value = val;
        return true;
    }

    bool IsInt64ValueValid() const noexcept
    {
        return int64Rule.value >= int64Rule.min && int64Rule.value <= int64Rule.max;
    }

    bool IsFloatValueValid() const noexcept
    {
        return floatRule.value >= floatRule.min && floatRule.value <= floatRule.max;
    }

    bool IsStrEnumValueValid(const std::string &src) const noexcept
    {
        std::string target = "|" + src + "|";

        std::string enumStr = "|" + strRule.allEnum + "|";

        return (enumStr.find(target) != std::string::npos);
    }

    static std::string ToLowerCase(const std::string &src)
    {
        std::string res = src;
        for (char &ch : res) {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        return res;
    }

    static bool StringToInt64(const std::string &src, int64_t &outVal) noexcept
    {
        try {
            outVal = std::stoll(src);
            return true;
        } catch (...) {
            return false;
        }
    }

    static bool StringToFloat(const std::string &src, float &outVal) noexcept
    {
        try {
            outVal = std::stof(src);
            return true;
        } catch (...) {
            return false;
        }
    }
};

using ParamRuleMap = std::map<std::string, Param>;

} // namespace golden

#endif // UBS_COMM_GOLDEN_COMMON_H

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
#ifndef UBS_COMM_URMA_WRAPPER_H
#define UBS_COMM_URMA_WRAPPER_H

#include <atomic>
#include <climits>
#include "common/ubsocket_common_includes.h"
#include "common/ubsocket_defines.h"
#include "under_api/urma/dl_urma_api.h"
#include "under_api/urma/urma_types.h"
#include "urma_errno_converter.h"
#include "urma_setting.h"
#include "urma_socket_types.h"

namespace ock {
namespace ubs {
namespace urma {
struct UBEId {
    uint16_t eid_index = 0;
    urma_eid_t urma_eid{};
    uint8_t bandwidth = 0;
} __attribute__((packed));

class UrmaDevice;
class UrmaContext;
class UrmaJetty;
class UrmaJfs;
class UrmaJfr;
class UrmaJfc;
class UrmaJfce;
class UrmaSegment;
using UrmaDevicePtr = Ref<UrmaDevice>;
using UrmaContextPtr = Ref<UrmaContext>;
using UrmaJettyPtr = Ref<UrmaJetty>;
using UrmaJfsPtr = Ref<UrmaJfs>;
using UrmaJfrPtr = Ref<UrmaJfr>;
using UrmaJfcPtr = Ref<UrmaJfc>;
using UrmaJfcePtr = Ref<UrmaJfce>;
using UrmaSegmentPtr = Ref<UrmaSegment>;

struct UrmaDeviceBandWidth {
    std::string str;
    uint16_t intValue;

    UrmaDeviceBandWidth(const std::string &s, uint16_t v) : str(s), intValue(v) {}
};

class UrmaDevice : public Referable {
public:
    static void Init() noexcept;

    static const std::map<std::string, UrmaDevicePtr> &AllDevices() noexcept;

    static std::string DeviceState2Str(urma_port_state_t s);
    static std::string DeviceMTU2Str(urma_mtu_t s);

public:
    UrmaDevice(const std::string &name, const std::string &sys_path, const urma_device_attr_t &attr);
    ~UrmaDevice() override = default;

    const std::string &DeviceName() const noexcept;

    const urma_device_attr_t &DeviceAttributes() const noexcept;

    std::string ToString(bool whole = false, const std::string &prefix = "",
                         const std::string &seperator = "") const noexcept;

    const std::vector<urma_eid_info_t> &EidList() const noexcept;

private:
    std::string device_name_;
    std::string device_sys_path_;
    urma_device_attr_t attributes_{};
    std::vector<urma_eid_info_t> eid_list_;

private:
    static std::map<std::string, UrmaDevicePtr> ALL_DEVICES;
    static bool LOADED;
    static std::mutex MUTEX;
    static std::map<urma_speed_t, UrmaDeviceBandWidth> URMA_BANDWIDTHS;
};

ALWAYS_INLINE const std::string &UrmaDevice::DeviceName() const noexcept
{
    return device_name_;
}

ALWAYS_INLINE std::string UrmaDevice::DeviceState2Str(urma_port_state_t s)
{
    switch (s) {
        case URMA_PORT_DOWN:
            return "down";
        case URMA_PORT_ACTIVE:
            return "active";
        case URMA_PORT_NOP:
        case URMA_PORT_INIT:
        case URMA_PORT_ARMED:
        case URMA_PORT_ACTIVE_DEFER:
            break;
    }
    return "unknown";
}

ALWAYS_INLINE std::string UrmaDevice::DeviceMTU2Str(urma_mtu_t s)
{
    switch (s) {
        case URMA_MTU_256:
            return "256bytes";
        case URMA_MTU_512:
            return "512bytes";
        case URMA_MTU_1024:
            return "1024bytes";
        case URMA_MTU_2048:
            return "2048bytes";
        case URMA_MTU_4096:
            return "4096bytes";
        case URMA_MTU_8192:
            return "8192bytes";
    }

    return "unknown";
}

ALWAYS_INLINE const std::map<std::string, UrmaDevicePtr> &UrmaDevice::AllDevices() noexcept
{
    return ALL_DEVICES;
}

ALWAYS_INLINE const urma_device_attr_t &UrmaDevice::DeviceAttributes() const noexcept
{
    return attributes_;
}

ALWAYS_INLINE const std::vector<urma_eid_info_t> &UrmaDevice::EidList() const noexcept
{
    return eid_list_;
}

enum UrmaJfcPollingType {
    BUSY_POLLING = 0,
    EVENT_POLLING
};

constexpr uint8_t URMA_TOKEN_POLICY_PLAIN_TEXT = URMA_TOKEN_PLAIN_TEXT;
constexpr uint8_t URMA_JFR_RNR_TIMER_DEFAULT = 19; /* RNR single retransmission time: 2us*2^19 = 1.049s */
constexpr uint8_t URMA_JFS_RNR_RETRY_DEFAULT = 6;
constexpr uint8_t URMA_JFS_ERROR_TIMEOUT = 2;

/**
 * @brief Unique identifier for a remote node
 *
 * A remote node is identified by the triple (EID, process-id, namespace, conn_id).
 * Used as the key in unordered_map for remote segment lookup.
 */
struct IdentifyNode {
    urma_eid_t eid;        /**< URMA endpoint identifier (16 bytes) */
    uint32_t pid;          /**< OS process identifier */
    char ns[NAME_MAX + 1]; /**< Logical namespace for multi-tenancy */
    uint32_t ctx_id;      /**< Context id  */

    IdentifyNode() noexcept : eid({0}), pid(0), ctx_id(0)
    {
        ns[0] = '\0';
    }

    explicit IdentifyNode(urma_eid_t e, uint32_t p, const char *n, uint64_t c = 0) noexcept : eid(e), pid(p), ctx_id(c)
    {
        strncpy(ns, n, NAME_MAX + 1);
        ns[NAME_MAX] = '\0';
    }

    bool operator==(const IdentifyNode &other) const
    {
        return eid.in6.subnet_prefix == other.eid.in6.subnet_prefix &&
               eid.in6.interface_id == other.eid.in6.interface_id && pid == other.pid &&
               strncmp(ns, other.ns, NAME_MAX + 1) == 0 && ctx_id == other.ctx_id;
    }
};

struct UrmaBadPortRecord {
    /* Cross-thread without a shared lock: written by the CQE poller thread (RecordPortError),
     * read/cleared by connect/select threads (IsBadPort). Relaxed is enough: the timestamp is a
     * self-contained selection hint; last_error is diagnostics-only (recovery log). */
    std::atomic<int16_t> last_error{0};
    std::atomic<uint64_t> error_occurred_time{0};
};

/**
 * @brief Hash functor for IdentifyNode
 *
 * Combines hashes of all five fields (subnet_prefix, interface_id, pid, ns, conn_id)
 * using XOR, suitable for use as the hash policy of std::unordered_map.
 */
struct RemoteNodeHash {
    size_t operator()(const IdentifyNode &node) const noexcept
    {
        return std::hash<uint64_t>()(node.eid.in6.subnet_prefix) ^ std::hash<uint64_t>()(node.eid.in6.interface_id) ^
               std::hash<uint32_t>()(node.pid) ^ std::hash<std::string>()(node.ns) ^
               std::hash<uint64_t>()(node.ctx_id);
    }
};

class UrmaContext : public Referable {
public:
    static Result CreateContext(const std::string &devName, uint32_t eidIndex, UrmaContextPtr &out);
    static Result LookupContext(const std::string &devName, uint32_t eidIndex, UrmaContextPtr &out);

    static void ClearAllContexts() noexcept;

    static uint32_t NewJettyId() noexcept;

public:
    UrmaContext(urma_context_t *urmaContext, const UrmaDevicePtr &dev, const urma_eid_info_t &eidInfo,
                urma_token_id_t *tokenId = nullptr)
        : raw_context_(urmaContext),
          token_id_(tokenId),
          device_(dev),
          eid_info_(eidInfo)
    {
        UBS_ASSERT(dev != nullptr);
        OBJ_INC_COUNT(UBS_URMA_CONTEXT);
    }

    ~UrmaContext() override;

    urma_jfc_cfg_t CreateJfcCfg(uint32_t queueDepth, uint64_t userCtx = 0);
    urma_jfs_cfg_t CreateJfsCfg(uint32_t queueDepth, urma_transport_mode_t transMode, uint64_t userCtx = 0,
                                uint8_t priority = UINT8_MAX);
    urma_jfr_cfg_t CreateJfrCfg(uint32_t queueDepth, urma_transport_mode_t transMode, uint32_t tokenValue = 0,
                                uint64_t userCtx = 0);
    urma_jetty_cfg_t CreateJettyCfg(uint64_t userCtx = 0);

    Result CreateJfce(UrmaJfcePtr &out);
    Result CreateJfc(urma_jfc_cfg_t &cfg, UrmaJfcPollingType pollingType, UrmaJfcPtr &out);
    Result CreateJfc(urma_jfc_cfg_t &cfg, UrmaJfcePtr &jfce, UrmaJfcPtr &out);
    Result CreateJfs(urma_jfs_cfg_t &cfg, const UrmaJfcPtr &jfc, UrmaJfsPtr &out);
    Result CreateJfr(urma_jfr_cfg_t &cfg, const UrmaJfcPtr &jfc, UrmaJfrPtr &out);
    Result CreateJetty(urma_jetty_cfg_t &cfg, urma_tp_type_t rtp_ctp_utp, const UrmaJfsPtr &jfs, const UrmaJfrPtr &jfr,
                       UrmaJettyPtr &out);

    /**
     * @brief Create a jfs and a jfr both bound to jfc, then a jetty over them.
     *
     * Centralizes the jfs + jfr + jetty creation sequence shared by UrmaSocket and the
     * agg-poller wakeup channel, so the two paths cannot drift apart.
     *
     * @param jfc          [in] jfc the jfs and jfr are bound to
     * @param jfsDepth     [in] queue depth of the jfs
     * @param jfrDepth     [in] queue depth of the jfr
     * @param transMode    [in] transport mode of the jfs and jfr
     * @param tpType       [in] tp type (rc/rm)
     * @param priority     [in] jetty priority in [0, URMA_MAX_PRIORITY]
     * @param jfs          [out] the created jfs
     * @param jfr          [out] the created jfr
     * @param jetty        [out] the created jetty (also holds jfs/jfr references)
     *
     * @return 0 if successful
     */
    Result CreateJfsJfrJetty(const UrmaJfcPtr &jfc, uint32_t jfsDepth, uint32_t jfrDepth, urma_transport_mode_t transMode,
                             urma_tp_type_t tpType, UrmaJfsPtr &jfs, UrmaJfrPtr &jfr, UrmaJettyPtr &jetty,
                             uint8_t priority = UINT8_MAX);

    const urma_eid_info_t &EidInfo() const noexcept;

    uint32_t Id() const noexcept;

    urma_context_t *Handle() const noexcept;

    urma_token_id_t *TokenId() const noexcept;

    const UrmaDevicePtr &Device() const noexcept;

    const IdentifyNode &GetLocalIdentifyNode() noexcept;

    bool IsBadPort() noexcept;

    void RecordPortError(int16_t errorCode) noexcept;

    void SetAffinity(bool affinity) noexcept
    {
        affinity_ = affinity;
    }

    bool IsAffinity() noexcept
    {
        return affinity_;
    }

private:
    Result InitLocalIdentifyNodeInfo() noexcept;

private:
    urma_context_t *raw_context_{nullptr};
    urma_token_id_t *token_id_{nullptr};
    UrmaDevicePtr device_{nullptr};
    urma_eid_info_t eid_info_{};
    uint32_t context_id_ = UINT16_MAX;
    IdentifyNode local_identify_node_; /* local identify node info */
    UrmaBadPortRecord bad_record_;
    bool affinity_;

private:
    static std::map<std::pair<std::string, uint32_t>, UrmaContextPtr> ALL_CONTEXTS;
    static std::mutex ALL_CONTEXTS_MUTEX;
    static std::atomic<uint32_t> AUTO_INCREASE_JETTY_ID;
    static std::atomic<uint32_t> AUTO_INCREASE_CONTEXT_ID;

    friend class UrmaJetty;
};

ALWAYS_INLINE const urma_eid_info_t &UrmaContext::EidInfo() const noexcept
{
    return eid_info_;
}

ALWAYS_INLINE uint32_t UrmaContext::Id() const noexcept
{
    return context_id_;
}

ALWAYS_INLINE urma_context_t *UrmaContext::Handle() const noexcept
{
    return raw_context_;
}

ALWAYS_INLINE urma_token_id_t *UrmaContext::TokenId() const noexcept
{
    return token_id_;
}

ALWAYS_INLINE const UrmaDevicePtr &UrmaContext::Device() const noexcept
{
    return device_;
}

class UrmaJfce : public Referable {
public:
    explicit UrmaJfce(urma_jfce_t *jfce, const UrmaContextPtr &ctx) noexcept : raw_jfce_(jfce), context_(ctx)
    {
        UBS_ASSERT(jfce != nullptr);
        UBS_ASSERT(ctx != nullptr);
        OBJ_INC_COUNT(UBS_URMA_JFCE);
    }

    ~UrmaJfce() noexcept override;

    /**
     * @param Destroy jfce
     */
    void Destroy() noexcept;

    /**
     * @brief Get the fd for epoll_wait or poll
     *
     * @return real fd if ok, -1 if failed
     */
    int Fd() const noexcept;

    /*
     * @brief Set the fd to non-blocking
     */
    Result SetNonBlocking() noexcept;

    urma_jfce_t *GetRawJfce() noexcept;

private:
    urma_jfce_t *raw_jfce_ = nullptr;
    const UrmaContextPtr &context_;

    friend class UrmaContext;
};

ALWAYS_INLINE int UrmaJfce::Fd() const noexcept
{
    if (UNLIKELY(raw_jfce_ != nullptr)) {
        return raw_jfce_->fd;
    }

    UBS_VLOG_TRACE("Failed to get fd for jfce as raw jfce is null");
    return -1;
}

class UrmaJfc : public Referable {
public:
    UrmaJfc(UrmaJfcPollingType pollingType, urma_jfc_t *jfc, urma_jfce_t *jfce, const UrmaContextPtr &ctx)
        : raw_jfc_(jfc),
          raw_jfce_(jfce),
          polling_type_(pollingType),
          context_(ctx)
    {
        UBS_ASSERT(jfc != nullptr);
        UBS_ASSERT(jfce != nullptr);
        UBS_ASSERT(ctx != nullptr);
        OBJ_INC_COUNT(UBS_URMA_JFC);
    }

    ~UrmaJfc() override;

    void Destroy() noexcept;

    const UrmaContextPtr &Context() const noexcept;
    const UrmaJfcPollingType &PollingType() const noexcept;

    urma_jfc_t *Handle() const noexcept;
    urma_jfce_t *JfceHandle() const noexcept;

    Result EventWait(int timeout_ms) noexcept;
    int Poll(int cr_count, urma_cr_t *jfc) noexcept;
    Result Rearm(bool solicited_only) noexcept;
    void Ack(uint32_t eventCount) noexcept;
    int GetInterruptFd() const noexcept;

private:
    urma_jfc_t *raw_jfc_ = nullptr;         /* raw jfc */
    urma_jfce_t *raw_jfce_ = nullptr;       /* raw jfce */
    const UrmaJfcPollingType polling_type_; /* polling type */
    const UrmaContextPtr context_;          /* hold the reference */

    /* Ack residual jfc events and discard residual completions */
    void DrainEventsBeforeDelete() noexcept;

    friend class UrmaContext;
};

ALWAYS_INLINE const UrmaContextPtr &UrmaJfc::Context() const noexcept
{
    return context_;
}

ALWAYS_INLINE urma_jfc_t *UrmaJfc::Handle() const noexcept
{
    return raw_jfc_;
}

ALWAYS_INLINE urma_jfce_t *UrmaJfc::JfceHandle() const noexcept
{
    return raw_jfce_;
}

ALWAYS_INLINE const UrmaJfcPollingType &UrmaJfc::PollingType() const noexcept
{
    return polling_type_;
}

ALWAYS_INLINE int UrmaJfc::Poll(int cr_count, urma_cr_t *cr) noexcept
{
    return UrmaApi::urma_poll_jfc(raw_jfc_, cr_count, cr);
}

ALWAYS_INLINE Result UrmaJfc::Rearm(bool solicited_only) noexcept
{
    return UrmaApi::urma_rearm_jfc(raw_jfc_, solicited_only);
}

ALWAYS_INLINE Result UrmaJfc::EventWait(int timeout_ms) noexcept
{
    urma_jfc_t *jfc[1]{};
    auto num = UrmaApi::urma_wait_jfc(raw_jfce_, 1, timeout_ms, jfc);
    return num <= 0 ? UBS_ERROR : UBS_OK;
}

ALWAYS_INLINE void UrmaJfc::Ack(uint32_t eventCount) noexcept
{
    UrmaApi::urma_ack_jfc(&raw_jfc_, &eventCount, 1);
}

ALWAYS_INLINE int UrmaJfc::GetInterruptFd() const noexcept
{
    return raw_jfce_ == nullptr ? -1 : raw_jfce_->fd;
}

class UrmaJfs : public Referable {
public:
    UrmaJfs(urma_jfs_t *jfs, const UrmaContextPtr &ctx, const UrmaJfcPtr &jfc) : raw_jfs_(jfs), context_(ctx), jfc_(jfc)
    {
        UBS_ASSERT(jfs != nullptr);
        OBJ_INC_COUNT(UBS_URMA_JFS);
    }

    ~UrmaJfs() override;

    void Destroy() noexcept;

    urma_jfs_t *Handle() const noexcept
    {
        return raw_jfs_;
    }

private:
    urma_jfs_t *raw_jfs_ = nullptr; /* raw jfs */
    const UrmaContextPtr context_;  /* hold the reference */
    const UrmaJfcPtr jfc_;          /* hold the reference */

    friend class UrmaContext;
};

class UrmaJfr : public Referable {
public:
    UrmaJfr(urma_jfr_t *jfr, uint32_t token, const UrmaContextPtr &ctx, const UrmaJfcPtr &jfc)
        : raw_jfr_(jfr),
          context_(ctx),
          jfc_(jfc),
          token_(token)
    {
        UBS_ASSERT(jfr != nullptr);
        OBJ_INC_COUNT(UBS_URMA_JFR);
    }

    ~UrmaJfr() override;

    void Destroy() noexcept;

    urma_jfr_t *Handle() const noexcept;

    uint32_t Token() const noexcept;

private:
    urma_jfr_t *raw_jfr_ = nullptr; /* raw jfr */
    const UrmaContextPtr context_;  /* hold the reference */
    const UrmaJfcPtr jfc_;          /* hold the reference */
    const uint32_t token_;          /* token */

    friend class UrmaContext;
};

ALWAYS_INLINE urma_jfr_t *UrmaJfr::Handle() const noexcept
{
    return raw_jfr_;
}

ALWAYS_INLINE uint32_t UrmaJfr::Token() const noexcept
{
    return token_;
}

class UrmaJetty : public Referable {
public:
    UrmaJetty(urma_tp_type_t rtp_ctp_utp, uint32_t jettyId, urma_jetty_t *jetty, const UrmaContextPtr &ctx,
              const UrmaJfsPtr &jfs, const UrmaJfrPtr &jfr)
        : raw_jetty_(jetty),
          context_(ctx),
          jfs_(jfs),
          jfr_(jfr),
          jetty_id_(jettyId),
          rtp_ctp_utp_(rtp_ctp_utp)
    {
        UBS_ASSERT(jetty != nullptr);

        OBJ_INC_COUNT(UBS_URMA_JETTY);

        UBS_SLOG_DEBUG(*this);
    }

    ~UrmaJetty() override;

    /**
     * @brief Get int jetty id
     */
    uint32_t JettyId() const noexcept;

    /**
     * @brief Get raw jetty id struct
     */
    urma_jetty_id_t RawJettyId() const noexcept;

    /**
     * @brief Get token of jetty from jfr
     */
    uint32_t Token() const noexcept;

    /**
     * @brief Destroy inner raw jetty
     */
    void Destroy() noexcept;

    urma_jetty_t *Handle() const noexcept;

    /**
     * @brief Get the context this physical jetty was created on
     */
    const UrmaContextPtr &Context() const noexcept
    {
        return context_;
    }

    /**
     * @brief Get the jfs the jetty was created over, kept alive by this wrapper
     */
    const UrmaJfsPtr &Jfs() const noexcept
    {
        return jfs_;
    }

    /**
     * @brief Get the jfr the jetty was created over, kept alive by this wrapper
     */
    const UrmaJfrPtr &Jfr() const noexcept
    {
        return jfr_;
    }

    /**
     * @brief Get the raw target jetty was created over
     */
    const urma_target_jetty_t *RawTargetJetty() const noexcept
    {
        return raw_target_jetty_;
    }

    /**
     * @brief Get the transport mode the physical jetty was created with
     *
     * @return the transport mode, 0 (invalid) if the raw jetty is gone
     */
    urma_transport_mode_t TransMode() const noexcept
    {
        return raw_jetty_ != nullptr ? raw_jetty_->jetty_cfg.jfs_cfg.trans_mode
                                     : static_cast<urma_transport_mode_t>(0);
    }

    Result ImportRemoteJetty(urma_jetty_id_t &jettyId, uint32_t &token) noexcept;

    /**
     * @brief Post a send work request to the jetty
     *
     * @param tjetty  [in] target jetty the WRs are sent to, owned by the caller socket
     */
    urma_status_t PostSendWr(urma_jfs_wr_t *wr, urma_jfs_wr_t **bad_wr) noexcept;
    urma_status_t PostSendWr(urma_jfs_wr_t *wr, urma_jfs_wr_t **bad_wr, urma_target_jetty_t *tjetty) noexcept;

    /**
     * @brief Post a receive work request to the jetty
     */
    urma_status_t PostRecvWr(urma_jfr_wr_t *wr, urma_jfr_wr_t **bad_wr) noexcept;

    /**
     * @brief Post a WRITE_IMM send work request with the given rw descriptor and user context
     */
    urma_status_t PostWriteImm(const urma_rw_wr_t &rw, uint64_t user_ctx, uint32_t complete_enable = 0) noexcept;
    urma_status_t PostWriteImm(const urma_rw_wr_t &rw, uint64_t user_ctx, urma_target_jetty_t *tjetty,
                               uint32_t complete_enable = 0) noexcept;
    urma_status_t PostSendImm(const urma_send_wr_t &send_wr, uint64_t user_ctx, urma_target_jetty_t *tjetty,
                              uint32_t complete_enable = 0) noexcept;
    urma_status_t PostSendImm(const urma_send_wr_t &send_wr, uint64_t user_ctx, uint32_t complete_enable = 0) noexcept;

    friend std::ostream &operator<<(std::ostream &os, const UrmaJetty &o);

private:
    urma_jetty_t *raw_jetty_ = nullptr;               /* raw jetty */
    urma_target_jetty_t *raw_target_jetty_ = nullptr; /* imported jetty */
    const UrmaContextPtr context_;                    /* hold the reference */
    const UrmaJfsPtr jfs_;                            /* hold the reference */
    const UrmaJfrPtr jfr_;                            /* hold the reference */
    const uint32_t jetty_id_;                         /* generated jetty id */
    const urma_tp_type_t rtp_ctp_utp_;                /* tp type */

    friend class UrmaContext;
};

ALWAYS_INLINE uint32_t UrmaJetty::JettyId() const noexcept
{
    return jetty_id_;
}

ALWAYS_INLINE urma_jetty_id_t UrmaJetty::RawJettyId() const noexcept
{
    urma_jetty_id_t tmp{};

    if (LIKELY(raw_jetty_ != nullptr)) {
        tmp = raw_jetty_->jetty_id;
    }

    return tmp;
}

ALWAYS_INLINE uint32_t UrmaJetty::Token() const noexcept
{
    uint32_t tmp = 0;
    if (LIKELY(jfr_ != nullptr)) {
        tmp = jfr_->Token();
    }

    return tmp;
}

ALWAYS_INLINE urma_jetty_t *UrmaJetty::Handle() const noexcept
{
    return raw_jetty_;
}

ALWAYS_INLINE urma_status_t UrmaJetty::PostSendWr(urma_jfs_wr_t *wr, urma_jfs_wr_t **bad_wr) noexcept
{
    return PostSendWr(wr, bad_wr, raw_target_jetty_);
}

ALWAYS_INLINE urma_status_t UrmaJetty::PostSendWr(urma_jfs_wr_t *wr, urma_jfs_wr_t **bad_wr,
                                                  urma_target_jetty_t *tjetty) noexcept
{
    auto pos = wr;
    while (pos != nullptr) {
        pos->tjetty = tjetty;
        pos = pos->next;
    }
    auto ret = UrmaApi::urma_post_jetty_send_wr(raw_jetty_, wr, bad_wr);
    if (UNLIKELY(ret != URMA_SUCCESS)) {
        errno = UrmaErrnoConverter::Convert(ret, UrmaApiGroup::UAG_DATA_PATH);
    }
    return ret;
}

ALWAYS_INLINE urma_status_t UrmaJetty::PostRecvWr(urma_jfr_wr_t *wr, urma_jfr_wr_t **bad_wr) noexcept
{
    auto ret = UrmaApi::urma_post_jetty_recv_wr(raw_jetty_, wr, bad_wr);
    if (UNLIKELY(ret != URMA_SUCCESS)) {
        errno = UrmaErrnoConverter::Convert(ret, UrmaApiGroup::UAG_DATA_PATH);
    }
    return ret;
}

ALWAYS_INLINE urma_status_t UrmaJetty::PostWriteImm(const urma_rw_wr_t &rw, uint64_t user_ctx,
                                                    uint32_t complete_enable) noexcept
{
    return PostWriteImm(rw, user_ctx, raw_target_jetty_, complete_enable);
}

ALWAYS_INLINE urma_status_t UrmaJetty::PostWriteImm(const urma_rw_wr_t &rw, uint64_t user_ctx,
                                                    urma_target_jetty_t *tjetty, uint32_t complete_enable) noexcept
{
    urma_jfs_wr_t wr = {};
    wr.opcode = URMA_OPC_WRITE_IMM;
    wr.tjetty = tjetty;
    wr.user_ctx = user_ctx;
    wr.rw = rw;
    wr.next = nullptr;
    wr.flag.bs.comp_order = 1;
    wr.flag.bs.complete_enable = complete_enable;
    wr.flag.bs.inline_flag = 0;

    urma_jfs_wr_t *bad_wr = nullptr;
    return PostSendWr(&wr, &bad_wr, tjetty);
}

ALWAYS_INLINE urma_status_t UrmaJetty::PostSendImm(const urma_send_wr_t &send_wr, uint64_t user_ctx,
                                                   uint32_t complete_enable) noexcept
{
    return PostSendImm(send_wr, user_ctx, raw_target_jetty_, complete_enable);
}

ALWAYS_INLINE urma_status_t UrmaJetty::PostSendImm(const urma_send_wr_t &send_wr, uint64_t user_ctx,
                                                   urma_target_jetty_t *tjetty, uint32_t complete_enable) noexcept
{
    urma_jfs_wr_t wr = {};
    wr.opcode = URMA_OPC_SEND_IMM;
    wr.tjetty = tjetty == nullptr ? raw_target_jetty_ : tjetty;
    wr.user_ctx = user_ctx;
    wr.send = send_wr;
    wr.next = nullptr;
    wr.flag.bs.comp_order = 1;
    wr.flag.bs.complete_enable = complete_enable;
    wr.flag.bs.inline_flag = 0;

    urma_jfs_wr_t *bad_wr = nullptr;
    return PostSendWr(&wr, &bad_wr, tjetty);
}

std::ostream &operator<<(std::ostream &os, const urma_eid_t &o);
std::ostream &operator<<(std::ostream &os, const urma_jetty_id_t &o);
std::ostream &operator<<(std::ostream &os, const urma_jfc_cfg_t &o);
std::ostream &operator<<(std::ostream &os, const urma_jfr_cfg_t &o);
std::ostream &operator<<(std::ostream &os, const urma_jfs_cfg_t &o);
std::ostream &operator<<(std::ostream &os, const urma_jetty_cfg_t &o);
std::ostream &operator<<(std::ostream &os, const urma_jetty_t &o);

class UrmaSegment : public Referable {};
} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_WRAPPER_H

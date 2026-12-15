/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
 
 * ubs-hcom is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *      http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */
#ifdef RDMA_BUILD_ENABLED
#include "rdma_composed_endpoint.h"
namespace ock {
namespace hcom {
RResult RDMAAsyncEndPoint::Create(const std::string &name, RDMAWorker *worker, RDMAAsyncEndPoint *&ep)
{
    if (worker == nullptr || name.empty()) {
        return RR_PARAM_INVALID;
    }

    RDMAQp *tmpQP = nullptr;
    RResult result = worker->CreateQP(tmpQP);
    if (result != RR_OK) {
        return result;
    }

    auto tmpEP = new (std::nothrow) RDMAAsyncEndPoint(name, worker, tmpQP);
    if (tmpEP == nullptr) {
        delete tmpQP;
        NN_LOG_ERROR("Failed to create RDMAAsyncEndPoint, probably out of memory");
        return RR_NEW_OBJECT_FAILED;
    }

    tmpQP->Name(name);
    ep = tmpEP;
    return RR_OK;
}

RResult RDMAAsyncEndPoint::CreateHbQp()
{
    if (mHbQp != nullptr) {
        return RR_OK;
    }

    if (NN_UNLIKELY(mWorker == nullptr)) {
        return RR_PARAM_INVALID;
    }

    RDMAQp *tmpHbQp = nullptr;
    RResult result = mWorker->CreateHbQp(tmpHbQp);
    if (result != RR_OK) {
        NN_LOG_WARN("Failed to create dedicated heartbeat qp for ep " << mName << ", result " << result);
        return result;
    }
    if (tmpHbQp == nullptr) {
        // dedicated heartbeat qp is not enabled, heartbeat goes through the normal qp
        return RR_OK;
    }

    if ((result = tmpHbQp->Initialize()) != RR_OK) {
        NN_LOG_WARN("Failed to initialize dedicated heartbeat qp for ep " << mName << ", result " << result);
        delete tmpHbQp;
        return result;
    }

    tmpHbQp->Name(mName);
    mHbQp = tmpHbQp;
    mHbQp->IncreaseRef();
    NN_LOG_INFO("Dedicated heartbeat qp created for ep " << mName << ", qpn " << mHbQp->QpNum());
    return RR_OK;
}

RResult RDMAAsyncEndPoint::GetHbExchangeInfo(RDMAQpExchangeInfo &info)
{
    info = RDMAQpExchangeInfo{};
    if (mHbQp == nullptr) {
        // qpn is 0, it tells peer that dedicated heartbeat is not used
        return RR_OK;
    }

    return mHbQp->GetExchangeInfo(info);
}

void RDMAAsyncEndPoint::DropHbQp()
{
    if (mHbQp == nullptr) {
        return;
    }

    mHbQp->DecreaseRef();
    mHbQp = nullptr;
}

RResult RDMAAsyncEndPoint::ChangeHbToReady(RDMAQpExchangeInfo peerInfo)
{
    if (mHbQp == nullptr) {
        return RR_OK;
    }

    if (NN_UNLIKELY(peerInfo.qpn == NN_NO0)) {
        // peer has no dedicated heartbeat qp, drop the local one so that heartbeat falls back
        NN_LOG_WARN("Peer of ep " << mName << " has no dedicated heartbeat qp, fall back to the normal qp");
        DropHbQp();
        return RR_OK;
    }

    auto result = mHbQp->ChangeToReady(peerInfo);
    if (result != RR_OK) {
        // a half ready qp can not carry heartbeat, drop it so that heartbeat falls back to the normal qp.
        // the peer already knows the qpn of this qp, so the caller must tell peer to fall back as well,
        // otherwise peer keeps sending heartbeat to a qp which does not exist anymore
        NN_LOG_WARN("Failed to change dedicated heartbeat qp of ep " << mName << " to ready, result " << result
                                                                     << ", fall back to the normal qp");
        DropHbQp();
        return result;
    }
    return RR_OK;
}

RResult RDMASyncEndpoint::Create(const std::string &name, RDMAContext *ctx, RDMAPollingMode pollMode,
                                 uint32_t rdmaOpCtxPoolSize, const QpOptions &options, RDMASyncEndpoint *&ep)
{
    if (ctx == nullptr || name.empty()) {
        return RR_PARAM_INVALID;
    }

    auto tmpCQ = new (std::nothrow) RDMACq(name, ctx, pollMode == EVENT_POLLING);
    if (tmpCQ == nullptr) {
        NN_LOG_ERROR("Failed to create RDMACq, probably out of memory");
        return RR_NEW_OBJECT_FAILED;
    }

    auto tmpQP = new (std::nothrow) RDMAQp(name, RDMAQp::NewId(), ctx, tmpCQ, options);
    if (tmpQP == nullptr) {
        NN_LOG_ERROR("Failed to create RDMAQp, probably out of memory");
        delete tmpCQ;
        return RR_NEW_OBJECT_FAILED;
    }

    auto tmpEP = new (std::nothrow) RDMASyncEndpoint(name, ctx, pollMode, tmpCQ, tmpQP, rdmaOpCtxPoolSize);
    if (tmpEP == nullptr) {
        NN_LOG_ERROR("Failed to create RDMASyncClientEndPoint, probably out of memory");
        delete tmpCQ;
        delete tmpQP;
        return RR_NEW_OBJECT_FAILED;
    }

    ep = tmpEP;
    return RR_OK;
}
} // namespace hcom
} // namespace ock
#endif

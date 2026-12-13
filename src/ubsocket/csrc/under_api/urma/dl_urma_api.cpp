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
#include "dl_urma_api.h"

#ifdef URMA_LINK_BACKEND_ENABLED
/* 部分 urma 版本的公开头文件 urma_api.h 未声明 perf 接口，但 liburma.so 导出这些符号
 * （dlopen 模式通过 dlsym 按名加载，因此不依赖头文件声明）。link 模式在编译期绑定
 * ::urma_* 符号，需在此补充声明；签名与 UrmaApi 的 *_api 函数指针类型保持一致。 */
extern "C" {
urma_status_t urma_get_perf_info(char *perf_buf, uint32_t *length);
urma_status_t urma_start_perf(void);
urma_status_t urma_stop_perf(void);
}
#endif

namespace ock {
namespace ubs {
#ifdef URMA_LINK_BACKEND_ENABLED
#define URMA_API_DEFINE(__api_name) DL_API_LINK_DEFINE(UrmaApi, __api_name)
#else
#define URMA_API_DEFINE(__api_name) DL_API_DEFINE(UrmaApi, __api_name)
#endif

std::mutex UrmaApi::LOAD_MUTEX;
bool UrmaApi::LOADED = false;

URMA_API_DEFINE(urma_init);
URMA_API_DEFINE(urma_uninit);
URMA_API_DEFINE(urma_get_device_list);
URMA_API_DEFINE(urma_free_device_list);
URMA_API_DEFINE(urma_get_eid_list);
URMA_API_DEFINE(urma_free_eid_list);
URMA_API_DEFINE(urma_get_device_by_name);
URMA_API_DEFINE(urma_get_device_by_eid);
URMA_API_DEFINE(urma_query_device);
URMA_API_DEFINE(urma_create_context);
URMA_API_DEFINE(urma_delete_context);
URMA_API_DEFINE(urma_set_context_opt);

URMA_API_DEFINE(urma_create_jfc);
URMA_API_DEFINE(urma_modify_jfc);
URMA_API_DEFINE(urma_delete_jfc);
URMA_API_DEFINE(urma_alloc_jfc);
URMA_API_DEFINE(urma_set_jfc_opt);
URMA_API_DEFINE(urma_active_jfc);
URMA_API_DEFINE(urma_get_jfc_opt);
URMA_API_DEFINE(urma_deactive_jfc);
URMA_API_DEFINE(urma_free_jfc);
URMA_API_DEFINE(urma_delete_jfc_batch);

URMA_API_DEFINE(urma_create_jfs);
URMA_API_DEFINE(urma_modify_jfs);
URMA_API_DEFINE(urma_query_jfs);
URMA_API_DEFINE(urma_delete_jfs);
URMA_API_DEFINE(urma_delete_jfs_batch);
URMA_API_DEFINE(urma_flush_jfs);
URMA_API_DEFINE(urma_alloc_jfs);
URMA_API_DEFINE(urma_set_jfs_opt);
URMA_API_DEFINE(urma_active_jfs);
URMA_API_DEFINE(urma_get_jfs_opt);
URMA_API_DEFINE(urma_deactive_jfs);
URMA_API_DEFINE(urma_free_jfs);

URMA_API_DEFINE(urma_create_jfr);
URMA_API_DEFINE(urma_modify_jfr);
URMA_API_DEFINE(urma_query_jfr);
URMA_API_DEFINE(urma_delete_jfr);
URMA_API_DEFINE(urma_delete_jfr_batch);
URMA_API_DEFINE(urma_import_jfr);
URMA_API_DEFINE(urma_import_jfr_ex);
URMA_API_DEFINE(urma_unimport_jfr);
URMA_API_DEFINE(urma_advise_jfr);
URMA_API_DEFINE(urma_advise_jfr_async);
URMA_API_DEFINE(urma_unadvise_jfr);
URMA_API_DEFINE(urma_alloc_jfr);
URMA_API_DEFINE(urma_set_jfr_opt);
URMA_API_DEFINE(urma_active_jfr);
URMA_API_DEFINE(urma_get_jfr_opt);
URMA_API_DEFINE(urma_deactive_jfr);
URMA_API_DEFINE(urma_free_jfr);

URMA_API_DEFINE(urma_create_jetty);
URMA_API_DEFINE(urma_modify_jetty);
URMA_API_DEFINE(urma_query_jetty);
URMA_API_DEFINE(urma_delete_jetty);
URMA_API_DEFINE(urma_delete_jetty_batch);
URMA_API_DEFINE(urma_import_jetty);
URMA_API_DEFINE(urma_import_jetty_ex);
URMA_API_DEFINE(urma_unimport_jetty);
URMA_API_DEFINE(urma_advise_jetty);
URMA_API_DEFINE(urma_unadvise_jetty);
URMA_API_DEFINE(urma_bind_jetty);
URMA_API_DEFINE(urma_bind_jetty_ex);
URMA_API_DEFINE(urma_unbind_jetty);
URMA_API_DEFINE(urma_flush_jetty);
URMA_API_DEFINE(urma_import_jetty_async);
URMA_API_DEFINE(urma_unimport_jetty_async);
URMA_API_DEFINE(urma_bind_jetty_async);
URMA_API_DEFINE(urma_unbind_jetty_async);
URMA_API_DEFINE(urma_create_notifier);
URMA_API_DEFINE(urma_delete_notifier);
URMA_API_DEFINE(urma_alloc_jetty);
URMA_API_DEFINE(urma_set_jetty_opt);
URMA_API_DEFINE(urma_active_jetty);
URMA_API_DEFINE(urma_get_jetty_opt);
URMA_API_DEFINE(urma_deactive_jetty);
URMA_API_DEFINE(urma_free_jetty);
URMA_API_DEFINE(urma_wait_notify);
URMA_API_DEFINE(urma_ack_notify);

URMA_API_DEFINE(urma_create_jetty_grp);
URMA_API_DEFINE(urma_delete_jetty_grp);

URMA_API_DEFINE(urma_create_jfce);
URMA_API_DEFINE(urma_delete_jfce);
URMA_API_DEFINE(urma_get_async_event);
URMA_API_DEFINE(urma_ack_async_event);
URMA_API_DEFINE(urma_alloc_token_id);
URMA_API_DEFINE(urma_alloc_token_id_ex);
URMA_API_DEFINE(urma_free_token_id);

URMA_API_DEFINE(urma_register_seg);
URMA_API_DEFINE(urma_unregister_seg);
URMA_API_DEFINE(urma_import_seg);
URMA_API_DEFINE(urma_unimport_seg);

URMA_API_DEFINE(urma_post_jfs_wr);
URMA_API_DEFINE(urma_post_jfr_wr);
URMA_API_DEFINE(urma_post_jetty_send_wr);
URMA_API_DEFINE(urma_post_jetty_recv_wr);

URMA_API_DEFINE(urma_write);
URMA_API_DEFINE(urma_read);
URMA_API_DEFINE(urma_send);
URMA_API_DEFINE(urma_recv);

URMA_API_DEFINE(urma_poll_jfc);
URMA_API_DEFINE(urma_rearm_jfc);
URMA_API_DEFINE(urma_wait_jfc);
URMA_API_DEFINE(urma_ack_jfc);

URMA_API_DEFINE(urma_get_uasid);
URMA_API_DEFINE(urma_user_ctl);

URMA_API_DEFINE(urma_register_log_func);
URMA_API_DEFINE(urma_unregister_log_func);
URMA_API_DEFINE(urma_log_get_level);
URMA_API_DEFINE(urma_log_set_level);
URMA_API_DEFINE(urma_log_get_thread_tag);
URMA_API_DEFINE(urma_log_set_thread_tag);

URMA_API_DEFINE(urma_get_tpn);
URMA_API_DEFINE(urma_get_net_addr_list);
URMA_API_DEFINE(urma_free_net_addr_list);
URMA_API_DEFINE(urma_modify_tp);
URMA_API_DEFINE(urma_get_tp_list);
URMA_API_DEFINE(urma_set_tp_attr);
URMA_API_DEFINE(urma_get_tp_attr);
URMA_API_DEFINE(urma_get_eid_by_ip);
URMA_API_DEFINE(urma_get_ip_by_eid);
URMA_API_DEFINE(urma_get_smac);
URMA_API_DEFINE(urma_get_dmac);
URMA_API_DEFINE(urma_get_perf_info);
URMA_API_DEFINE(urma_start_perf);
URMA_API_DEFINE(urma_stop_perf);

Result UrmaApi::Load() noexcept
{
    std::lock_guard<std::mutex> guard(LOAD_MUTEX);
    if (LOADED) {
        return UBS_OK;
    }

#ifdef URMA_LINK_BACKEND_ENABLED
    /* link 模式：liburma.so / liburma-udma.so 已在构建期链接，无需 dlopen */
    LOADED = true;
    return UBS_OK;
#else
    /* step0: preload liburma-udma.so via standard ld.so search so that when
       liburma.so's internal init dlopens it by absolute path, ld.so reuses
       the already-loaded handle (SONAME dedup) instead of opening the file.
       Intentionally never dlclosed: the held refcount pins it resident,
       matching the RTLD_NODELETE lifetime of liburma.so below. */
    if (dlopen("liburma-udma.so", RTLD_NOW | RTLD_GLOBAL) == nullptr) {
        UBS_VLOG_WARN("Preload liburma-udma failed, error: %s", dlerror());
    }

    /* step1: open library file */
    void *handle = dlopen("liburma.so", RTLD_NOW | RTLD_NODELETE | RTLD_GLOBAL);
    if (handle == nullptr) {
        UBS_VLOG_ERR("Open liburma failed, error: %s", dlerror());
        return UBS_DL_OPEN_LIB_FAILED;
    }

    /* step2: load functions */
    DL_API_LOAD(urma_init);
    DL_API_LOAD(urma_uninit);
    DL_API_LOAD(urma_get_device_list);
    DL_API_LOAD(urma_free_device_list);
    DL_API_LOAD(urma_get_eid_list);
    DL_API_LOAD(urma_free_eid_list);
    DL_API_LOAD(urma_get_device_by_name);
    DL_API_LOAD(urma_get_device_by_eid);
    DL_API_LOAD(urma_query_device);
    DL_API_LOAD(urma_create_context);
    DL_API_LOAD(urma_delete_context);
    DL_API_LOAD(urma_set_context_opt);

    DL_API_LOAD(urma_create_jfc);
    DL_API_LOAD(urma_modify_jfc);
    DL_API_LOAD(urma_delete_jfc);
    DL_API_LOAD(urma_alloc_jfc);
    DL_API_LOAD(urma_set_jfc_opt);
    DL_API_LOAD(urma_active_jfc);
    DL_API_LOAD(urma_get_jfc_opt);
    DL_API_LOAD(urma_deactive_jfc);
    DL_API_LOAD(urma_free_jfc);
    DL_API_LOAD(urma_delete_jfc_batch);

    DL_API_LOAD(urma_create_jfs);
    DL_API_LOAD(urma_modify_jfs);
    DL_API_LOAD(urma_query_jfs);
    DL_API_LOAD(urma_delete_jfs);
    DL_API_LOAD(urma_delete_jfs_batch);
    DL_API_LOAD(urma_flush_jfs);
    DL_API_LOAD(urma_alloc_jfs);
    DL_API_LOAD(urma_set_jfs_opt);
    DL_API_LOAD(urma_active_jfs);
    DL_API_LOAD(urma_get_jfs_opt);
    DL_API_LOAD(urma_deactive_jfs);
    DL_API_LOAD(urma_free_jfs);

    DL_API_LOAD(urma_create_jfr);
    DL_API_LOAD(urma_modify_jfr);
    DL_API_LOAD(urma_query_jfr);
    DL_API_LOAD(urma_delete_jfr);
    DL_API_LOAD(urma_delete_jfr_batch);
    DL_API_LOAD(urma_import_jfr);
    DL_API_LOAD(urma_import_jfr_ex);
    DL_API_LOAD(urma_unimport_jfr);
    DL_API_LOAD(urma_advise_jfr);
    DL_API_LOAD(urma_advise_jfr_async);
    DL_API_LOAD(urma_unadvise_jfr);
    DL_API_LOAD(urma_alloc_jfr);
    DL_API_LOAD(urma_set_jfr_opt);
    DL_API_LOAD(urma_active_jfr);
    DL_API_LOAD(urma_get_jfr_opt);
    DL_API_LOAD(urma_deactive_jfr);
    DL_API_LOAD(urma_free_jfr);

    DL_API_LOAD(urma_create_jetty);
    DL_API_LOAD(urma_modify_jetty);
    DL_API_LOAD(urma_query_jetty);
    DL_API_LOAD(urma_delete_jetty);
    DL_API_LOAD(urma_delete_jetty_batch);
    DL_API_LOAD(urma_import_jetty);
    DL_API_LOAD(urma_import_jetty_ex);
    DL_API_LOAD(urma_unimport_jetty);
    DL_API_LOAD(urma_advise_jetty);
    DL_API_LOAD(urma_unadvise_jetty);
    DL_API_LOAD(urma_bind_jetty);
    DL_API_LOAD(urma_bind_jetty_ex);
    DL_API_LOAD(urma_unbind_jetty);
    DL_API_LOAD(urma_flush_jetty);
    DL_API_LOAD(urma_import_jetty_async);
    DL_API_LOAD(urma_unimport_jetty_async);
    DL_API_LOAD(urma_bind_jetty_async);
    DL_API_LOAD(urma_unbind_jetty_async);
    DL_API_LOAD(urma_create_notifier);
    DL_API_LOAD(urma_delete_notifier);
    DL_API_LOAD(urma_alloc_jetty);
    DL_API_LOAD(urma_set_jetty_opt);
    DL_API_LOAD(urma_active_jetty);
    DL_API_LOAD(urma_get_jetty_opt);
    DL_API_LOAD(urma_deactive_jetty);
    DL_API_LOAD(urma_free_jetty);
    DL_API_LOAD(urma_wait_notify);
    DL_API_LOAD(urma_ack_notify);

    DL_API_LOAD(urma_create_jetty_grp);
    DL_API_LOAD(urma_delete_jetty_grp);

    DL_API_LOAD(urma_create_jfce);
    DL_API_LOAD(urma_delete_jfce);
    DL_API_LOAD(urma_get_async_event);
    DL_API_LOAD(urma_ack_async_event);
    DL_API_LOAD(urma_alloc_token_id);
    DL_API_LOAD(urma_alloc_token_id_ex);
    DL_API_LOAD(urma_free_token_id);

    DL_API_LOAD(urma_register_seg);
    DL_API_LOAD(urma_unregister_seg);
    DL_API_LOAD(urma_import_seg);
    DL_API_LOAD(urma_unimport_seg);

    DL_API_LOAD(urma_post_jfs_wr);
    DL_API_LOAD(urma_post_jfr_wr);
    DL_API_LOAD(urma_post_jetty_send_wr);
    DL_API_LOAD(urma_post_jetty_recv_wr);

    DL_API_LOAD(urma_write);
    DL_API_LOAD(urma_read);
    DL_API_LOAD(urma_send);
    DL_API_LOAD(urma_recv);

    DL_API_LOAD(urma_poll_jfc);
    DL_API_LOAD(urma_rearm_jfc);
    DL_API_LOAD(urma_wait_jfc);
    DL_API_LOAD(urma_ack_jfc);

    DL_API_LOAD(urma_get_uasid);
    DL_API_LOAD(urma_user_ctl);

    DL_API_LOAD(urma_register_log_func);
    DL_API_LOAD(urma_unregister_log_func);
    DL_API_LOAD(urma_log_get_level);
    DL_API_LOAD(urma_log_set_level);
    DL_API_LOAD(urma_log_get_thread_tag);
    DL_API_LOAD(urma_log_set_thread_tag);

    DL_API_LOAD(urma_get_tpn);
    DL_API_LOAD(urma_get_net_addr_list);
    DL_API_LOAD(urma_free_net_addr_list);
    DL_API_LOAD(urma_modify_tp);
    DL_API_LOAD(urma_get_tp_list);
    DL_API_LOAD(urma_set_tp_attr);
    DL_API_LOAD(urma_get_tp_attr);
    DL_API_LOAD(urma_get_eid_by_ip);
    DL_API_LOAD(urma_get_ip_by_eid);
    DL_API_LOAD(urma_get_smac);
    DL_API_LOAD(urma_get_dmac);
    DL_API_LOAD(urma_get_perf_info);
    DL_API_LOAD(urma_start_perf);
    DL_API_LOAD(urma_stop_perf);

    /* step3: close handle */
    dlclose(handle);

    /* step4: set loaded */
    LOADED = true;
    return UBS_OK;
#endif
}

void UrmaApi::UnLoad() noexcept
{
    std::lock_guard<std::mutex> guard(LOAD_MUTEX);
    if (!LOADED) {
        return;
    }

    UnLoadInner();
    LOADED = false;
}

void UrmaApi::UnLoadInner() noexcept
{
#ifndef URMA_LINK_BACKEND_ENABLED
    DL_API_SET_NULL(urma_init);
    DL_API_SET_NULL(urma_uninit);
    DL_API_SET_NULL(urma_get_device_list);
    DL_API_SET_NULL(urma_free_device_list);
    DL_API_SET_NULL(urma_get_eid_list);
    DL_API_SET_NULL(urma_free_eid_list);
    DL_API_SET_NULL(urma_get_device_by_name);
    DL_API_SET_NULL(urma_get_device_by_eid);
    DL_API_SET_NULL(urma_query_device);
    DL_API_SET_NULL(urma_create_context);
    DL_API_SET_NULL(urma_delete_context);
    DL_API_SET_NULL(urma_set_context_opt);

    DL_API_SET_NULL(urma_create_jfc);
    DL_API_SET_NULL(urma_modify_jfc);
    DL_API_SET_NULL(urma_delete_jfc);
    DL_API_SET_NULL(urma_alloc_jfc);
    DL_API_SET_NULL(urma_set_jfc_opt);
    DL_API_SET_NULL(urma_active_jfc);
    DL_API_SET_NULL(urma_get_jfc_opt);
    DL_API_SET_NULL(urma_deactive_jfc);
    DL_API_SET_NULL(urma_free_jfc);
    DL_API_SET_NULL(urma_delete_jfc_batch);

    DL_API_SET_NULL(urma_create_jfs);
    DL_API_SET_NULL(urma_modify_jfs);
    DL_API_SET_NULL(urma_query_jfs);
    DL_API_SET_NULL(urma_delete_jfs);
    DL_API_SET_NULL(urma_delete_jfs_batch);
    DL_API_SET_NULL(urma_flush_jfs);
    DL_API_SET_NULL(urma_alloc_jfs);
    DL_API_SET_NULL(urma_set_jfs_opt);
    DL_API_SET_NULL(urma_active_jfs);
    DL_API_SET_NULL(urma_get_jfs_opt);
    DL_API_SET_NULL(urma_deactive_jfs);
    DL_API_SET_NULL(urma_free_jfs);

    DL_API_SET_NULL(urma_create_jfr);
    DL_API_SET_NULL(urma_modify_jfr);
    DL_API_SET_NULL(urma_query_jfr);
    DL_API_SET_NULL(urma_delete_jfr);
    DL_API_SET_NULL(urma_delete_jfr_batch);
    DL_API_SET_NULL(urma_import_jfr);
    DL_API_SET_NULL(urma_import_jfr_ex);
    DL_API_SET_NULL(urma_unimport_jfr);
    DL_API_SET_NULL(urma_advise_jfr);
    DL_API_SET_NULL(urma_advise_jfr_async);
    DL_API_SET_NULL(urma_unadvise_jfr);
    DL_API_SET_NULL(urma_alloc_jfr);
    DL_API_SET_NULL(urma_set_jfr_opt);
    DL_API_SET_NULL(urma_active_jfr);
    DL_API_SET_NULL(urma_get_jfr_opt);
    DL_API_SET_NULL(urma_deactive_jfr);
    DL_API_SET_NULL(urma_free_jfr);

    DL_API_SET_NULL(urma_create_jetty);
    DL_API_SET_NULL(urma_modify_jetty);
    DL_API_SET_NULL(urma_query_jetty);
    DL_API_SET_NULL(urma_delete_jetty);
    DL_API_SET_NULL(urma_delete_jetty_batch);
    DL_API_SET_NULL(urma_import_jetty);
    DL_API_SET_NULL(urma_import_jetty_ex);
    DL_API_SET_NULL(urma_unimport_jetty);
    DL_API_SET_NULL(urma_advise_jetty);
    DL_API_SET_NULL(urma_unadvise_jetty);
    DL_API_SET_NULL(urma_bind_jetty);
    DL_API_SET_NULL(urma_bind_jetty_ex);
    DL_API_SET_NULL(urma_unbind_jetty);
    DL_API_SET_NULL(urma_flush_jetty);
    DL_API_SET_NULL(urma_import_jetty_async);
    DL_API_SET_NULL(urma_unimport_jetty_async);
    DL_API_SET_NULL(urma_bind_jetty_async);
    DL_API_SET_NULL(urma_unbind_jetty_async);
    DL_API_SET_NULL(urma_create_notifier);
    DL_API_SET_NULL(urma_delete_notifier);
    DL_API_SET_NULL(urma_alloc_jetty);
    DL_API_SET_NULL(urma_set_jetty_opt);
    DL_API_SET_NULL(urma_active_jetty);
    DL_API_SET_NULL(urma_get_jetty_opt);
    DL_API_SET_NULL(urma_deactive_jetty);
    DL_API_SET_NULL(urma_free_jetty);
    DL_API_SET_NULL(urma_wait_notify);
    DL_API_SET_NULL(urma_ack_notify);

    DL_API_SET_NULL(urma_create_jetty_grp);
    DL_API_SET_NULL(urma_delete_jetty_grp);

    DL_API_SET_NULL(urma_create_jfce);
    DL_API_SET_NULL(urma_delete_jfce);
    DL_API_SET_NULL(urma_get_async_event);
    DL_API_SET_NULL(urma_ack_async_event);
    DL_API_SET_NULL(urma_alloc_token_id);
    DL_API_SET_NULL(urma_alloc_token_id_ex);
    DL_API_SET_NULL(urma_free_token_id);

    DL_API_SET_NULL(urma_register_seg);
    DL_API_SET_NULL(urma_unregister_seg);
    DL_API_SET_NULL(urma_import_seg);
    DL_API_SET_NULL(urma_unimport_seg);

    DL_API_SET_NULL(urma_post_jfs_wr);
    DL_API_SET_NULL(urma_post_jfr_wr);
    DL_API_SET_NULL(urma_post_jetty_send_wr);
    DL_API_SET_NULL(urma_post_jetty_recv_wr);

    DL_API_SET_NULL(urma_write);
    DL_API_SET_NULL(urma_read);
    DL_API_SET_NULL(urma_send);
    DL_API_SET_NULL(urma_recv);

    DL_API_SET_NULL(urma_poll_jfc);
    DL_API_SET_NULL(urma_rearm_jfc);
    DL_API_SET_NULL(urma_wait_jfc);
    DL_API_SET_NULL(urma_ack_jfc);

    DL_API_SET_NULL(urma_get_uasid);
    DL_API_SET_NULL(urma_user_ctl);

    DL_API_SET_NULL(urma_register_log_func);
    DL_API_SET_NULL(urma_unregister_log_func);
    DL_API_SET_NULL(urma_log_get_level);
    DL_API_SET_NULL(urma_log_set_level);
    DL_API_SET_NULL(urma_log_get_thread_tag);
    DL_API_SET_NULL(urma_log_set_thread_tag);

    DL_API_SET_NULL(urma_get_tpn);
    DL_API_SET_NULL(urma_get_net_addr_list);
    DL_API_SET_NULL(urma_free_net_addr_list);
    DL_API_SET_NULL(urma_modify_tp);
    DL_API_SET_NULL(urma_get_tp_list);
    DL_API_SET_NULL(urma_set_tp_attr);
    DL_API_SET_NULL(urma_get_tp_attr);
    DL_API_SET_NULL(urma_get_eid_by_ip);
    DL_API_SET_NULL(urma_get_ip_by_eid);
    DL_API_SET_NULL(urma_get_smac);
    DL_API_SET_NULL(urma_get_dmac);
    DL_API_SET_NULL(urma_get_perf_info);
    DL_API_SET_NULL(urma_start_perf);
    DL_API_SET_NULL(urma_stop_perf);
#endif
}

} // namespace ubs
} // namespace ock

#undef URMA_API_DEFINE

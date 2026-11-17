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
#ifndef UBS_COMM_GOLDEN_CMD_H
#define UBS_COMM_GOLDEN_CMD_H

#include "golden_cmd_parser.h"
#include "golden_common.h"
#include "golden_func.h"

namespace golden {
/******************************/
/* sub command base           */
/******************************/
class SubCommand {
public:
    SubCommand(const std::string &name, const ParamMap &params) : name_(name), params_(params) {}

    const std::string &Name() const noexcept
    {
        return name_;
    }

    /* Lifecycle entry implemented by the base class; subcommands may only override the Do* stages. */
    virtual int Execute() noexcept final;

protected:
    virtual void SetRules() noexcept {}

    virtual int DoPrintHelp() noexcept;

    virtual int DoParamByRule() noexcept;

protected:
    virtual int DoInitialize() noexcept = 0;

    virtual int DoExecute() noexcept = 0;

    int InitUbsocket(const std::string &protocol) noexcept;

protected:
    std::string name_;
    ParamMap params_;
    ParamRuleMap param_rules_;
    std::vector<std::string> example_;
};

/*
 * ubsocket resource release guard: calls ubsocket_uninit() uniformly on scope exit.
 * Symmetric with the initialization done by each subcommand's DoInitialize() via
 * InitUbsocket(); ubsocket_uninit() is idempotent, so it is a safe no-op for uninitialized
 * cases such as -h/-v, and also finalizes show/conn which initialize UrmaBackend directly.
 */
class UbsocketReleaseGuard {
public:
    UbsocketReleaseGuard() noexcept = default;

    ~UbsocketReleaseGuard()
    {
        ubsocket_uninit();
    }

    UbsocketReleaseGuard(const UbsocketReleaseGuard &) = delete;
    UbsocketReleaseGuard &operator=(const UbsocketReleaseGuard &) = delete;
};

inline int SubCommand::Execute() noexcept
{
    /* step1: setup parameter rules */
    LOG_DEBUG("cmd set rules");
    SetRules();

    /* if is -h */
    if (params_.find(SUB_CMD_MINUS_H) != params_.end()) {
        return DoPrintHelp();
    }

    /* step2: convert and verify param by rules */
    LOG_DEBUG("verify param by rules");
    auto verified = DoParamByRule();
    if (verified != 0) {
        std::cout << std::endl;
        DoPrintHelp();
        return verified;
    }

    /* step3: do initialization */
    LOG_DEBUG("initialize cmd");
    /*
     * From here on we enter a lifecycle that must reclaim ubsocket resources: the guard calls
     * ubsocket_uninit() uniformly on scope exit, covering DoInitialize() failure rollback and
     * early returns from DoExecute(). Initialization itself is done by subcommands in
     * DoInitialize() via InitUbsocket(), so both sides live in the subcommand lifecycle and no
     * longer leak into main().
     */
    UbsocketReleaseGuard ubsocket_release_guard;
    auto inited = DoInitialize();
    if (inited != 0) {
        std::cout << "Initialize sub command '" << name_ << "' failed" << std::endl;
        return inited;
    }

    /* step4: execute command */
    LOG_DEBUG("execute");
    return DoExecute();
}

inline int SubCommand::InitUbsocket(const std::string &protocol) noexcept
{
    u_init_options_t options;
    if (ubsocket_init_options(&options) != 0) {
        std::cout << "Inner error: set ubsocket options failed" << std::endl;
        return -1;
    }

    /* set options */
    options.allowed_protocol = Func::ProtocolFromString(protocol);

    /* init ubsocket */
    if (ubsocket_init(&options) != 0) {
        std::cout << "Inner error: initialize ubsocket failed" << std::endl;
        return -1;
    }

    return 0;
}

inline int SubCommand::DoPrintHelp() noexcept
{
    /* print sub command */
    std::cout << "Params for sub command '" + name_ + "':" << std::endl;
    for (auto &rule : param_rules_) {
        std::cout << "  --" << std::left << std::setw(16) << rule.first << "  " << rule.second.HelpString()
                  << std::endl;
    }
    std::cout << std::endl;

    /* print examples */
    std::cout << "Example:" << std::endl;
    for (auto &item : example_) {
        std::cout << "  " << item << std::endl;
    }

    return 0;
}

inline int SubCommand::DoParamByRule() noexcept
{
    for (auto &rule : param_rules_) {
        auto paramIter = params_.find(rule.first);

        /* if not found
         * case1: is required, return and report error
         * case2: not required, skip
         * */
        if (paramIter == params_.end()) {
            if (rule.second.required) {
                std::cout << "Execute sub command '" + name_ + "' failed, as " << rule.second.RequiredError()
                          << std::endl;
                return -1;
            }

            continue;
        }

        /* if set, but failed to convert */
        if (!rule.second.SetValueFromString(paramIter->second)) {
            std::cout << "Execute sub command '" + name_ + "' failed, as " << rule.second.InvalidError() << std::endl;
            return -1;
        }

        /* if converted, but is not meet rule */
        if (!rule.second.IsValueValid()) {
            std::cout << "Execute sub command '" + name_ + "' failed, as " << rule.second.InvalidError() << std::endl;
            return -1;
        }

        /* all passed, then remove param from map */
        params_.erase(paramIter);
    }

    if (!params_.empty()) {
        std::cout << "Execute sub command '" + name_ + "' failed, as the following param is not for it:" << std::endl;
        for (auto &param : params_) {
            std::cout << "  --" << param.first << "=" << param.second << std::endl;
        }
        std::cout << std::endl;
        return -1;
    }

    return 0;
}

/******************************/
/* sub command registry       */
/******************************/
using SubCommandCreateFunc = SubCommand *(*)(const std::string &name, const ParamMap &params);

class SubCommandRegistry {
public:
    static SubCommandRegistry &Instance()
    {
        static SubCommandRegistry registry;
        return registry;
    }

    /**
     * @brief Register a sub command type, the object is created on demand by this registry
     *
     * @param name         [in] name of the sub command
     */
    template <typename T>
    void RegisterSubCommand(const std::string &name) noexcept
    {
        DoRegister(name, [](const std::string &cmdName, const ParamMap &params) -> SubCommand * {
            return new (std::nothrow) T(cmdName, params);
        });
    }

    /**
     * @brief Create the sub command object of this name
     *
     * @param name         [in] name of sub command
     * @param params       [in] params of sub command
     * @return the sub command object, nullptr if not registered
     */
    SubCommand *Create(const std::string &name, const ParamMap &params) noexcept;

    /**
     * @brief Register all
     */
    void RegisterAll() noexcept;

private:
    void DoRegister(const std::string &name, SubCommandCreateFunc func) noexcept;

    std::map<std::string, SubCommandCreateFunc> sub_commands_;
};

inline SubCommand *SubCommandRegistry::Create(const std::string &name, const ParamMap &params) noexcept
{
    auto iter = sub_commands_.find(name);
    if (iter == sub_commands_.end()) {
        return nullptr;
    }

    return iter->second(name, params);
}

inline void SubCommandRegistry::DoRegister(const std::string &name, golden::SubCommandCreateFunc func) noexcept
{
    if (name.empty()) {
        LOG_INFO("Invalid param, name is empty");
        return;
    }
    if (func == nullptr) {
        LOG_INFO("Invalid param, func is nullptr");
        return;
    }

    auto iter = sub_commands_.find(name);
    if (iter != sub_commands_.end()) {
        LOG_INFO("func of " << name << " already registered");
        return;
    }

    sub_commands_[name] = func;
}
} // namespace golden

#endif // UBS_COMM_GOLDEN_CMD_H

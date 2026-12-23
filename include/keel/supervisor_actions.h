// 降级链的三个内置动作名。应用仍可注册同名动作覆盖它们。
//
//   set_param:<key>=<number>   写 ParamSet（只读 / 越界会失败，动作返回 false）
//   switch_input:<name>        调用 hooks.switch_input(name)
//   activate:<name>            调用 hooks.activate(name)
//
// 不带冒号的 set_param / switch_input / activate 使用 hooks 里的默认 key / 名字。

#pragma once

#include "keel/param.h"
#include "keel/supervisor_config.h"

#include <cstdlib>
#include <functional>
#include <string>

namespace keel::supcfg {

struct BuiltinHooks {
    ParamSet* params = nullptr;
    std::string param_key;
    double param_value = 0;
    std::function<bool(const std::string& name)> switch_input;
    std::function<bool(const std::string& name)> activate;
};

inline bool RegisterBuiltinAction(ActionTable* table, const std::string& action,
                                  const BuiltinHooks& hooks) {
    if (table == nullptr || action.empty()) {
        return false;
    }
    if (action == "set_param" || action.rfind("set_param:", 0) == 0) {
        std::string key = hooks.param_key;
        double value = hooks.param_value;
        const auto colon = action.find(':');
        if (colon != std::string::npos) {
            const std::string body = action.substr(colon + 1);
            const auto eq = body.find('=');
            if (eq == std::string::npos || eq == 0) {
                return false;
            }
            key = body.substr(0, eq);
            value = std::strtod(body.c_str() + eq + 1, nullptr);
        }
        if (hooks.params == nullptr || key.empty()) {
            return false;
        }
        ParamSet* params = hooks.params;
        table->Add(action, [params, key, value](keel::Level) {
            auto tx = params->Begin();
            tx.Set(key, value);
            return tx.Commit();
        });
        return true;
    }
    if (action == "switch_input" || action.rfind("switch_input:", 0) == 0) {
        std::string name = action == "switch_input" ? std::string() : action.substr(13);
        auto fn = hooks.switch_input;
        if (!fn) {
            return false;
        }
        table->Add(action, [fn, name](keel::Level) { return fn(name); });
        return true;
    }
    if (action == "activate" || action.rfind("activate:", 0) == 0) {
        std::string name = action == "activate" ? std::string() : action.substr(9);
        auto fn = hooks.activate;
        if (!fn) {
            return false;
        }
        table->Add(action, [fn, name](keel::Level) { return fn(name); });
        return true;
    }
    return false;
}

}  // namespace keel::supcfg

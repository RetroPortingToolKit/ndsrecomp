#include "execution_model.h"
#include "arm9_native_options.h"
#include <cstring>
#include <iterator>
#if defined(NDS_WHOLE_ASSETS)
#include "whole_asset_service.h"
#endif
#if defined(NDS_OFFLINE_ARM7)
#include "offline_arm7.h"
#endif
#if defined(NDS_ARM9_DYNARMIC)
#include "arm9_native.h"
#endif

namespace {
NdsExecutionModel selected = NdsExecutionModel::Faithful;
bool host_declined = false;             // "default" could not be the performance profile
const char* chosen_by = "profile";      // the executor of the ARM9
bool offline_arm7_wanted = false;
uint64_t fallbacks[size_t(NdsFunctionObstacle::count)] = {};
constexpr const char* kObstacleNames[] = {"not_built", "no_function_map", "host_cpu", "platform_extension",
    "offline_arm7", "other_image", "firmware_start", "debugging"};
static_assert(std::size(kObstacleNames) == size_t(NdsFunctionObstacle::count));

// What came with the profile before there were functions. The identity names
// every executor that differs from it.
NdsExecutor profile_executor(int cpu) {
#if defined(NDS_ARM9_DYNARMIC)
#if !defined(NDS_ARM7_NATIVE)
    if (cpu != 0) return NdsExecutor::static_banks;
#endif
    if (selected == NdsExecutionModel::Performance) return NdsExecutor::jit;
#endif
    (void)cpu;
    return NdsExecutor::static_banks;
}
void select_model(NdsExecutionModel model) {
    selected = model;
    host_declined = false;
    chosen_by = "profile";
    for (int cpu : {0, 1}) g_nds_cpu_executor[cpu] = profile_executor(cpu);
}
// Why the function code cannot run at all in this process.
bool impossible(NdsFunctionObstacle why) {
    switch (why) {
        case NdsFunctionObstacle::not_built:
#if defined(NDS_FUNCTION_NATIVE) || defined(NDS_FUNCTION_NATIVE_NO_MAP)
            return false;
#else
            return true;
#endif
        case NdsFunctionObstacle::no_function_map:
#if defined(NDS_FUNCTION_NATIVE_NO_MAP)
            return true;
#else
            return false;
#endif
        case NdsFunctionObstacle::platform_extension:
#if defined(NDS_PLATFORM_EXTENSION)
            return true;
#else
            return false;
#endif
        case NdsFunctionObstacle::offline_arm7: return offline_arm7_wanted;
        default: return false;
    }
}
}
const char* nds_executor_name(NdsExecutor executor) {
    switch (executor) {
        case NdsExecutor::static_banks: return "static";
        case NdsExecutor::jit: return "jit";
        case NdsExecutor::function_native: return "function-native";
    }
    return "?";
}
void nds_cpu_executor_default(const NdsExecutorDefaults& defaults) {
    offline_arm7_wanted = defaults.offline_arm7;
    if (defaults.legacy) { chosen_by = "title"; return; }
    // Faithful was asked for, or is all that this build is.
    if (!nds_performance_execution() && !host_declined) return;
    chosen_by = "default";
    bool clear = true;
    const auto stop = [&](NdsFunctionObstacle why, bool there) {
        if (!there) return;
        ++fallbacks[size_t(why)];
        clear = false;
    };
    using Why = NdsFunctionObstacle;
    for (Why why : {Why::not_built, Why::no_function_map, Why::platform_extension, Why::offline_arm7})
        stop(why, impossible(why));
    stop(Why::host_cpu, host_declined);
#if defined(NDS_FUNCTION_NATIVE_ROM_SHA1)
    stop(Why::other_image, defaults.rom_sha1 != NDS_FUNCTION_NATIVE_ROM_SHA1);
#endif
    stop(Why::firmware_start, defaults.firmware_start);
    stop(Why::debugging, defaults.debugging);
    if (clear) g_nds_cpu_executor[0] = NdsExecutor::function_native;
    else chosen_by = "fallback";
}
uint64_t nds_function_fallbacks(NdsFunctionObstacle why) { return fallbacks[size_t(why)]; }
bool nds_function_fell_back() { return std::strcmp(chosen_by, "fallback") == 0; }
std::string nds_cpu_executor_json() {
    std::string out = std::string("{\"arm9\":\"") + nds_executor_name(nds_cpu_executor(0)) +
        "\",\"arm7\":\"" + nds_executor_name(nds_cpu_executor(1)) +
        "\",\"arm9_chosen_by\":\"" + chosen_by + "\",\"function_native_fallbacks\":{";
    for (size_t k = 0; k < std::size(kObstacleNames); ++k)
        out += (k ? ",\"" : "\"") + std::string(kObstacleNames[k]) + "\":" + std::to_string(fallbacks[k]);
    return out + "}}";
}
bool nds_cpu_executor_select(const std::string& setting, std::string& error) {
    for (int cpu : {0, 1})
        for (NdsExecutor executor : {NdsExecutor::static_banks, NdsExecutor::jit, NdsExecutor::function_native})
            if (setting == std::string(cpu == 0 ? "arm9=" : "arm7=") + nds_executor_name(executor))
                return nds_cpu_executor_select(cpu, executor, error);
    error = "a CPU executor is arm9= or arm7= with static, jit or function-native";
    return false;
}
bool nds_cpu_executor_select(int cpu, NdsExecutor executor, std::string& error) {
    if (cpu != 0 && cpu != 1) {
        error = "no such CPU";
        return false;
    }
    bool available = executor == NdsExecutor::static_banks || executor == profile_executor(cpu);
    std::string reason;
    if (executor == NdsExecutor::function_native) {
        available = cpu == 0;
        for (size_t k = 0; available && k < std::size(kObstacleNames); ++k)
            if (impossible(NdsFunctionObstacle(k))) {
                available = false;
                reason = std::string(": ") + kObstacleNames[k];
            }
    }
    if (!available) {
        error = std::string("the ") + nds_executor_name(executor) + " executor is unavailable for the " +
            (cpu == 0 ? "ARM9" : "ARM7") + " in this build and execution model" + reason;
        return false;
    }
    g_nds_cpu_executor[cpu] = executor;
    if (cpu == 0) chosen_by = "user";
    return true;
}
bool nds_execution_model_select(const std::string& name, const std::string& sha1,
                                std::string& error) {
    if (name == "default") {
#if defined(NDS_NATIVE_CPU) && defined(NDS_ARM9_DYNARMIC)
        // The CPU provider handles original input code generically. Static
        // title banks and image-specific services validate their own identity;
        // a firmware title has no cartridge identity at all.
        if (nds_arm9_native_supported()) {
            select_model(NdsExecutionModel::Performance);
            return true;
        }
#endif
        select_model(NdsExecutionModel::Faithful);
#if defined(NDS_NATIVE_CPU) && defined(NDS_ARM9_DYNARMIC)
        host_declined = true;
#endif
        return true;
    }
    if (name == "faithful") {
        select_model(NdsExecutionModel::Faithful);
        return true;
    }
    if (name != "performance") {
        error = "--execution-model must be faithful or performance";
        return false;
    }
    bool supported = false;
#if defined(NDS_NATIVE_CPU)
    supported |= sha1 == NDS_NATIVE_ROM_SHA1;
#endif
#if defined(NDS_MKDS_PERFORMANCE)
    supported |= sha1 == "691e00d9a5dd80b04f80cc7559503e8b06848785";
#endif
#if defined(NDS_MPH_PERFORMANCE)
    supported |= sha1 == "90164d1ac127ee5f9815ea4ae7de798c7b5fc629";
#endif
    if (supported) {
#if defined(NDS_ARM9_DYNARMIC)
        if (!nds_arm9_native_supported()) {
            error = "native performance execution is unavailable on this CPU; use faithful execution";
            return false;
        }
#endif
        select_model(NdsExecutionModel::Performance);
        return true;
    }
    error = "performance execution is unavailable for this build/image";
    return false;
}
NdsServiceProfile nds_service_profile_select(const NdsServiceProfileRequest& request) {
    const auto enabled = [](const char* value) {
        return !value || std::strcmp(value, "0") != 0;
    };
    const bool connected = request.network || request.wfc ||
        request.local_wireless || request.replay;
    NdsServiceProfile profile;
    // Opt-in only. A title turns its wireless on from an ordinary menu, with or
    // without a host connection, and this service has no wireless manager: the
    // request is never answered and the game stops.
    profile.offline_arm7 = request.performance && !connected &&
        request.offline_arm7_env && std::strcmp(request.offline_arm7_env, "1") == 0;
    profile.whole_assets = request.performance && enabled(request.whole_assets_env);
    return profile;
}
NdsExecutionModel nds_execution_model() { return selected; }
bool nds_performance_execution() {
    return selected == NdsExecutionModel::Performance;
}
static const char* profile_identity() {
#if defined(NDS_ARM9_DYNARMIC)
    if(!nds_performance_execution())return "faithful-v1";
    // Never destroyed: the exit report prints it.
    static const std::string& identity=*new std::string(std::string("performance-arm9-native-v2-timing2")+
#if defined(NDS_ARM7_NATIVE)
        "-arm7-v1-timing2"+
#endif
#if defined(NDS_NATIVE_CONTROL)
        "-control-v1"+
#endif
#if defined(NDS_ARM9_OBSERVATION_SERVICE)
        (nds_arm9_observation_service()?"-observation-v1":"")+
#endif
#if defined(NDS_OFFLINE_ARM7)
        (nds_offline_arm7_selected()?"-offline-arm7-v1":"")+
#endif
#if defined(NDS_WHOLE_ASSETS)
        (nds_assets::selected()?"-whole-assets-v1":"")+
#endif
        (nds_native_options().blocks?"-block64":"")+
        (nds_native_options().data?"-data-window":"")+
        (nds_native_options().gx?"-gx-window":"")+
        (nds_native_options().events?"-event256":""));
    return identity.c_str();
#else
    return nds_performance_execution() ? "performance-flat-aot-v3-timing-v3" : "faithful-v1";
#endif
}
const char* nds_execution_model_identity() {
    const bool changed[2] = {nds_cpu_executor(0) != profile_executor(0),
                             nds_cpu_executor(1) != profile_executor(1)};
    if (!changed[0] && !changed[1]) return profile_identity();
    // One string per pair of executors, never destroyed, like the one above.
    static std::string* identities[3][3];
    std::string*& identity = identities[static_cast<int>(nds_cpu_executor(0))]
                                       [static_cast<int>(nds_cpu_executor(1))];
    if (!identity) {
        identity = new std::string(profile_identity());
        for (int cpu : {0, 1})
            if (changed[cpu])
                *identity += std::string(cpu == 0 ? "-arm9-" : "-arm7-") +
                    nds_executor_name(nds_cpu_executor(cpu)) +
                    // Its cost policy, function_cost.h.
                    (nds_cpu_executor(cpu) == NdsExecutor::function_native ? "-timing2" : "");
    }
    return identity->c_str();
}

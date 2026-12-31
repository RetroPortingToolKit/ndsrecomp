#include "execution_model.h"
#include <cstdio>
#include <cstdlib>
static void require(bool value) { if (!value) std::abort(); }
#if defined(NDS_ARM9_DYNARMIC)
static bool host_available = true;
bool nds_arm9_native_supported() { return host_available; }
#endif
// The executors that come with a model, what may replace them, and what may not.
static void executors(bool performance) {
    using E = NdsExecutor;
    std::string error;
    require(performance == nds_performance_execution());
    const std::string identity = nds_execution_model_identity();
#if defined(NDS_ARM9_DYNARMIC)
    const E arm9 = performance ? E::jit : E::static_banks;
#else
    const E arm9 = E::static_banks;
#endif
#if defined(NDS_ARM7_NATIVE)
    const E arm7 = arm9;
#else
    const E arm7 = E::static_banks;
#endif
    const E usual[2] = {arm9, arm7};
    require(nds_cpu_executor(0) == arm9 && nds_cpu_executor(1) == arm7);
    for (int cpu : {0, 1}) {
        for (E executor : {E::static_banks, E::jit, E::function_native}) {
            error.clear();
            const E before = nds_cpu_executor(cpu);
#if defined(NDS_FUNCTION_NATIVE) && !defined(NDS_PLATFORM_EXTENSION)
            const bool functions = cpu == 0 && executor == E::function_native;
#else
            const bool functions = false;
#endif
            const bool ok = executor == E::static_banks || executor == usual[cpu] || functions;
            require(nds_cpu_executor_select(cpu, executor, error) == ok && error.empty() == ok);
            require(nds_cpu_executor(cpu) == (ok ? executor : before));
            require(nds_cpu_executor(1 - cpu) == usual[1 - cpu]);
            require(performance == nds_performance_execution());   // still the profile
            // A different pair of executors is a different identity.
            require((identity == nds_execution_model_identity()) ==
                    (nds_cpu_executor(cpu) == usual[cpu]));
            // By name, the same answer.
            const E chosen = nds_cpu_executor(cpu);
            require(nds_cpu_executor_select(cpu, usual[cpu], error));
            require(nds_cpu_executor_select(std::string(cpu ? "arm7=" : "arm9=") + nds_executor_name(executor), error) == ok);
            require(nds_cpu_executor(cpu) == (ok ? executor : usual[cpu]));
            require(nds_cpu_executor_select(cpu, chosen, error));
            error.clear();
        }
        require(nds_cpu_executor_select(cpu, usual[cpu], error));
    }
    require(identity == nds_execution_model_identity());
    require(!nds_cpu_executor_select(2, E::static_banks, error));
    for (const char* wrong : {"", "arm9", "arm9=", "arm8=static", "arm9=static ", "function-native"})
        require(!nds_cpu_executor_select(wrong, error) && identity == nds_execution_model_identity());
    require(std::string(nds_executor_name(E::function_native)) == "function-native");
}
// What runs the ARM9 when nobody chose: functions where they can, else what came
// with the profile, with the reason counted. Nothing here may fail to start.
static void defaults() {
    using E = NdsExecutor;
    using Why = NdsFunctionObstacle;
    std::string error;
    const auto counted = [](Why why) { return nds_function_fallbacks(why); };
    const auto total = [&] {
        uint64_t sum = 0;
        for (size_t k = 0; k < size_t(Why::count); ++k) sum += counted(Why(k));
        return sum;
    };
    const auto has = [](const char* text) { return nds_cpu_executor_json().find(text) != std::string::npos; };
    const std::string ours = "691e00d9a5dd80b04f80cc7559503e8b06848785";
    NdsExecutorDefaults usual;
    usual.rom_sha1 = ours;
    // Faithful, by name: never functions, and no reason is wanted.
    require(nds_execution_model_select("faithful", ours, error));
    const std::string faithful = nds_execution_model_identity();
    nds_cpu_executor_default(usual);
    require(nds_cpu_executor(0) == E::static_banks && nds_cpu_executor(1) == E::static_banks);
    require(faithful == nds_execution_model_identity() && !total() && has("\"arm9_chosen_by\":\"profile\""));
#if defined(NDS_MKDS_PERFORMANCE)
    const auto fresh = [&](const char* model) { require(nds_execution_model_select(model, ours, error)); };
    fresh("performance");
    const std::string before = nds_execution_model_identity();
    const E arm9 = nds_cpu_executor(0), arm7 = nds_cpu_executor(1);
    const auto falls_back = [&](const NdsExecutorDefaults& with, Why why) {
        fresh("performance");
        const uint64_t one = counted(why), all = total();
        nds_cpu_executor_default(with);
        require(nds_cpu_executor(0) == arm9 && nds_cpu_executor(1) == arm7 && before == nds_execution_model_identity());
        require(nds_function_fell_back() && counted(why) == one + 1 && total() > all && has("\"arm9_chosen_by\":\"fallback\""));
    };
    // The setting of a title is a choice, not a fallback.
    NdsExecutorDefaults title = usual;
    title.legacy = true;
    nds_cpu_executor_default(title);
    require(nds_cpu_executor(0) == arm9 && before == nds_execution_model_identity() && !total());
    require(!nds_function_fell_back() && has("\"arm9_chosen_by\":\"title\""));
#if defined(NDS_FUNCTION_NATIVE) && !defined(NDS_PLATFORM_EXTENSION)
    // The user still has both.
    require(nds_cpu_executor_select("arm9=function-native", error) && nds_cpu_executor(0) == E::function_native);
    fresh("performance");
    nds_cpu_executor_default(usual);
    require(nds_cpu_executor(0) == E::function_native && nds_cpu_executor(1) == arm7);
    require(nds_performance_execution() && before != nds_execution_model_identity() && !total());
    require(has("\"arm9\":\"function-native\"") && has("\"arm9_chosen_by\":\"default\""));
    for (const char* legacy : {"arm9=jit", "arm9=static"}) {
        fresh("performance");
        nds_cpu_executor_default(usual);
        require(nds_cpu_executor_select(legacy, error) && nds_cpu_executor(1) == arm7 && has("\"arm9_chosen_by\":\"user\""));
        require((before == nds_execution_model_identity()) == (nds_cpu_executor(0) == arm9));
    }
    for (Why why : {Why::offline_arm7, Why::other_image, Why::firmware_start, Why::debugging}) {
        NdsExecutorDefaults with = usual;
        with.offline_arm7 = why == Why::offline_arm7;
        if (why == Why::other_image) with.rom_sha1 = "0123";
        with.firmware_start = why == Why::firmware_start;
        with.debugging = why == Why::debugging;
        falls_back(with, why);
        // Asked for by name: refused where it cannot run at all.
        require(nds_cpu_executor_select("arm9=function-native", error) == (why != Why::offline_arm7));
        if (why == Why::offline_arm7) require(error.find("offline_arm7") != std::string::npos);
    }
    host_available = false;
    fresh("default");
    require(!nds_performance_execution());
    nds_cpu_executor_default(usual);
    require(nds_cpu_executor(0) == E::static_banks && counted(Why::host_cpu) == 1 && faithful == nds_execution_model_identity());
    host_available = true;
    fresh("default");
    nds_cpu_executor_default(usual);
    require(nds_cpu_executor(0) == E::function_native);
#elif defined(NDS_PLATFORM_EXTENSION)
    falls_back(usual, Why::platform_extension);
    require(!nds_cpu_executor_select("arm9=function-native", error) && error.find("platform_extension") != std::string::npos);
#elif defined(NDS_FUNCTION_NATIVE_NO_MAP)
    falls_back(usual, Why::no_function_map);
    require(!counted(Why::not_built));
#else
    falls_back(usual, Why::not_built);
    require(!nds_cpu_executor_select("arm9=function-native", error) && error.find("not_built") != std::string::npos);
#endif
#endif
    require(nds_execution_model_select("faithful", ours, error));
}
int main() {
    std::string error;
    defaults();
    executors(false);
    require(!nds_performance_execution());
    const std::string faithful = nds_execution_model_identity();
    require(nds_execution_model_select("faithful", "unknown", error));
    require(!nds_execution_model_select("typo", "unknown", error) && !error.empty());
    error.clear();
    require(!nds_execution_model_select("performance", "unknown", error) && !error.empty());
    require(!nds_performance_execution());
    error.clear();
    const bool supported = nds_execution_model_select("performance",
        "691e00d9a5dd80b04f80cc7559503e8b06848785", error);
#if defined(NDS_MKDS_PERFORMANCE)
    require(supported && nds_performance_execution());
    executors(true);
    // Selecting a model again starts from its own executors.
    require(nds_cpu_executor_select(0, NdsExecutor::static_banks, error));
    require(nds_execution_model_select("performance", "691e00d9a5dd80b04f80cc7559503e8b06848785", error));
    executors(true);
    require(faithful != nds_execution_model_identity());
#else
    require(!supported && !nds_performance_execution() && !error.empty());
    require(faithful == nds_execution_model_identity());
#endif
    require(nds_execution_model_select("faithful", "unknown", error));
    executors(false);
    const bool mph = nds_execution_model_select("performance",
        "90164d1ac127ee5f9815ea4ae7de798c7b5fc629", error);
#if defined(NDS_MPH_PERFORMANCE)
    require(mph && nds_performance_execution());
    require(faithful != nds_execution_model_identity());
#else
    require(!mph && !nds_performance_execution());
#endif
#if defined(NDS_ARM9_DYNARMIC)
    require(nds_execution_model_select("faithful", "unknown", error));
    host_available = false;
    require(!nds_execution_model_select("performance", "691e00d9a5dd80b04f80cc7559503e8b06848785", error));
    require(!nds_performance_execution() && error.find("CPU") != std::string::npos);
    require(nds_execution_model_select("faithful", "unknown", error));
#endif
    // Service selection inside the performance model. Connectivity decides
    // only ARM7 driver ownership; whole assets stay on for online play.
    {
        NdsServiceProfileRequest r;
        NdsServiceProfile p = nds_service_profile_select(r);
        require(!p.offline_arm7 && !p.whole_assets);            // Faithful
        r.network = r.wfc = true;
        p = nds_service_profile_select(r);
        require(!p.offline_arm7 && !p.whole_assets);            // Faithful online
        r = {};
        r.performance = true;
        p = nds_service_profile_select(r);
        require(!p.offline_arm7 && p.whole_assets);             // enhanced offline
        r.offline_arm7_env = "1";
        p = nds_service_profile_select(r);
        require(p.offline_arm7 && p.whole_assets);              // chosen explicitly
        r.network = true; r.wfc = true;                         // launcher online
        p = nds_service_profile_select(r);
        require(!p.offline_arm7 && p.whole_assets);
        r = {}; r.performance = true; r.offline_arm7_env = "1"; r.network = true;
        p = nds_service_profile_select(r);
        require(!p.offline_arm7 && p.whole_assets);
        r = {}; r.performance = true; r.offline_arm7_env = "1"; r.wfc = true;
        p = nds_service_profile_select(r);
        require(!p.offline_arm7 && p.whole_assets);
        r = {}; r.performance = true; r.offline_arm7_env = "1"; r.local_wireless = true;
        p = nds_service_profile_select(r);
        require(!p.offline_arm7 && p.whole_assets);
        r = {}; r.performance = true; r.offline_arm7_env = "1"; r.replay = true;
        p = nds_service_profile_select(r);
        require(!p.offline_arm7 && p.whole_assets);
        r = {}; r.performance = true; r.offline_arm7_env = "0";
        p = nds_service_profile_select(r);
        require(!p.offline_arm7 && p.whole_assets);
        r = {}; r.performance = true; r.offline_arm7_env = "1"; r.whole_assets_env = "0";
        p = nds_service_profile_select(r);
        require(p.offline_arm7 && !p.whole_assets);
        r.network = true;
        p = nds_service_profile_select(r);
        require(!p.offline_arm7 && !p.whole_assets);
        r = {}; r.performance = true; r.offline_arm7_env = "1"; r.whole_assets_env = "1";
        p = nds_service_profile_select(r);
        require(p.offline_arm7 && p.whole_assets);
    }
    std::puts("execution model availability, ROM/CPU gates, service selection and state identity passed");
}

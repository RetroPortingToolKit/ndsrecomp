#pragma once
#include <cstdint>
#include <string>

enum class NdsExecutionModel { Faithful, Performance };
// Fixed before boot. Unsupported explicit requests fail instead of silently
// reporting a performance profile while running another implementation.
bool nds_execution_model_select(const std::string& name, const std::string& rom_sha1,
                                std::string& error);
NdsExecutionModel nds_execution_model();
const char* nds_execution_model_identity();
// The profile: which services, windows and identity the run has. It does not say
// what executes a CPU; that is nds_cpu_executor.
bool nds_performance_execution();

// What runs the instructions of one CPU. An executor may decline a stretch,
// which then takes the static banks and the interpreter behind them.
enum class NdsExecutor : uint8_t {
    static_banks,
    jit,
    function_native,
};
// By NdsCpu. nds_execution_model_select sets both to what came with the profile
// before there were functions; nds_cpu_executor_default then moves the ARM9.
// Only the functions of this file write it.
inline NdsExecutor g_nds_cpu_executor[2] = {NdsExecutor::static_banks, NdsExecutor::static_banks};
inline NdsExecutor nds_cpu_executor(int cpu) { return g_nds_cpu_executor[cpu]; }
const char* nds_executor_name(NdsExecutor executor);

// The performance profile runs the ARM9 on guest functions. Where that cannot be,
// the ARM9 keeps the executor of the profile, and each reason is counted; nothing
// refuses to start. Each name is also the name in the report.
enum class NdsFunctionObstacle : uint8_t {
    not_built,              // this build has no function code
    no_function_map,        // its image gave none
    host_cpu,               // the performance profile itself does not run here
    platform_extension,     // it replaces the round
    offline_arm7,           // so do these native services
    other_image,            // the cartridge is not the one the functions are from
    firmware_start,         // the firmware has no functions and would run first
    debugging,              // something is armed that must see each instruction
    count
};
struct NdsExecutorDefaults {
    bool legacy = false;            // [execution] arm9 = "jit" of the title
    bool offline_arm7 = false;      // selected for this run
    std::string rom_sha1;
    bool firmware_start = false;
    bool debugging = false;
};
// Before boot, after nds_execution_model_select and before a choice of the user.
void nds_cpu_executor_default(const NdsExecutorDefaults& defaults);
uint64_t nds_function_fallbacks(NdsFunctionObstacle why);
bool nds_function_fell_back();          // the ARM9 has its executor from before for one of them
// Both executors, who chose that of the ARM9, and the counted reasons, as JSON.
std::string nds_cpu_executor_json();

// Another executor for one CPU (0 = ARM9, 1 = ARM7), the other CPU and the
// profile staying as they are. After nds_cpu_executor_default and before the
// identity is used. Fails when this build or run does not have it.
bool nds_cpu_executor_select(int cpu, NdsExecutor executor, std::string& error);
// The same from text: "arm9=function-native".
bool nds_cpu_executor_select(const std::string& setting, std::string& error);

// Boot-time selection of the optional native services inside the performance
// model. Connectivity only decides who owns the ARM7: the offline ARM7 driver
// replacement implements no wireless/WFC/local-wireless services, so any
// connected profile keeps the original ARM7 driver (native ARM7 execution,
// same scheduler). Whole assets are ARM9-only file operations that already run
// beside that original ARM7 driver during the offline bootstrap, so they
// follow the performance model and their own switch, not connectivity.
struct NdsServiceProfileRequest {
    bool performance = false;
    const char* offline_arm7_env = nullptr;  // NDS_OFFLINE_ARM7; only "1" enables
    const char* whole_assets_env = nullptr;  // NDS_WHOLE_ASSETS; "0" disables
    bool network = false;
    bool wfc = false;
    bool local_wireless = false;
    bool replay = false;
};
struct NdsServiceProfile {
    bool offline_arm7 = false;
    bool whole_assets = false;
};
NdsServiceProfile nds_service_profile_select(const NdsServiceProfileRequest& request);

#include "debug_server.h"
#include "build_policy.h"
#include <diagnostics_server.h>
#include "savestate_slots.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "scheduler.h"
#if defined(NDS_PLATFORM_EXTENSION)
#include "platform_extension.h"
#endif
#if defined(NDS_OFFLINE_ARM7)
#include "offline_arm7.h"
#include "offline_arm7_sound.h"
#if defined(NDS_WHOLE_ASSETS)
#include "whole_asset_service.h"
#endif
#endif
#include "savestate.h"
#include "state.h"
#include "execution_model.h"
#include "function_provider.h"
// Diagnostic entry points also have portable stubs when native ARM9 is absent.
#include "arm9_native.h"
#include "headroom.h"
#include "execution_region.h"
#include "execution_region_stats.h"
#include "io.h"
#include "frontend.h"
#include "gpu2d.h"
#if defined(NDS_HAVE_COMPUTE_RENDERER)
#include "melonds_compute/ComputeHost.h"
#include "melonds_compute/CpuSurvivorHost.h"
#endif
#include "gpu3d.h"
#if defined(NDS_MKDS_MODEL_HLE)
#include "hle_mkds_model.h"
#endif
#include "hle_profile.h"
#if defined(NDS_MPH_MATH_HLE)
#include "hle_mph_math.h"
#endif
#if defined(NDS_MPH_SUBMIT_HLE)
#include "hle_mph_submit.h"
#endif
#if defined(NDS_MKDS_HLE)
#include "hle_mkds.h"
#if defined(NDS_MKDS_PIO_HLE)
#include "hle_mkds_card_pio.h"
#endif
#if defined(NDS_MKDS_STREAM_HLE)
#include "hle_mkds_stream.h"
#endif
#endif
#include "host_profile.h"
#include "dispatch_stats.h"
#include "dispatch_timing.h"
#include "emu_profile.h"
#include "coverage_manifest.h"
#include "live_overlay.h"
#include "mem_timing_profile.h"
#include "pc_profile.h"
#include "net/net_ring.h"
#include "wifi_net.h"
#include "runtime_arm.h"
#include "spu.h"
#include "tier3.h"
#include "title_patches.h"
#include "vram.h"

extern "C" uint32_t g_runtime_break_pc;


namespace {

std::function<void()> g_reset_fn;
NdsSavestateIdentity g_savestate_identity;

// Play-mode flag: set by debug_pump_start(). Execution-driving commands are
// rejected while the SDL frontend owns execution (psxrecomp model — query
// the always-on rings instead of advancing the machine from a handler).
bool g_play_mode = false;
std::atomic<bool> g_transport_closing{false};

const char HEX[] = "0123456789abcdef";

void append_hex(std::string& s, const uint8_t* data, size_t len) {
    s.reserve(s.size() + len * 2);
    for (size_t i = 0; i < len; ++i) {
        s.push_back(HEX[data[i] >> 4]);
        s.push_back(HEX[data[i] & 0xF]);
    }
}

int hex_value(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

bool parse_hex_bytes(const std::string& hex, std::vector<uint8_t>& out) {
    if ((hex.size() & 1u) != 0u)
        return false;
    out.clear();
    out.reserve(hex.size() / 2u);
    for (size_t i = 0; i < hex.size(); i += 2u) {
        const int hi = hex_value(hex[i]);
        const int lo = hex_value(hex[i + 1u]);
        if (hi < 0 || lo < 0)
            return false;
        out.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return true;
}

bool json_find(const std::string& s, const std::string& key, size_t& pos) {
    std::string pat = "\"" + key + "\"";
    size_t start = 0;
    while (true) {
        size_t p = s.find(pat, start);
        if (p == std::string::npos) return false;
        p += pat.size();
        while (p < s.size() && (s[p] == ' ' || s[p] == '\t')) ++p;
        if (p < s.size() && s[p] == ':') {
            ++p;
            while (p < s.size() && (s[p] == ' ' || s[p] == '\t')) ++p;
            pos = p;
            return true;
        }
        start = p;
    }
}

std::string json_str(const std::string& s, const std::string& key,
                     const std::string& def = "") {
    size_t p;
    if (!json_find(s, key, p) || p >= s.size() || s[p] != '"') return def;
    ++p;
    std::string out;
    while (p < s.size() && s[p] != '"') out.push_back(s[p++]);
    return out;
}

std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char ch : s) {
        const unsigned char c = static_cast<unsigned char>(ch);
        switch (ch) {
        case '\\': out += "\\\\"; break;
        case '"': out += "\\\""; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[7];
                std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                out += buf;
            } else {
                out.push_back(ch);
            }
            break;
        }
    }
    return out;
}

const char* net_backend_name(NdsNetBackendKind backend) {
    switch (backend) {
    case NdsNetBackendKind::Slirp: return "slirp";
    case NdsNetBackendKind::Replay: return "replay";
    case NdsNetBackendKind::Pcap: return "pcap";
    }
    return "unknown";
}

std::string ipv4_host_order_string(uint32_t value) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u",
                  static_cast<unsigned>((value >> 24u) & 0xFFu),
                  static_cast<unsigned>((value >> 16u) & 0xFFu),
                  static_cast<unsigned>((value >> 8u) & 0xFFu),
                  static_cast<unsigned>(value & 0xFFu));
    return std::string(buf);
}

uint64_t json_u64(const std::string& s, const std::string& key,
                  uint64_t def = 0) {
    size_t p;
    if (!json_find(s, key, p)) return def;
    if (p < s.size() && s[p] == '"') ++p;
    char* end = nullptr;
    uint64_t v = std::strtoull(s.c_str() + p, &end, 0);
    return (end == s.c_str() + p) ? def : v;
}

int64_t json_i64(const std::string& s, const std::string& key,
                 int64_t def = 0) {
    size_t p;
    if (!json_find(s, key, p)) return def;
    if (p < s.size() && s[p] == '"') ++p;
    char* end = nullptr;
    int64_t v = std::strtoll(s.c_str() + p, &end, 0);
    return (end == s.c_str() + p) ? def : v;
}

bool json_bool(const std::string& s, const std::string& key, bool def = false) {
    size_t p;
    if (!json_find(s, key, p)) return def;
    if (s.compare(p, 4, "true") == 0) return true;
    if (s.compare(p, 5, "false") == 0) return false;
    if (p < s.size() && s[p] == '"') ++p;
    char* end = nullptr;
    const unsigned long value = std::strtoul(s.c_str() + p, &end, 10);
    return end == s.c_str() + p ? def : value != 0;
}

uint8_t mouse_button_from_string(const std::string& value) {
    std::string normalized = value;
    std::transform(normalized.begin(), normalized.end(), normalized.begin(),
                   [](unsigned char c) {
                       if (c == '_' || c == '-') return ' ';
                       return static_cast<char>(std::tolower(c));
                   });
    while (!normalized.empty() && normalized.front() == ' ')
        normalized.erase(normalized.begin());
    while (!normalized.empty() && normalized.back() == ' ')
        normalized.pop_back();
    if (normalized.empty()) return 0;
    if (normalized == "left" || normalized == "mouse left" ||
        normalized == "left mouse") {
        return 1;
    }
    if (normalized == "middle" || normalized == "mouse middle" ||
        normalized == "middle mouse") {
        return 2;
    }
    if (normalized == "right" || normalized == "mouse right" ||
        normalized == "right mouse") {
        return 3;
    }
    if (normalized == "mouse 4" || normalized == "x1")
        return 4;
    if (normalized == "mouse 5" || normalized == "x2")
        return 5;
    char* end = nullptr;
    const unsigned long parsed = std::strtoul(normalized.c_str(), &end, 10);
    if (end == normalized.c_str() || parsed == 0 || parsed > 255)
        return 0;
    return static_cast<uint8_t>(parsed);
}

std::string counts_json() {
    const NdsEventCounts& c = nds_event_counts();
    char buf[640];
    std::snprintf(buf, sizeof(buf),
        "{\"vblank9\":%llu,\"vblank7\":%llu,\"ipcsync_w\":%llu,"
        "\"fifo9to7\":%llu,\"fifo7to9\":%llu,\"dma_done\":%llu,\"timer_ovf\":%llu,"
        "\"spi_w\":%llu,\"irq9\":%llu,\"irq7\":%llu,"
        "\"soundbias_w\":%llu,\"soundbias_first\":%u,\"soundbias_last\":%u,"
        "\"insn9\":%llu,\"insn7\":%llu,\"cyc9\":%llu,\"cyc7\":%llu}",
        (unsigned long long)c.vblank9, (unsigned long long)c.vblank7,
        (unsigned long long)c.ipcsync_w, (unsigned long long)c.fifo9to7,
        (unsigned long long)c.fifo7to9, (unsigned long long)c.dma_done,
        (unsigned long long)c.timer_ovf, (unsigned long long)c.spi_w,
        (unsigned long long)c.irq9, (unsigned long long)c.irq7,
        (unsigned long long)c.soundbias_w, c.soundbias_first, c.soundbias_last,
        (unsigned long long)g_insn_count[0], (unsigned long long)g_insn_count[1],
        (unsigned long long)scheduler_cpu_cycles(0),
        (unsigned long long)scheduler_cpu_cycles(1));
    return buf;
}

std::string adaptive_fallback_json(const uint64_t* values) {
    std::string result = "{";
    for (uint32_t index = 0; index < NDS_GPU2D_ADAPTIVE_FALLBACK_COUNT;
         ++index) {
        if (index != 0u) result += ",";
        result += "\"";
        result += nds_gpu2d_adaptive_fallback_name(index);
        result += "\":";
        result += std::to_string(values[index]);
    }
    result += "}";
    return result;
}

std::string direct_class_json(const uint64_t* values) {
    std::string result = "{";
    for (uint32_t index = 0; index < NDS_GPU2D_DIRECT_CLASS_COUNT; ++index) {
        if (index != 0u) result += ",";
        result += "\"";
        result += nds_gpu2d_direct_class_name(index);
        result += "\":";
        result += std::to_string(values[index]);
    }
    result += "}";
    return result;
}

std::string indexed_profile_json(const uint64_t* values, uint32_t count) {
    std::string result = "{";
    for (uint32_t index = 0; index < count; ++index) {
        if (index != 0u) result += ",";
        result += "\"" + std::to_string(index) + "\":" +
                  std::to_string(values[index]);
    }
    result += "}";
    return result;
}

std::string io_state_json() {
    char buf[768];
    std::snprintf(buf, sizeof(buf),
        "{\"cpu9\":{\"ime\":%u,\"ie\":%u,\"if\":%u,\"postflg\":%u,\"ipcsync\":%u},"
        "\"cpu7\":{\"ime\":%u,\"ie\":%u,\"if\":%u,\"postflg\":%u,\"ipcsync\":%u},"
        "\"cpu_stop\":0,\"num_frames\":%llu,\"counts\":%s}",
        nds_io_debug_read(9, 0x04000208, 32),
        nds_io_debug_read(9, 0x04000210, 32),
        nds_io_debug_read(9, 0x04000214, 32),
        nds_io_debug_read(9, 0x04000300, 8),
        nds_io_debug_read(9, 0x04000180, 16),
        nds_io_debug_read(7, 0x04000208, 32),
        nds_io_debug_read(7, 0x04000210, 32),
        nds_io_debug_read(7, 0x04000214, 32),
        nds_io_debug_read(7, 0x04000300, 8),
        nds_io_debug_read(7, 0x04000180, 16),
        (unsigned long long)nds_event_counts().vblank9,
        counts_json().c_str());
    return buf;
}

std::string scheduler_state_json() {
    NdsSchedulerDebugState s{};
    scheduler_debug_state(&s);
    std::string out = "{\"system_timestamp\":" +
        std::to_string(s.system_timestamp) +
        ",\"next_event_timestamp\":" +
        std::to_string(s.next_event_timestamp) +
        ",\"next_timer_overflow\":" +
        std::to_string(s.next_timer_overflow) +
        ",\"cpu\":[";
    for (int cpu = 0; cpu < 2; ++cpu) {
        if (cpu) out += ",";
        NdsTimerDebugState timers[4]{};
        nds_timer_debug_state(cpu, timers);
        out += "{\"id\":" + std::to_string(cpu == 0 ? 9 : 7) +
               ",\"started\":" + std::to_string(s.started[cpu]) +
               ",\"terminal_halted\":" +
                   std::to_string(s.terminal_halted[cpu]) +
               ",\"guest_halted\":" +
                   std::to_string(s.guest_halted[cpu]) +
               ",\"halt_wake_pending\":" +
                   std::to_string(s.halt_wake_pending[cpu]) +
               ",\"dma_stalled\":" +
                   std::to_string(s.dma_stalled[cpu]) +
               ",\"cycles\":" + std::to_string(s.cycles[cpu]) +
               ",\"halt_reason\":\"" +
                   json_escape(s.halt_reason[cpu] ? s.halt_reason[cpu] : "") +
               "\",\"irq_pending\":" +
                   std::to_string(nds_irq_pending(cpu)) +
               ",\"timers\":[";
        for (int t = 0; t < 4; ++t) {
            if (t) out += ",";
            out += "{\"index\":" + std::to_string(t) +
                   ",\"reload\":" + std::to_string(timers[t].reload) +
                   ",\"counter\":" + std::to_string(timers[t].counter) +
                   ",\"ctrl\":" + std::to_string(timers[t].ctrl) +
                   ",\"accum\":" + std::to_string(timers[t].accum) +
                   ",\"last\":" + std::to_string(timers[t].last) +
                   ",\"next_overflow\":" +
                       std::to_string(timers[t].next_overflow) +
                   "}";
        }
        out += "]}";
    }
    out += "]}";
    return out;
}

const char* card_event_name(uint8_t kind) {
    switch (kind) {
        case NDS_CARD_TRACE_ROMCTRL: return "romctrl";
        case NDS_CARD_TRACE_COMMAND: return "command";
        case NDS_CARD_TRACE_DATA_READY: return "data_ready";
        case NDS_CARD_TRACE_COMPLETE: return "complete";
        default: return "unknown";
    }
}

const char* card_phase_name(uint32_t mode) {
    switch (mode) {
        case 0: return "raw";
        case 1: return "key1";
        case 2: return "normal";
        default: return "unknown";
    }
}

std::string cartridge_json(uint32_t max_entries) {
    NdsCardDebugState state{};
    nds_card_debug_state(&state);
    if (max_entries > state.capacity) max_entries = state.capacity;
    std::vector<NdsCardTraceEntry> events(max_entries);
    const uint32_t count = nds_card_debug_trace_copy(
        events.data(), max_entries);

    std::string command;
    append_hex(command, state.command, sizeof(state.command));
    std::string game_code(reinterpret_cast<const char*>(state.game_code), 4);
    char header[1024];
    std::snprintf(header, sizeof(header),
        "{\"present\":%s,\"cart_type\":%u,\"chip_id\":%u,"
        "\"rom_size\":%u,\"game_code\":\"%s\",\"owner\":%u,"
        "\"auxspicnt\":%u,\"romctrl\":%u,\"busy\":%s,"
        "\"data_ready\":%s,\"command\":\"%s\","
        "\"transfer_pos\":%u,\"transfer_len\":%u,\"transfer_dir\":%u,"
        "\"command_phase\":\"%s\",\"command_phase_id\":%u,"
        "\"data_phase_id\":%u,\"produced\":%llu,\"oldest\":%llu,"
        "\"capacity\":%u,\"events\":[",
        state.present ? "true" : "false", state.present ? 257u : 0u,
        state.chip_id, state.rom_size, game_code.c_str(),
        state.owner ? 7u : 9u, state.auxspicnt, state.romctrl,
        (state.romctrl & 0x80000000u) ? "true" : "false",
        (state.romctrl & 0x00800000u) ? "true" : "false",
        command.c_str(), state.transfer_pos, state.transfer_len,
        state.transfer_dir, card_phase_name(state.command_mode),
        state.command_mode, state.data_mode,
        (unsigned long long)state.produced,
        (unsigned long long)state.oldest, state.capacity);
    std::string out = header;

    for (uint32_t i = 0; i < count; ++i) {
        const NdsCardTraceEntry& e = events[i];
        std::string event_command;
        append_hex(event_command, e.command, sizeof(e.command));
        char item[1024];
        std::snprintf(item, sizeof(item),
            "%s{\"seq\":%llu,\"kind\":\"%s\",\"sys\":%llu,"
            "\"cyc9\":%llu,\"cyc7\":%llu,\"insn9\":%llu,"
            "\"insn7\":%llu,\"owner\":%u,\"command\":\"%s\","
            "\"requested_romctrl\":%u,\"romctrl\":%u,\"auxspicnt\":%u,"
            "\"transfer_pos\":%u,\"transfer_len\":%u,\"transfer_dir\":%u,"
            "\"word\":%u,\"start\":%s,"
            "\"command_phase_before\":\"%s\","
            "\"command_phase_after\":\"%s\","
            "\"command_phase_before_id\":%u,\"command_phase_after_id\":%u,"
            "\"data_phase_before_id\":%u,\"data_phase_after_id\":%u}",
            i ? "," : "", (unsigned long long)e.seq,
            card_event_name(e.kind), (unsigned long long)e.sys,
            (unsigned long long)e.cyc9, (unsigned long long)e.cyc7,
            (unsigned long long)e.insn9, (unsigned long long)e.insn7,
            e.owner ? 7u : 9u, event_command.c_str(),
            e.requested_romctrl, e.romctrl, e.auxspicnt,
            e.transfer_pos, e.transfer_len, e.transfer_dir, e.word,
            e.start ? "true" : "false",
            card_phase_name(e.command_mode_before),
            card_phase_name(e.command_mode_after),
            e.command_mode_before, e.command_mode_after,
            e.data_mode_before, e.data_mode_after);
        out += item;
    }
    return out + "]}";
}

uint32_t spsr_for_mode(const ArmCpuState& c, uint32_t mode) {
    switch (mode) {
        case 0x11: return c.banked_spsr[ARM_BANK_FIQ];
        case 0x12: return c.banked_spsr[ARM_BANK_IRQ];
        case 0x13: return c.banked_spsr[ARM_BANK_SUPERVISOR];
        case 0x17: return c.banked_spsr[ARM_BANK_ABORT];
        case 0x1B: return c.banked_spsr[ARM_BANK_UNDEFINED];
        default: return 0;
    }
}

std::string handle(const std::string& line) {
    std::string cmd = json_str(line, "cmd");
#if defined(NDS_OFFLINE_ARM7)
    if (!g_play_mode && nds_offline_arm7_reset_pending() && g_reset_fn && cmd!="offline_arm7") {
        nds_savestate_wait_for_pending_save();
        g_reset_fn();
    }
#endif
#if defined(NDS_PLATFORM_EXTENSION)
    if (!g_play_mode && nds_platform_restarting() && g_reset_fn) g_reset_fn();
    if (cmd == "platform") {
        // As if the player closed the window.
        const bool asked = json_bool(line, "close", false) && nds_platform_extension().close();
        std::string text = nds_platform_extension().summary(), out;
        for (const char c : text)
            out += c == '\n' ? "\\n" : c == '"' || c == '\\' ? std::string("\\") + c : std::string(1, c);
        return "{\"id\":\"" + std::string(nds_platform_extension().id) + "\",\"summary\":\"" + out +
               "\",\"asked_to_leave\":" + (asked ? "true" : "false") + ",\"powered_off\":" +
               (nds_powered_off() ? "true" : "false") + ",\"stopped\":" + (nds_platform_stopped() ? "true" : "false") + "}";
    }
#endif

    if (cmd == "ping") return "{\"pong\":true}";
    if(cmd=="whole_assets") {
#if defined(NDS_WHOLE_ASSETS)
        return nds_assets::json();
#else
        return "{\"available\":false}";
#endif
    }
    if (cmd == "frontend_pause") {
        if (!g_play_mode)
            return "{\"error\":\"frontend pause requires interactive play mode\"}";
        const bool paused = json_bool(line, "paused", nds_frontend_paused());
        if (!nds_frontend_set_paused(paused))
            return "{\"error\":\"frontend is not active\"}";
        return std::string("{\"ok\":true,\"paused\":") +
            (nds_frontend_paused() ? "true}" : "false}");
    }
    if (cmd == "lid") {
        nds_set_lid_closed(json_bool(line, "closed", nds_lid_closed()));
        return std::string("{\"ok\":true,\"closed\":") +
            (nds_lid_closed() ? "true}" : "false}");
    }
    if (cmd == "offline_arm7") {
#if defined(NDS_OFFLINE_ARM7)
        return std::string("{\"available\":true,\"selected\":")+
            (nds_offline_arm7_selected()?"true":"false")+
            ",\"active\":"+(nds_offline_arm7_active()?"true":"false")+
            ",\"reset_pending\":"+(nds_offline_arm7_reset_pending()?"true":"false")+
            ",\"takeover_status\":\""+json_escape(scheduler_offline_takeover_status())+"\""+
            ",\"sound\":"+nds_offline_sound_json()+"}";
#else
        return "{\"available\":false,\"selected\":false,\"active\":false}";
#endif
    }

    if (cmd == "reset") {
        if (!g_reset_fn) return "{\"error\":\"reset unsupported\"}";
        g_reset_fn();   // full power-on re-init (both cores from reset vectors)
        return "{\"ok\":true}";
    }

    if (cmd == "regs") {
        uint64_t cpu = json_u64(line, "cpu", 9);
        const ArmCpuState& c = scheduler_cpu_state(cpu == 7 ? 1 : 0);
        std::string out = "{\"r\":[";
        for (int i = 0; i < 16; ++i) {
            char b[20];
            std::snprintf(b, sizeof(b), "%s%u", i ? "," : "", c.R[i]);
            out += b;
        }
        uint32_t mode = c.cpsr & 0x1F;
        char tail[128];
        std::snprintf(tail, sizeof(tail),
            "],\"cpsr\":%u,\"spsr\":%u,\"mode\":%u}",
            c.cpsr, spsr_for_mode(c, mode), mode);
        return out + tail;
    }

    if (cmd == "state_save" || cmd == "state_load") {
        if (g_play_mode && (!nds_frontend_owner_review_enabled() ||
                            !nds_frontend_owner_review_paused()))
            return "{\"ok\":false,\"error\":\"snapshot requires owner review pause\",\"code\":\"review_pause_required\"}";
        std::string network_error;
        if (!nds_wifi_savestate_allowed(&network_error))
            return "{\"ok\":false,\"code\":\"network_active\",\"error\":\"" + json_escape(network_error) + "\"}";
        const std::string path = json_str(line, "path");
        if (path.empty() || g_savestate_identity.rom_sha1.empty())
            return "{\"ok\":false,\"code\":\"invalid_snapshot_request\",\"error\":\"savestate needs a path and a loaded ROM\"}";
        nds_savestate_wait_for_pending_save();
        std::string error;
        const bool ok = cmd == "state_save"
            ? nds_savestate_save_core(path, g_savestate_identity, &error)
            : nds_savestate_load_core(path, g_savestate_identity, &error);
        if (!ok) return "{\"ok\":false,\"code\":\"snapshot_failed\",\"error\":\"" + json_escape(error) + "\"}";
        if (cmd == "state_load") nds_savestate_reset_host_history();
        return "{\"ok\":true}";
    }
    if (cmd == "owner_review") {
        if (!g_play_mode || !nds_frontend_owner_review_enabled())
            return "{\"ok\":false,\"code\":\"review_disabled\",\"error\":\"start interactive mode with NDS_OWNER_REVIEW=1\"}";
        const std::string action = json_str(line, "action");
        if (action != "pause" && action != "play" && action != "status")
            return "{\"ok\":false,\"code\":\"invalid_action\",\"error\":\"owner_review action must be pause, play or status\"}";
        std::string error;
        if (action == "pause" && !nds_wifi_savestate_allowed(&error))
            return "{\"ok\":false,\"code\":\"network_active\",\"error\":\"" + json_escape(error) + "\"}";
        if (action != "status") nds_frontend_owner_review_pause(action == "pause");
        return std::string("{\"ok\":true,\"paused\":") +
            (nds_frontend_owner_review_paused() ? "true" : "false") +
            ",\"frame\":" + std::to_string(nds_event_counts().vblank9) + "}";
    }
    if (cmd == "event_counts") return counts_json();
    if (cmd == "cartridge") {
        uint32_t max = static_cast<uint32_t>(json_u64(line, "max", 128));
        return cartridge_json(max);
    }
    if (cmd == "audio_samples") {
        const uint64_t start = json_u64(line, "start", 0);
        uint32_t count = static_cast<uint32_t>(json_u64(line, "count", 1024));
        if (count > 4096u) count = 4096u;
        const uint64_t produced = nds_spu_debug_output_produced();
        const uint64_t oldest = nds_spu_debug_output_oldest();
        if (start < oldest)
            return "{\"error\":\"audio start is no longer retained\"}";
        std::vector<int16_t> samples(count * 2u);
        const uint32_t copied = nds_spu_debug_copy_output(
            start, samples.data(), count);
        std::string pcm;
        pcm.reserve(copied * 8u);
        for (uint32_t i = 0; i < copied * 2u; ++i) {
            const uint16_t value = static_cast<uint16_t>(samples[i]);
            const uint8_t bytes[2] = {
                static_cast<uint8_t>(value),
                static_cast<uint8_t>(value >> 8),
            };
            append_hex(pcm, bytes, sizeof(bytes));
        }
        return "{\"start\":" + std::to_string(start) +
            ",\"count\":" + std::to_string(copied) +
            ",\"oldest\":" + std::to_string(oldest) +
            ",\"produced\":" + std::to_string(produced) +
            ",\"pcm_s16le\":\"" + pcm + "\"}";
    }
    if (cmd == "static_coverage") {
        const Tier3Stats s = tier3_stats();
        char buf[320];
        std::snprintf(buf, sizeof(buf),
            "{\"tier3_entries9\":%llu,\"tier3_entries7\":%llu,"
            "\"tier3_insns9\":%llu,\"tier3_insns7\":%llu,"
            "\"clean_ram_rejects9\":%llu,\"clean_ram_rejects7\":%llu,"
            "\"canonical_entries9\":%llu,\"canonical_entries7\":%llu}",
            (unsigned long long)s.entries[0],
            (unsigned long long)s.entries[1],
            (unsigned long long)s.instructions[0],
            (unsigned long long)s.instructions[1],
            (unsigned long long)s.clean_ram_rejects[0],
            (unsigned long long)s.clean_ram_rejects[1],
            (unsigned long long)s.canonical_entries[0],
            (unsigned long long)s.canonical_entries[1]);
        return buf;
    }
    if (cmd == "force_tier3") {
        // Phase-scoped forcing (beads-yjp.42). Booting an entire route through
        // the interpreter costs far more wall time than the phase under study,
        // so the harness boots faithfully, drives to the phase it wants, then
        // flips the selector here and measures. Toggling is a single bool
        // store: the selector applies AFTER the dispatch-cache lookup, so no
        // cache or epoch invalidation is required and this is safe from the
        // debug-server thread. Omit "on" to read the state without changing it.
        if (line.find("\"on\"") != std::string::npos)
            g_nds_force_tier3 = json_u64(line, "on", 0) != 0;
        char buf[128];
        std::snprintf(buf, sizeof(buf),
            "{\"forced_tier3\":%s,\"forced_tier3_misses\":%llu}",
            g_nds_force_tier3 ? "true" : "false",
            (unsigned long long)g_nds_force_tier3_misses);
        return buf;
    }
    if (cmd == "exec_provenance") {
        const int cpu = json_u64(line, "cpu", 9) == 7 ? 7 : 9;
        const uint32_t addr = static_cast<uint32_t>(json_u64(line, "addr", 0));
        const BusExecProvenance p = bus_debug_exec_provenance(cpu, addr);
        char buf[160];
        std::snprintf(buf, sizeof(buf),
            "{\"cpu\":%d,\"addr\":%u,\"writable\":%s,"
            "\"written\":%s,\"generation\":%u}",
            cpu, addr, p.writable ? "true" : "false",
            p.written ? "true" : "false", p.generation);
        return buf;
    }
    if (cmd == "tier3_coverage") {
        uint32_t max = static_cast<uint32_t>(json_u64(line, "max", 65536));
        if (max > 262144u) max = 262144u;
        std::vector<Tier3CoverageEntry> entries(max);
        const uint32_t count = tier3_coverage_copy(entries.data(), max);
        std::string out = "{\"entries\":[";
        for (uint32_t i = 0; i < count; ++i) {
            char b[192];
            std::snprintf(b, sizeof(b),
                "%s{\"cpu\":%u,\"pc\":%u,\"thumb\":%u,"
                "\"kind\":%u,\"caller\":%u,\"hits\":%llu}",
                i ? "," : "", entries[i].cpu ? 7u : 9u,
                entries[i].pc, entries[i].thumb, entries[i].kind,
                entries[i].caller, (unsigned long long)entries[i].hits);
            out += b;
        }
        out += "]}";
        return out;
    }
    // Dump the Tier-3 coverage manifest on demand. Serve mode never exits its
    // accept loop (debug_serve only unwinds on a fatal backend failure), so the
    // exit-path write in main.cpp never runs for a TCP-driven route and every
    // harness-captured session used to lose its manifest. Querying for it fits
    // the DEBUG.md model anyway: the capture ring is always on, and a probe asks
    // for the window it wants rather than arming anything.
    //
    // Pass the path with forward slashes. The request parser here is a flat
    // hand-rolled scanner that does not unescape, so a Windows path sent as
    // JSON arrives with its backslashes still doubled. Both Windows and POSIX
    // collapse the duplicate separators so the file lands correctly, but the
    // echoed path reads oddly -- forward slashes avoid the whole question.
    if (cmd == "coverage_manifest") {
        const std::string path = json_str(line, "path");
        if (path.empty()) return "{\"error\":\"coverage_manifest needs a path\"}";
        char error[256] = {};
        if (!coverage_manifest_write(path.c_str(), error, sizeof(error))) {
            return "{\"ok\":false,\"error\":\"" +
                   json_escape(error) + "\"}";
        }
        const CoveragePageStats pages = coverage_page_stats();
        std::string out = "{\"ok\":true,\"path\":\"" +
                          json_escape(path) + "\"";
        out += ",\"captured\":" + std::to_string(pages.captured);
        out += ",\"bytes\":" + std::to_string(pages.bytes);
        out += ",\"dropped\":" + std::to_string(pages.dropped);
        out += ",\"replaced\":" + std::to_string(pages.replaced);
        out += ",\"revisits\":" + std::to_string(pages.revisits);
        return out + "}";
    }
    if (cmd == "live_overlay_status") {
        // The unconditional body, not the scheduler's countdown gate: a probe
        // asking for status wants the state as of now, including whatever a
        // finished compiler child has left to be drained.
        live_overlay_poll_now();
        return live_overlay_status_json();
    }
    if (cmd == "live_overlay_diagnostics") {
        return live_overlay_diagnostics_json(
            static_cast<uint32_t>(json_u64(line, "count", 256)));
    }
    if (cmd == "live_overlay_trigger") {
        const bool ok = live_overlay_trigger_now();
        return std::string("{\"ok\":") + (ok ? "true" : "false") +
            ",\"status\":" + live_overlay_status_json() + "}";
    }
    if (cmd == "rtc_state") {
        NdsRtcDebugState s{};
        nds_rtc_debug_state(&s);
        char buf[256];
        std::snprintf(buf, sizeof(buf),
            "{\"io\":%u,\"status1\":%u,\"status2\":%u,"
            "\"datetime\":[%u,%u,%u,%u,%u,%u,%u]}",
            s.io, s.status1, s.status2,
            s.datetime[0], s.datetime[1], s.datetime[2], s.datetime[3],
            s.datetime[4], s.datetime[5], s.datetime[6]);
        return buf;
    }
    if (cmd == "spi_sample") {
        NdsSpiTraceEntry e{};
        const uint64_t count = json_u64(line, "count", 0);
        if (!nds_spi_trace_get(count, &e)) return "{\"found\":false}";
        char buf[256];
        std::snprintf(buf, sizeof(buf),
            "{\"found\":true,\"count\":%llu,\"sys\":%llu,\"cyc9\":%llu,"
            "\"cyc7\":%llu,\"insn7\":%llu,\"pc\":%u,\"value\":%u}",
            (unsigned long long)e.count, (unsigned long long)e.sys,
            (unsigned long long)e.cyc9, (unsigned long long)e.cyc7,
            (unsigned long long)e.insn7, e.pc, e.value);
        return buf;
    }
    if (cmd == "irq_sample") {
        const int cpu = json_u64(line, "cpu", 9) == 7 ? 1 : 0;
        const uint64_t count = json_u64(line, "count", 0);
        NdsIrqTraceEntry e{};
        if (!nds_irq_trace_get(cpu, count, &e)) return "{\"found\":false}";
        char buf[256];
        std::snprintf(buf, sizeof(buf),
            "{\"found\":true,\"count\":%llu,\"sys\":%llu,\"cyc9\":%llu,"
            "\"cyc7\":%llu,\"insn\":%llu,\"return_address\":%u,"
            "\"pending\":%u,\"wifi_if\":%u,\"wifi_ie\":%u}",
            (unsigned long long)e.count, (unsigned long long)e.sys,
            (unsigned long long)e.cyc9, (unsigned long long)e.cyc7,
            (unsigned long long)e.insn, e.return_address, e.pending,
            e.wifi_if, e.wifi_ie);
        return buf;
    }
    if (cmd == "gx_state") {
        NdsGxStateSnapshot s{};
        nds_gpu3d_state(&s);
        char buf[640];
        std::snprintf(buf, sizeof(buf),
            "{\"geometry_enabled\":%u,\"rendering_enabled\":%u,"
            "\"gxstat\":%u,\"cycle_count\":%d,\"fifo_level\":%u,"
            "\"pipe_level\":%u,\"num_polygons\":%u,\"num_vertices\":%u,"
            "\"flush_request\":%u,\"num_commands\":%u,\"cur_command\":%u,"
            "\"param_count\":%u,\"total_params\":%u,"
            "\"viewport_x0\":%u,\"viewport_y0\":%u,\"viewport_x1\":%u,"
            "\"viewport_y1\":%u,\"viewport_width\":%u,"
            "\"viewport_height\":%u,\"render_width\":%u,"
            "\"guest_wide_projection\":%u}",
            s.geometry_enabled, s.rendering_enabled, s.gxstat,
            s.cycle_count, s.fifo_level, s.pipe_level,
            s.num_polygons, s.num_vertices, s.flush_request,
            s.num_commands, s.cur_command, s.param_count, s.total_params,
            s.viewport[0], s.viewport[1], s.viewport[2], s.viewport[3],
            s.viewport[4], s.viewport[5], s.render_width,
            s.guest_wide_projection);
        return buf;
    }
    if (cmd == "gx_polygon") {
        const uint64_t index = json_u64(line, "index", UINT64_MAX);
        NdsGpu3dPolygonSnapshot polygon{};
        if (index > UINT32_MAX ||
            !nds_gpu3d_render_polygon(static_cast<uint32_t>(index),
                                      &polygon)) {
            return "{\"found\":false,\"count\":" +
                std::to_string(nds_gpu3d_render_polygon_count()) + "}";
        }
        char result[512];
        std::snprintf(
            result, sizeof(result),
            "{\"found\":true,\"count\":%u,\"index\":%llu,"
            "\"submission_index\":%u,\"vertex_count\":%u,"
            "\"attr\":%u,\"tex_param\":%u,\"tex_palette\":%u,"
            "\"min_x\":%d,\"max_x\":%d,\"min_y\":%d,\"max_y\":%d,"
            "\"min_z\":%u,\"max_z\":%u,"
            "\"min_s\":%d,\"max_s\":%d,\"min_t\":%d,\"max_t\":%d}",
            nds_gpu3d_render_polygon_count(),
            static_cast<unsigned long long>(index),
            polygon.submission_index, polygon.vertex_count,
            polygon.attr, polygon.tex_param, polygon.tex_palette,
            polygon.min_x, polygon.max_x, polygon.min_y, polygon.max_y,
            polygon.min_z, polygon.max_z,
            polygon.min_s, polygon.max_s, polygon.min_t, polygon.max_t);
        return result;
    }
    if (cmd == "gx_polygons") {
        const uint32_t count = nds_gpu3d_render_polygon_count();
        std::string result =
            "{\"count\":" + std::to_string(count) + ",\"polygons\":[";
        for (uint32_t index = 0; index < count; ++index) {
            NdsGpu3dPolygonSnapshot polygon{};
            if (!nds_gpu3d_render_polygon(index, &polygon)) continue;
            if (result.back() != '[') result += ',';
            result +=
                "{\"index\":" + std::to_string(index) +
                ",\"submission_index\":" +
                    std::to_string(polygon.submission_index) +
                ",\"vertex_count\":" +
                    std::to_string(polygon.vertex_count) +
                ",\"attr\":" + std::to_string(polygon.attr) +
                ",\"tex_param\":" + std::to_string(polygon.tex_param) +
                ",\"tex_palette\":" +
                    std::to_string(polygon.tex_palette) +
                ",\"min_x\":" + std::to_string(polygon.min_x) +
                ",\"max_x\":" + std::to_string(polygon.max_x) +
                ",\"min_y\":" + std::to_string(polygon.min_y) +
                ",\"max_y\":" + std::to_string(polygon.max_y) +
                ",\"min_z\":" + std::to_string(polygon.min_z) +
                ",\"max_z\":" + std::to_string(polygon.max_z) +
                ",\"min_s\":" + std::to_string(polygon.min_s) +
                ",\"max_s\":" + std::to_string(polygon.max_s) +
                ",\"min_t\":" + std::to_string(polygon.min_t) +
                ",\"max_t\":" + std::to_string(polygon.max_t) + "}";
        }
        result += "]}";
        return result;
    }
    if (cmd == "gx_write_sample") {
        const uint64_t count = json_u64(line, "count", 0);
        if (count == 0) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "{\"latest\":%llu}",
                (unsigned long long)nds_gpu3d_write_trace_count());
            return buf;
        }
        NdsGxWriteTraceEntry e{};
        if (!nds_gpu3d_write_trace_get(count, &e)) return "{\"found\":false}";
        char buf[384];
        std::snprintf(buf, sizeof(buf),
            "{\"found\":true,\"count\":%llu,\"arm9\":%llu,\"addr\":%u,"
            "\"val\":%u,\"width\":%u,\"geometry_enabled\":%u,\"gxstat\":%u,"
            "\"pipe_level\":%u,\"gxstat_after\":%u,\"pipe_after\":%u}",
            (unsigned long long)e.count, (unsigned long long)e.arm9_cycles,
            e.addr, e.val, e.width, e.geometry_enabled, e.gxstat,
            e.pipe_level, e.gxstat_after, e.pipe_after);
        return buf;
    }
    if (cmd == "gx_run_sample") {
        const uint64_t count = json_u64(line, "count", 0);
        if (count == 0) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "{\"latest\":%llu}",
                (unsigned long long)nds_gpu3d_run_trace_count());
            return buf;
        }
        NdsGxRunTraceEntry e{};
        if (!nds_gpu3d_run_trace_get(count, &e)) return "{\"found\":false}";
        char buf[256];
        std::snprintf(buf, sizeof(buf),
            "{\"found\":true,\"count\":%llu,\"arm9\":%llu,"
            "\"stat_before\":%u,\"stat_after\":%u,\"cc_before\":%d,"
            "\"cc_after\":%d}",
            (unsigned long long)e.count, (unsigned long long)e.arm9_cycles,
            e.gxstat_before, e.gxstat_after,
            e.cycle_count_before, e.cycle_count_after);
        return buf;
    }
    if (cmd == "dma_sample") {
        const uint64_t count = json_u64(line, "count", 0);
        if (count == 0) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "{\"latest\":%llu}",
                (unsigned long long)nds_dma_trace_count());
            return buf;
        }
        NdsDmaTraceEntry e{};
        if (!nds_dma_trace_get(count, &e)) return "{\"found\":false}";
        char buf[320];
        std::snprintf(buf, sizeof(buf),
            "{\"found\":true,\"count\":%llu,\"sys\":%llu,\"cyc\":%llu,"
            "\"insn\":%llu,\"cpu\":%u,\"ch\":%u,\"cnt\":%u,\"src\":%u,"
            "\"dst\":%u,\"start_mode\":%u}",
            (unsigned long long)e.count, (unsigned long long)e.sys,
            (unsigned long long)e.cyc, (unsigned long long)e.insn,
            e.cpu, e.ch, e.cnt, e.src, e.dst, e.start_mode);
        return buf;
    }
    if (cmd == "insn_sample") {
        const int cpu = json_u64(line, "cpu", 9) == 7 ? 1 : 0;
        const uint64_t count = json_u64(line, "count", 0);
        NdsInsnTraceEntry e{};
        if (!nds_insn_trace_get(cpu, count, &e)) return "{\"found\":false}";
        char buf[320];
        std::snprintf(buf, sizeof(buf),
            "{\"found\":true,\"count\":%llu,\"sys\":%llu,\"cycles\":%llu,"
            "\"pc\":%u,\"cpsr\":%u,\"pending\":%u,\"r\":[",
            (unsigned long long)e.count, (unsigned long long)e.sys,
            (unsigned long long)e.cycles, e.pc, e.cpsr, e.pending);
        std::string out = buf;
        for (int i = 0; i < 15; ++i) {
            if (i) out += ',';
            out += std::to_string(e.r[i]);
        }
        return out + "]}";
    }
    if (cmd == "fifo_sample") {
        const int cpu = json_u64(line, "cpu", 9) == 7 ? 1 : 0;
        const uint64_t count = json_u64(line, "count", 0);
        NdsFifoTraceEntry e{};
        if (!nds_fifo_trace_get(cpu, count, &e)) return "{\"found\":false}";
        char buf[320];
        std::snprintf(buf, sizeof(buf),
            "{\"found\":true,\"count\":%llu,\"sys\":%llu,\"cyc9\":%llu,"
            "\"cyc7\":%llu,\"insn9\":%llu,\"insn7\":%llu,\"value\":%u}",
            (unsigned long long)e.count, (unsigned long long)e.sys,
            (unsigned long long)e.cyc9, (unsigned long long)e.cyc7,
            (unsigned long long)e.insn9, (unsigned long long)e.insn7, e.value);
        return buf;
    }
    // ── Network event ring (Wiimmfi M0) ─────────────────────────────────
    // Read-only ring queries, same "by ordinal" / "most recent N" idioms as
    // the rest of this group above. No call site pushes into the ring yet
    // (Wi-Fi device/AP/bridge/backend are later phases), so a normal run
    // will see an empty ring here — {"latest":0}, {"found":false} for any
    // nonzero count, and zero entries from net_ring_dump. That is the
    // correct, expected shape of an inert-but-present query surface, not an
    // error. None of these three commands advance execution, so none of
    // them belong in the play-mode execution guard below.
    if (cmd == "net_sample") {
        const uint64_t count = json_u64(line, "count", 0);
        if (count == 0) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "{\"latest\":%llu}",
                (unsigned long long)net_ring_latest());
            return buf;
        }
        NdsNetTraceEntry e{};
        if (!net_ring_get(count, &e)) return "{\"found\":false}";
        std::string src_mac_hex, dst_mac_hex;
        append_hex(src_mac_hex, e.src_mac, sizeof(e.src_mac));
        append_hex(dst_mac_hex, e.dst_mac, sizeof(e.dst_mac));
        char buf[512];
        std::snprintf(buf, sizeof(buf),
            "{\"found\":true,\"count\":%llu,\"sys\":%llu,\"cyc9\":%llu,"
            "\"cyc7\":%llu,\"insn9\":%llu,\"insn7\":%llu,\"arm9_pc\":%u,"
            "\"arm7_pc\":%u,\"kind\":\"%s\",\"direction\":%u,"
            "\"wifi_reg\":%u,\"wifi_value\":%u,\"src_mac\":\"%s\","
            "\"dst_mac\":\"%s\",\"src_ipv4\":%u,\"dst_ipv4\":%u,"
            "\"src_port\":%u,\"dst_port\":%u,\"payload_len\":%u,\"aux\":%u",
            (unsigned long long)e.count, (unsigned long long)e.sys,
            (unsigned long long)e.cyc9, (unsigned long long)e.cyc7,
            (unsigned long long)e.insn9, (unsigned long long)e.insn7,
            e.arm9_pc, e.arm7_pc, nds_net_event_kind_name(e.kind),
            e.direction, e.wifi_reg, e.wifi_value, src_mac_hex.c_str(),
            dst_mac_hex.c_str(), e.src_ipv4, e.dst_ipv4, e.src_port,
            e.dst_port, e.payload_len, e.aux);
        std::string out = buf;
        if (e.has_hostname) {
            char hostname[kNetHostnameMaxLen] = {};
            if (net_ring_get_hostname(e.count, hostname, sizeof(hostname)))
                out += ",\"hostname\":\"" + std::string(hostname) + "\"";
        }
        out += "}";
        return out;
    }
    if (cmd == "net_ring_dump") {
        uint32_t max = static_cast<uint32_t>(json_u64(line, "max", 128));
        if (max > 4096) max = 4096;
        const std::string filter_str = json_str(line, "filter", "all");
        uint8_t filter = NDS_NET_EVENT_KIND_COUNT;
        if (!nds_net_event_kind_parse(filter_str.c_str(), &filter))
            return "{\"error\":\"unknown filter '" + filter_str + "'\"}";
        std::vector<NdsNetTraceEntry> ev(max ? max : 1);
        const uint32_t count =
            max ? net_ring_copy_recent(ev.data(), max, filter) : 0;
        std::string out = "{\"events\":[";
        for (uint32_t i = 0; i < count; ++i) {
            const NdsNetTraceEntry& e = ev[i];
            std::string src_mac_hex, dst_mac_hex;
            append_hex(src_mac_hex, e.src_mac, sizeof(e.src_mac));
            append_hex(dst_mac_hex, e.dst_mac, sizeof(e.dst_mac));
            char b[512];
            std::snprintf(b, sizeof(b),
                "%s{\"count\":%llu,\"sys\":%llu,\"cyc9\":%llu,\"cyc7\":%llu,"
                "\"insn9\":%llu,\"insn7\":%llu,\"arm9_pc\":%u,\"arm7_pc\":%u,"
                "\"kind\":\"%s\",\"direction\":%u,\"wifi_reg\":%u,"
                "\"wifi_value\":%u,\"src_mac\":\"%s\",\"dst_mac\":\"%s\","
                "\"src_ipv4\":%u,\"dst_ipv4\":%u,\"src_port\":%u,"
                "\"dst_port\":%u,\"payload_len\":%u,\"aux\":%u",
                i ? "," : "", (unsigned long long)e.count,
                (unsigned long long)e.sys, (unsigned long long)e.cyc9,
                (unsigned long long)e.cyc7, (unsigned long long)e.insn9,
                (unsigned long long)e.insn7, e.arm9_pc, e.arm7_pc,
                nds_net_event_kind_name(e.kind), e.direction, e.wifi_reg,
                e.wifi_value, src_mac_hex.c_str(), dst_mac_hex.c_str(),
                e.src_ipv4, e.dst_ipv4, e.src_port, e.dst_port,
                e.payload_len, e.aux);
            out += b;
            // Same convention as net_sample: attach the hostname (DNS
            // events only) as an extra JSON field rather than a raw C
            // buffer append, so a filtered dns_query/dns_response dump is
            // actually useful without a second net_sample round trip per
            // entry.
            if (e.has_hostname) {
                char hostname[kNetHostnameMaxLen] = {};
                if (net_ring_get_hostname(e.count, hostname, sizeof(hostname)))
                    out += ",\"hostname\":\"" + std::string(hostname) + "\"";
            }
            out += "}";
        }
        out += "]}";
        return out;
    }
    if (cmd == "net_progress") {
        NdsNetConnectionProgress progress{};
        net_ring_progress(&progress);
        std::string out = "{\"last_event\":";
        out += std::to_string(progress.last_event_sys);
        out += ",\"counts\":{";
        for (uint8_t kind = 0; kind < NDS_NET_EVENT_KIND_COUNT; ++kind) {
            if (kind != 0u) out += ",";
            out += "\"";
            out += nds_net_event_kind_name(kind);
            out += "\":";
            out += std::to_string(progress.events[kind]);
        }
        out += "}}";
        return out;
    }
    if (cmd == "local_mp_stats") {
        NdsLocalMpStats mp{};
        const bool has = nds_wifi_local_mp_stats(&mp);
        char buf[512];
        std::snprintf(buf, sizeof(buf),
            "{\"attached\":%s,\"enabled\":%s,"
            "\"frames_sent\":%llu,\"frames_received\":%llu,"
            "\"recv_replies_calls\":%llu,\"recv_replies_timeouts\":%llu,"
            "\"recv_replies_wait_us\":%llu,"
            "\"recv_host_calls\":%llu,\"recv_host_timeouts\":%llu,"
            "\"recv_host_wait_us\":%llu,\"stale_reply_drops\":%llu}",
            has ? "true" : "false",
            has && mp.enabled ? "true" : "false",
            (unsigned long long)mp.frames_sent,
            (unsigned long long)mp.frames_received,
            (unsigned long long)mp.recv_replies_calls,
            (unsigned long long)mp.recv_replies_timeouts,
            (unsigned long long)mp.recv_replies_wait_us,
            (unsigned long long)mp.recv_host_calls,
            (unsigned long long)mp.recv_host_timeouts,
            (unsigned long long)mp.recv_host_wait_us,
            (unsigned long long)mp.stale_reply_drops);
        std::string out(buf);
        out.pop_back();  // strip closing brace to append the histograms
        auto append_hist = [&out](const char* name, const uint64_t* v) {
            out += ",\"";
            out += name;
            out += "\":[";
            for (int i = 0; i < 7; ++i) {
                if (i) out += ",";
                out += std::to_string(v[i]);
            }
            out += "]";
        };
        append_hist("reply_latency_ms", mp.reply_latency_ms);
        append_hist("turnaround_ms", mp.turnaround_ms);
        out += "}";
        return out;
    }
    if (cmd == "net_state") {
        NdsNetRingState st{};
        net_ring_debug_state(&st);
        NdsWifiNetworkState net{};
        const bool has_net = nds_wifi_network_state(&net);
        const std::string wfc_dns_ip =
            has_net ? ipv4_host_order_string(net.wfc_dns_ipv4) : "0.0.0.0";
        char buf[512];
        std::snprintf(buf, sizeof(buf),
            "{\"produced\":%llu,\"oldest\":%llu,\"capacity\":%u,"
            "\"wifi_attached\":%s,\"network_enabled\":%s,"
            "\"backend\":\"%s\",\"live_backend_active\":%s,"
            "\"replay_backend_active\":%s,\"worker_active\":%s,"
            "\"wfc_enabled\":%s,\"wfc_dns_ipv4\":%u,"
            "\"wfc_dns_ip\":\"%s\","
            "\"pcap_adapter_selected\":%s",
            (unsigned long long)st.produced, (unsigned long long)st.oldest,
            st.capacity,
            has_net && net.attached ? "true" : "false",
            has_net && net.network_enabled ? "true" : "false",
            has_net ? net_backend_name(net.backend) : "none",
            has_net && net.live_backend_active ? "true" : "false",
            has_net && net.replay_backend_active ? "true" : "false",
            has_net && net.worker_active ? "true" : "false",
            has_net && net.wfc_enabled ? "true" : "false",
            has_net ? net.wfc_dns_ipv4 : 0u,
            wfc_dns_ip.c_str(),
            has_net && net.pcap_adapter_selected ? "true" : "false");
        std::string out = buf;
        if (has_net) {
            out += ",\"pcap_adapter_requested\":\"" +
                   json_escape(net.pcap_adapter_requested) + "\"";
            out += ",\"pcap_device_name\":\"" +
                   json_escape(net.pcap_device_name) + "\"";
            out += ",\"pcap_friendly_name\":\"" +
                   json_escape(net.pcap_friendly_name) + "\"";
            out += ",\"pcap_description\":\"" +
                   json_escape(net.pcap_description) + "\"";
            out += ",\"pcap_ipv4\":\"" +
                   json_escape(net.pcap_ipv4) + "\"";
        }
        out += "}";
        return out;
    }
    if (cmd == "net_replay_status") {
        // Wiimmfi M8: live query, mid-session -- never wait for the
        // process to exit to learn a replay's outcome (this project's own
        // always-on-ring philosophy, DEBUG.md: query the live state, don't
        // arm-then-capture). Does not advance execution, so it does not
        // belong in the play-mode execution guard either.
        NdsNetReplayStatus st{};
        if (!nds_wifi_replay_status(&st)) return "{\"active\":false}";
        char buf[320];
        std::snprintf(buf, sizeof(buf),
            "{\"active\":true,\"mismatch\":%s,\"tx_matched\":%llu,"
            "\"tx_total\":%llu,\"rx_delivered\":%llu,\"rx_total\":%llu",
            st.mismatch ? "true" : "false",
            (unsigned long long)st.tx_matched, (unsigned long long)st.tx_total,
            (unsigned long long)st.rx_delivered, (unsigned long long)st.rx_total);
        std::string out = buf;
        if (st.mismatch) {
            char mbuf[384];
            std::snprintf(mbuf, sizeof(mbuf),
                ",\"mismatch_tx_frame_index\":%llu,\"mismatch_guest_cycle\":%llu,"
                "\"mismatch_arm9_pc\":%u,\"mismatch_arm7_pc\":%u,"
                "\"mismatch_reason\":\"%s\"",
                (unsigned long long)st.mismatch_tx_frame_index,
                (unsigned long long)st.mismatch_guest_cycle,
                st.mismatch_arm9_pc, st.mismatch_arm7_pc,
                st.mismatch_reason.c_str());
            out += mbuf;
        }
        out += "}";
        return out;
    }
    if (cmd == "firmware_dump") {
        // Read-only export of the private in-memory firmware image. This is
        // used by WFC setup flows that intentionally end by powering the DS
        // off after saving connection settings. The caller owns where the
        // bytes are written; do not publish dumps containing real console
        // identity or service configuration.
        const uint8_t* data = nds_firmware_bytes();
        const uint32_t size = nds_firmware_size();
        std::string hex;
        if (data && size) append_hex(hex, data, size);
        return "{\"size\":" + std::to_string(size) +
               ",\"hex\":\"" + hex + "\"}";
    }
    if (cmd == "firmware_replace") {
        // Local-owner operation for M7 prepared-save launches: boot the
        // firmware menu from the pristine dump, then install the guest-written
        // WFC identity bytes before the game reads firmware over SPI.
        std::vector<uint8_t> data;
        if (!parse_hex_bytes(json_str(line, "hex"), data))
            return "{\"error\":\"invalid firmware hex\"}";
        if (!nds_io_replace_firmware(data.data(),
                                     static_cast<uint32_t>(data.size())))
            return "{\"error\":\"firmware image size/persistence failure\"}";
        return "{\"ok\":true,\"size\":" + std::to_string(data.size()) + "}";
    }
    if (cmd == "io_state") return io_state_json();
    if (cmd == "scheduler_state") return scheduler_state_json();
    if (cmd == "frontend_pacing") {
        NdsFrontendPacingStats s{};
        nds_frontend_pacing_stats(&s, json_bool(line, "reset", false));
        std::string out = "{\"armed\":" + std::to_string(s.armed ? 1 : 0) +
            ",\"frequency\":" + std::to_string(s.frequency) +
            ",\"samples\":" + std::to_string(s.samples) +
            ",\"max_interval_ticks\":" + std::to_string(s.max_interval_ticks) +
            ",\"max_emu_ticks\":" + std::to_string(s.max_emu_ticks) +
            ",\"max_present_ticks\":" + std::to_string(s.max_present_ticks) +
            ",\"work_over_budget\":" + std::to_string(s.work_over_budget) +
            ",\"interval_buckets\":[";
        for (unsigned i = 0; i < 6; ++i) {
            if (i) out += ",";
            out += std::to_string(s.interval_buckets[i]);
        }
        out += "],\"histogram_bin_us\":250,\"histogram_overflow_us\":64000,\"work_samples\":" +
            std::to_string(s.work_samples) + ",\"work_at_most_13300us\":" +
            std::to_string(s.work_at_most_13300us);
        for (unsigned type = 0; type < 2; ++type) {
            out += type ? ",\"interval_histogram\":[" : ",\"work_histogram\":[";
            const auto* bins = type ? s.interval_histogram : s.work_histogram;
            for (unsigned i = 0; i < 257; ++i) {
                if (i) out += ",";
                out += std::to_string(bins[i]);
            }
            out += "]";
        }
        return out + "}";
    }
    if (cmd == "frontend_stats") {
        // Cumulative frontend counters; sample twice and diff for fps /
        // phase shares over the window. active=0 → headless (all zeros).
        NdsFrontendLiveStats s{};
        nds_frontend_live_stats(&s);
        return "{\"active\":" + std::to_string(s.active) +
               ",\"frames\":" + std::to_string(s.frames) +
               ",\"emu_ticks\":" + std::to_string(s.emu_ticks) +
               ",\"present_ticks\":" + std::to_string(s.present_ticks) +
               ",\"adaptive_ticks\":" + std::to_string(s.adaptive_ticks) +
               ",\"upload_ticks\":" + std::to_string(s.upload_ticks) +
               ",\"draw_ticks\":" + std::to_string(s.draw_ticks) +
               ",\"swap_ticks\":" + std::to_string(s.swap_ticks) +
               ",\"drain_ticks\":" + std::to_string(s.drain_ticks) +
               ",\"now_ticks\":" + std::to_string(s.now_ticks) +
               ",\"freq\":" + std::to_string(s.freq) +
               ",\"underruns\":" + std::to_string(s.underruns) +
               ",\"real_presents\":" + std::to_string(s.real_presents) +
               ",\"synthetic_presents\":" +
               std::to_string(s.synthetic_presents) +
               ",\"cpu_render_handoff\":" + std::to_string(s.cpu_render_handoff) +
               ",\"cpu_frames_produced\":" + std::to_string(s.cpu_frames_produced) +
               ",\"presented_job\":" + std::to_string(s.presented_job) +
               ",\"presented_system_timestamp\":" + std::to_string(s.presented_system_timestamp) +
               ",\"cpu_worker_cycles\":" + std::to_string(s.cpu_worker_cycles) +
               ",\"cpu_main_requests\":" + std::to_string(s.cpu_main_requests) +
               ",\"cpu_overlap_ticks\":" + std::to_string(s.cpu_overlap_ticks) +
               ",\"cpu_overlap_frames\":" + std::to_string(s.cpu_overlap_frames) +
               ",\"cpu_prefix_cycles\":" + std::to_string(s.cpu_prefix_cycles) + "}";
    }
    if (cmd == "title_patches") {
        const NdsTitlePatchDebugState s = nds_title_patches_debug_state();
        return "{\"mph_adventure_wide_enabled\":" +
               std::to_string(s.mph_adventure_wide_enabled ? 1 : 0) +
               ",\"active\":" +
               std::to_string(s.mph_adventure_wide_active ? 1 : 0) +
               ",\"adaptive_width\":" +
               std::to_string(s.mph_adventure_wide_width) +
               ",\"site_applied\":[" +
               std::to_string(s.mph_adventure_wide_site_applied[0]) + "," +
               std::to_string(s.mph_adventure_wide_site_applied[1]) + "," +
               std::to_string(s.mph_adventure_wide_site_applied[2]) + "," +
               std::to_string(s.mph_adventure_wide_site_applied[3]) + "," +
               std::to_string(s.mph_adventure_wide_site_applied[4]) + "]" +
               ",\"frames_active\":" +
               std::to_string(s.mph_adventure_wide_frames_active) +
               ",\"frames_inactive\":" +
               std::to_string(s.mph_adventure_wide_frames_inactive) +
               ",\"mkds_object_wide_enabled\":" +
               std::to_string(s.mkds_object_wide_enabled ? 1 : 0) +
               ",\"mkds_object_wide_active\":" +
               std::to_string(s.mkds_object_wide_active ? 1 : 0) +
               ",\"mkds_object_wide_applied\":" +
               std::to_string(s.mkds_object_wide_applied) + "}";
    }
    if (cmd == "frontend_input_stats") {
        NdsFrontendInputDebugState s{};
        nds_frontend_input_debug_state(&s);
        return "{\"active\":" + std::to_string(s.active) +
               ",\"mph_prime_controls_available\":" +
               std::to_string(s.mph_prime_controls_available) +
               ",\"mph_prime_controls_active\":" +
               std::to_string(s.mph_prime_controls_active) +
               ",\"virtual_stylus_available\":" +
               std::to_string(s.virtual_stylus_available) +
               ",\"virtual_stylus_active\":" +
               std::to_string(s.virtual_stylus_active) +
               ",\"virtual_stylus_tap_held\":" +
               std::to_string(s.virtual_stylus_tap_held) +
               ",\"relative_mouse_captured\":" +
               std::to_string(s.relative_mouse_captured) +
               ",\"keyboard_pressed\":" +
               std::to_string(s.keyboard_pressed) +
               ",\"mouse_pressed\":" + std::to_string(s.mouse_pressed) +
               ",\"mph_prime_pressed\":" +
               std::to_string(s.mph_prime_pressed) +
               ",\"stick_pressed\":" + std::to_string(s.stick_pressed) +
               ",\"pad_engaged\":" + std::to_string(s.pad_engaged) +
               ",\"pad_aim_writes\":" + std::to_string(s.pad_aim_writes) +
               ",\"published_key_mask\":" +
               std::to_string(s.published_key_mask) +
               ",\"relative_direct_writes\":" +
               std::to_string(s.relative_direct_writes) +
               ",\"mph_prime_key_downs\":" +
               std::to_string(s.mph_prime_key_downs) +
               ",\"mph_prime_mouse_downs\":" +
               std::to_string(s.mph_prime_mouse_downs) +
               ",\"debug_key_events\":" +
               std::to_string(s.debug_key_events) +
               ",\"debug_mouse_button_events\":" +
               std::to_string(s.debug_mouse_button_events) +
               ",\"debug_mouse_motion_events\":" +
               std::to_string(s.debug_mouse_motion_events) +
               ",\"debug_touch_events\":" +
               std::to_string(s.debug_touch_events) +
               ",\"debug_capture_events\":" +
               std::to_string(s.debug_capture_events) +
               ",\"debug_release_events\":" +
               std::to_string(s.debug_release_events) +
               ",\"debug_event_errors\":" +
               std::to_string(s.debug_event_errors) +
               ",\"debug_last_key_scancode\":" +
               std::to_string(s.debug_last_key_scancode) +
               ",\"virtual_stylus_x\":" +
               std::to_string(s.virtual_stylus_x) +
               ",\"virtual_stylus_y\":" +
               std::to_string(s.virtual_stylus_y) +
               ",\"top_window_id\":" + std::to_string(s.top_window_id) +
               ",\"bottom_window_id\":" +
               std::to_string(s.bottom_window_id) +
               ",\"bottom_content_left\":" +
               std::to_string(s.bottom_content_left) +
               ",\"separate\":" + std::to_string(s.separate) + "}";
    }
    if (cmd == "frontend_input") {
        const std::string action = json_str(line, "action");
        bool ok = false;
        if (action == "capture") {
            ok = nds_frontend_debug_capture_mouse();
        } else if (action == "release") {
            ok = nds_frontend_debug_release_mouse();
        } else if (action == "key") {
            ok = nds_frontend_debug_key(
                json_str(line, "key").c_str(),
                json_bool(line, "down", true),
                json_bool(line, "shift", false));
        } else if (action == "mouse") {
            const std::string named = json_str(line, "button");
            uint8_t button = mouse_button_from_string(named);
            if (button == 0)
                button = static_cast<uint8_t>(json_u64(line, "button", 0));
            ok = nds_frontend_debug_mouse_button(
                button, json_bool(line, "down", true));
        } else if (action == "motion") {
            ok = nds_frontend_debug_mouse_motion(
                static_cast<int>(json_i64(line, "dx", 0)),
                static_cast<int>(json_i64(line, "dy", 0)));
        } else if (action == "touch") {
            ok = nds_frontend_debug_touch(
                static_cast<uint16_t>(json_u64(line, "x", 0)),
                static_cast<uint16_t>(json_u64(line, "y", 0)),
                json_bool(line, "down", true));
        } else {
            return "{\"error\":\"unknown frontend_input action\"}";
        }
        return "{\"ok\":" + std::string(ok ? "true" : "false") + "}";
    }
    if (cmd == "frontend_exit") {
        const bool requested = nds_frontend_request_exit();
        return "{\"requested\":" +
               std::to_string(requested ? 1 : 0) + "}";
    }
    if (cmd == "black_band_scan") {
        const bool enabled = json_bool(line, "on", true);
        const bool reset = json_bool(line, "reset", false);
        nds_frontend_black_band_scan(enabled, reset);
        return "{\"enabled\":" + std::to_string(enabled ? 1 : 0) + "}";
    }
    if (cmd == "black_band_capture") {
        NdsFrontendBlackBandCapture capture{};
        nds_frontend_black_band_capture(&capture);
        std::string rgb;
        if (capture.has_capture) {
            rgb.reserve(256u * 192u * 6u);
            for (size_t i = 0; i < 256u * 192u; ++i) {
                const uint32_t px = capture.top_pixels[i];
                const uint8_t c[3] = {
                    static_cast<uint8_t>(px >> 16),
                    static_cast<uint8_t>(px >> 8),
                    static_cast<uint8_t>(px),
                };
                append_hex(rgb, c, sizeof(c));
            }
        }
        return "{\"enabled\":" + std::to_string(capture.enabled) +
               ",\"has_capture\":" + std::to_string(capture.has_capture) +
               ",\"scanned_frames\":" +
               std::to_string(capture.scanned_frames) +
               ",\"band_frames\":" + std::to_string(capture.band_frames) +
               ",\"worst_frame\":" + std::to_string(capture.worst_frame) +
               ",\"worst_system_timestamp\":" +
               std::to_string(capture.worst_system_timestamp) +
               ",\"worst_start_row\":" +
               std::to_string(capture.worst_start_row) +
               ",\"worst_row_count\":" +
               std::to_string(capture.worst_row_count) +
               ",\"w\":256,\"h\":192,\"rgb\":\"" + rgb + "\"}";
    }
    // Query into the always-on presented-frame digest ring (frontend.h). The
    // ring records from process start when NDS_FRAME_HASH=1; this only reads a
    // window out of it, so nothing is armed here and no frame before the probe
    // connected is missing.
    if (cmd == "frame_digests") {
        const uint64_t count = nds_frontend_frame_digest_count();
        const uint64_t from = json_u64(line, "from", 0);
        uint32_t max = static_cast<uint32_t>(json_u64(line, "count", 256));
        if (max > 4096u) max = 4096u;
        std::vector<NdsFrontendFrameDigest> entries(max);
        const uint32_t got =
            nds_frontend_frame_digests(from, max, entries.data());
        std::string out = "{\"enabled\":" +
            std::to_string(nds_frontend_frame_digest_enabled() ? 1 : 0) +
            ",\"count\":" + std::to_string(count) +
            ",\"from\":" + std::to_string(from) +
            ",\"digests\":[";
        for (uint32_t i = 0; i < got; ++i) {
            const NdsFrontendFrameDigest& d = entries[i];
            char b[256];
            std::snprintf(b, sizeof(b),
                "%s{\"frame\":%llu,\"top\":\"%016llx\","
                "\"bottom\":\"%016llx\",\"hd\":\"%016llx\","
                "\"tw\":%u,\"bw\":%u,\"flags\":%u,\"epoch\":%u}",
                i ? "," : "",
                (unsigned long long)d.frame,
                (unsigned long long)d.top_hash,
                (unsigned long long)d.bottom_hash,
                (unsigned long long)d.hd_hash,
                d.top_width, d.bottom_width, d.flags, d.epoch);
            out += b;
        }
        out += "]}";
        return out;
    }
    if (cmd == "framebuffer_sync") {
        NdsFrontendLiveStats stats{};
        nds_frontend_live_stats(&stats);
        if (stats.active) nds_gpu2d_force_cpu_frames(2);
        return "{\"active\":" + std::to_string(stats.active) +
               ",\"frames\":" + std::to_string(stats.frames) + "}";
    }
    if (cmd == "hle_heat") return nds_hle_profile_json();
    if (cmd == "gx_optimizations") {
#if defined(NDS_GX_COMMAND_CACHE)
        return std::string("{\"enabled\":true,\"cache\":") + nds_gpu3d_command_batch_json() + "}";
#else
        return "{\"enabled\":false}";
#endif
    }
    if (cmd == "native_models") {
#if defined(NDS_MKDS_MODEL_HLE)
        return mkds_model::statistics_json();
#else
        return "{\"enabled\":false}";
#endif
    }
    if (cmd == "mph_submit") {
#if defined(NDS_MPH_SUBMIT_HLE)
        const auto c = mph_submit::statistics();
        return std::string("{\"implementation\":\"HLE\",\"profile\":\"mph-submit-hle-v3\",\"rom_supported\":") +
            (c.rom_supported ? "true" : "false") +
            ",\"setup_calls\":" + std::to_string(c.setup_calls) +
            ",\"submit_calls\":" + std::to_string(c.submit_calls) +
            ",\"chunks\":" + std::to_string(c.chunks) +
            ",\"bytes\":" + std::to_string(c.bytes) +
            ",\"waits\":" + std::to_string(c.waits) +
            ",\"completions\":" + std::to_string(c.completions) +
            ",\"dma_batches\":" + std::to_string(c.dma_batches) +
            ",\"command_cache\":" + nds_gpu3d_command_batch_json() + "}";
#else
        return "{\"implementation\":\"LLE\"}";
#endif
    }
    if (cmd == "survivor_frame") {
#if defined(NDS_HAVE_COMPUTE_RENDERER)
        return nds_survivor_host_json();
#else
        return "{\"enabled\":false}";
#endif
    }
    if (cmd == "gpu3d_backend") {
        return std::string("{\"compiled_accelerated_backend\":\"") +
            nds_gpu3d_compiled_accelerated_backend() + "\",\"accelerated_active\":" +
            std::to_string(nds_gpu3d_compute_output_texture() != 0) +
            ",\"internal_scale\":" +
            std::to_string(nds_gpu3d_internal_scale()) + "}";
    }
    if (cmd == "mph_math") {
#if defined(NDS_MPH_MATH_HLE)
        const auto counts = mph_hle::statistics();
        return std::string("{\"implementation\":\"HLE\",\"rom_supported\":") +
            (counts.rom_supported ? "true" : "false") +
            ",\"scale_add_calls\":" + std::to_string(counts.scale_add_calls) +
            ",\"cross_product_calls\":" + std::to_string(counts.cross_product_calls) +
            ",\"transform_translate_calls\":" + std::to_string(counts.transform_translate_calls) +
            ",\"matrix_concat_calls\":" + std::to_string(counts.matrix_concat_calls) + "}";
#else
        return "{\"implementation\":\"LLE\"}";
#endif
    }
    if (cmd == "mkds_hle") {
#if defined(NDS_MKDS_HLE)
        const auto c = mkds_hle::statistics();
        return std::string("{\"implementation\":\"HLE\",\"rom_supported\":") +
            (c.rom_supported ? "true" : "false") +
            ",\"group_mask\":" + std::to_string(c.group_mask) +
            ",\"scale_add\":" + std::to_string(c.scale_add) +
            ",\"cross_product\":" + std::to_string(c.cross_product) +
            ",\"transform_translate\":" + std::to_string(c.transform_translate) +
            ",\"matrix_concat\":" + std::to_string(c.matrix_concat) +
#if defined(NDS_MKDS_STREAM_HLE)
            ",\"stream_calls\":" + std::to_string(mkds_stream::statistics().calls) +
            ",\"stream_batches\":" + std::to_string(mkds_stream::statistics().batches) +
            ",\"stream_bytes\":" + std::to_string(mkds_stream::statistics().bytes) +
            ",\"stream_declines\":" + std::to_string(mkds_stream::statistics().declines) +
#endif
#if defined(NDS_MKDS_PIO_HLE)
            ",\"pio_calls\":" + std::to_string(mkds_card_pio::statistics().calls) +
            ",\"pio_words\":" + std::to_string(mkds_card_pio::statistics().words) +
            ",\"pio_declines\":" + std::to_string(mkds_card_pio::statistics().declines) +
#endif
            "}";
#else
        return "{\"implementation\":\"LLE\"}";
#endif
    }
    if (cmd == "mem_timing_profile") return nds_mem_timing_profile_json();
    if (cmd == "dispatch_stats") return nds_dispatch_stats_json();
    // Counters of the function-native provider; with "events" also its ring and
    // every miss and resume, not only the most frequent ones.
    if (cmd == "function_native") return nds_function_native_json(json_bool(line, "events", false));
    // Cost companion to dispatch_stats: same snapshot-twice-and-subtract
    // model, answering how expensive each class is rather than how often it
    // ran. Cache-path `events` here is the dispatcher-only population; the
    // all-consumers lookup totals are in dispatch_stats.
    if (cmd == "dispatch_timing") return nds_dispatch_timing_json();
    // The emu-time partition (emu_profile.h): where the host time inside
    // NdsFrontendLiveStats::emu_ticks actually goes -- guest execution per
    // CPU, the CPU-side geometry engine, Tier 3, DMA, the 2D raster, the 3D
    // frame boundaries, each device tick, and the round machinery. Exclusive
    // buckets, so they sum; `exact` says whether a bucket needs scaling by
    // rounds/sampled_rounds. Snapshot twice and subtract, like its
    // neighbours -- there is no arm/reset.
    if (cmd == "emu_attrib") return nds_emu_profile_json();
    // WHERE the guest is, the companion question to emu_attrib's "which
    // subsystem is expensive" (pc_profile.h). Always-on per-CPU histograms;
    // read-only, so no execution guard applies and both are answerable in play
    // mode while the frontend owns execution. Whole-run totals -- snapshot
    // twice and subtract for an interval, exactly like its neighbours; there
    // is nothing to arm and nothing to reset.
    //
    // "kind":"park" (the default, and what this command meant before exec
    // existed) is the round-boundary PC, which answers HALT SHARE and is
    // dominated by idle loops. "kind":"exec" is the dispatch-entry PC, which
    // is the one that ranks hot entry points. Defaulting to park keeps every
    // existing probe's meaning byte-for-byte.
    if (cmd == "pc_hot") {
        const int cpu = json_u64(line, "cpu", 9) == 7 ? 1 : 0;
        const NdsPcHotKind kind =
            nds_pc_profile_kind_from_name(json_str(line, "kind").c_str());
        return nds_pc_profile_json(
            kind, cpu, static_cast<unsigned>(json_u64(line, "top", 32)));
    }
    // The HOST side of the same question, and the only surface here that
    // names host symbols at all (host_profile.h). pc_hot says which GUEST
    // code is hot; emu_attrib says which guest-side subsystem is expensive;
    // neither can say whether the ~36 host cycles per guest cycle are going
    // into dispatch lookup, bus decode, an MMIO handler, the scheduler, gpu3d,
    // gpu2d, audio or a generated body. This one can, in every build, for
    // every title, after the fact.
    //
    // Always-on: there is nothing to arm. `window_sec` <= 0 means the whole
    // run (answered from the running leaf histogram); a positive window is
    // answered from the sample ring, scanning back only as far as it reaches.
    // RIPs come back with module + RVA; names need
    // tools/hostprof_symbolize.py against a dump, because the runner does not
    // carry a symbol table.
    if (cmd == "hostprof_top") {
        return nds_hostprof_top_json(
            static_cast<double>(json_i64(line, "window_ms", 0)) / 1000.0,
            static_cast<unsigned>(json_u64(line, "top", 40)));
    }
    // Is the sampler on, at what rate, how much history does it hold, and what
    // is it costing? Asked before trusting a table, and the answer carries the
    // observer's own measured overhead.
    if (cmd == "hostprof_status") return nds_hostprof_status_json();
    if (cmd == "headroom") return nds_headroom_json(json_bool(line,"records",false));
    if (cmd == "native_invalidations") return nds_arm9_native_invalidations_json();
    if (cmd == "arm9_native_compilations") return nds_arm9_native_compilation_json(json_bool(line,"reset",false));
    if (cmd == "arm9_native_prepare") {
        nds_arm9_native_prepare_idle(static_cast<uint32_t>(std::min<uint64_t>(json_u64(line,"budget_us",0),500000)));
        return nds_arm9_native_preparation_json();
    }
    if (cmd == "arm9_native" || cmd == "arm9_native_census") {
#if defined(NDS_ARM9_DYNARMIC)
        if(cmd=="arm9_native_census")
            nds_arm9_native_census(json_bool(line,"on",false),json_bool(line,"reset",false));
        return nds_arm9_native_json();
#else
        return "{\"available\":false}";
#endif
    }
    if (cmd == "execution_model") {
        return std::string("{\"ok\":true,\"model\":\"") +
            nds_execution_model_identity() + "\",\"executors\":" + nds_cpu_executor_json() + ",\"native_regions\":" +
            std::to_string(g_nds_region_entries) + ",\"reference_steps\":" +
            std::to_string(g_nds_region_reference_steps) +
            nds_region_diagnostic_fields() +
            ",\"live_wiimmfi_verified\":false}";
    }
    // Write the ring for a window plus the module map (base/size/path of the
    // exe and every loaded module, shard DLLs included) so the RVAs can be
    // symbolized offline. Forward slashes in the path: the request parser is a
    // flat scanner that does not unescape, exactly as for coverage_manifest.
    //
    // window_ms <= 0 dumps the whole resident ring; end_ms_ago shifts the
    // window's end backwards, so an arbitrary [t0,t1] is
    // window_ms = t1-t0, end_ms_ago = now-t1.
    if (cmd == "hostprof_dump") {
        const std::string path = json_str(line, "path");
        if (path.empty()) return "{\"error\":\"hostprof_dump needs a path\"}";
        char error[256] = {};
        std::string extra;
        const double window_sec =
            static_cast<double>(json_i64(line, "window_ms", 0)) / 1000.0;
        const double end_sec_ago =
            static_cast<double>(json_i64(line, "end_ms_ago", 0)) / 1000.0;
        if (!nds_hostprof_dump(path.c_str(), window_sec, end_sec_ago, error,
                               sizeof(error), &extra))
            return "{\"ok\":false,\"error\":\"" + json_escape(error) + "\"}";
        return "{\"ok\":true,\"path\":\"" + json_escape(path) + "\"" + extra +
               "}";
    }
    // B2 direct linking: whether the per-callsite link slots are live
    // right now (they are gated off under deep trace) and how the
    // literal transfers actually resolved. Snapshot-twice-and-subtract
    // like its two neighbours.
    if (cmd == "direct_link") return nds_direct_link_json();
    if (cmd == "cart_save_info") {
        const uint8_t* data = nullptr;
        uint32_t size = 0;
        bool dirty = false;
        if (!nds_io_cartridge_save_snapshot(&data, &size, &dirty))
            return "{\"error\":\"no cartridge save is present\"}";
        (void)data;
        return "{\"size\":" + std::to_string(size) +
            ",\"dirty\":" + std::to_string(dirty ? 1 : 0) + "}";
    }
    if (cmd == "cart_save") {
        const uint8_t* data = nullptr;
        uint32_t size = 0;
        bool dirty = false;
        if (!nds_io_cartridge_save_snapshot(&data, &size, &dirty))
            return "{\"error\":\"no cartridge save is present\"}";
        std::string hex;
        append_hex(hex, data, size);
        return "{\"size\":" + std::to_string(size) +
            ",\"dirty\":" + std::to_string(dirty ? 1 : 0) +
            ",\"hex\":\"" + hex + "\"}";
    }
    if (cmd == "cart_save_flush")
        return std::string("{\"ok\":") +
            (nds_io_flush_cartridge_save() ? "true}" : "false}");
    if (cmd == "profile") {
        // Raw NDS_PROFILE_GPU / NDS_PROFILE_SCHED accumulators (zero unless
        // the corresponding env var armed sampling at process start).
        NdsGpu2dProfile gpu{};
        nds_gpu2d_profile(&gpu);
        NdsGpu3dProfile gpu3d{};
        nds_gpu3d_profile(&gpu3d);
        NdsSchedulerProfile sched{};
        scheduler_profile(&sched);
        const std::string direct_class_frames =
            direct_class_json(gpu.direct_class_frames);
        const std::string adaptive_fallback_frames =
            adaptive_fallback_json(gpu.adaptive_fallback_frames);
        const std::string direct_class_engine_a_ns =
            direct_class_json(gpu.direct_class_engine_a_ns);
        const std::string direct_extra_bg_mask_frames =
            indexed_profile_json(gpu.direct_extra_bg_mask_frames,
                                 NDS_GPU2D_DIRECT_BG_MASK_COUNT);
        const std::string direct_extra_bg_mask_engine_a_ns =
            indexed_profile_json(gpu.direct_extra_bg_mask_engine_a_ns,
                                 NDS_GPU2D_DIRECT_BG_MASK_COUNT);
        const std::string direct_extra_bg_mode_frames =
            indexed_profile_json(gpu.direct_extra_bg_mode_frames,
                                 NDS_GPU2D_DIRECT_BG_MODE_COUNT);
        const std::string direct_extra_effect_frames =
            indexed_profile_json(gpu.direct_extra_effect_frames,
                                 NDS_GPU2D_DIRECT_EFFECT_MODE_COUNT);
        const std::string direct_extra_master_bright_frames =
            indexed_profile_json(gpu.direct_extra_master_bright_frames,
                                 NDS_GPU2D_DIRECT_EFFECT_MODE_COUNT);
        const std::string fence_drains =
            indexed_profile_json(gpu.fence_drains,
                                 NDS_GPU2D_FENCE_CAUSE_COUNT);
        const std::string fenced_lines =
            indexed_profile_json(gpu.fenced_lines,
                                 NDS_GPU2D_FENCE_CAUSE_COUNT);
        return "{\"gpu2d\":{\"threaded_lines\":" +
               std::to_string(gpu.threaded_lines) +
               ",\"inline_lines\":" + std::to_string(gpu.inline_lines) +
               ",\"fence_wait_ns\":" + std::to_string(gpu.fence_wait_ns) +
               ",\"fence_helped_lines\":" +
               std::to_string(gpu.fence_helped_lines) +
               ",\"staged_captures\":" +
               std::to_string(gpu.staged_captures) +
               ",\"adaptive_band_frames\":" +
               std::to_string(gpu.adaptive_band_frames) +
               ",\"adaptive_serial_frames\":" +
               std::to_string(gpu.adaptive_serial_frames) +
               ",\"adaptive_helper_lines\":" +
               std::to_string(gpu.adaptive_helper_lines) +
               ",\"fence_drains\":" + fence_drains +
               ",\"fenced_lines\":" + fenced_lines +
               ",\"render_ns\":" + std::to_string(gpu.render_ns) +
               ",\"engine_a_ns\":" + std::to_string(gpu.engine_ns[0]) +
               ",\"engine_b_ns\":" + std::to_string(gpu.engine_ns[1]) +
               ",\"obj_ns\":" + std::to_string(gpu.obj_ns) +
               ",\"direct_overlay_ns\":" +
               std::to_string(gpu.direct_overlay_ns) +
               ",\"direct_frames\":" +
               std::to_string(gpu.direct_frames) +
               ",\"window_direct_unsupported_lines\":" +
               std::to_string(gpu.window_direct_unsupported_lines) +
               ",\"direct_class_frames\":" + direct_class_frames +
               ",\"adaptive_fallback_frames\":" +
               adaptive_fallback_frames +
               ",\"direct_class_engine_a_ns\":" +
               direct_class_engine_a_ns +
               ",\"hd_frames\":" + std::to_string(gpu.hd_frames) +
               ",\"hd_presented\":" + std::to_string(gpu.hd_presented) +
               ",\"direct_class_transitions\":" +
               std::to_string(gpu.direct_class_transitions) +
               ",\"direct_extra_bg_mask_frames\":" +
               direct_extra_bg_mask_frames +
               ",\"direct_extra_bg_mask_engine_a_ns\":" +
               direct_extra_bg_mask_engine_a_ns +
               ",\"direct_extra_bg_mode_frames\":" +
               direct_extra_bg_mode_frames +
               ",\"direct_extra_effect_frames\":" +
               direct_extra_effect_frames +
               ",\"direct_extra_master_bright_frames\":" +
               direct_extra_master_bright_frames +
               ",\"scanlines\":" + std::to_string(gpu.scanlines) +
               "},\"gpu3d\":{\"vcount215_ns\":" +
               std::to_string(gpu3d.vcount215_ns) +
               ",\"vcount215_calls\":" +
               std::to_string(gpu3d.vcount215_calls) +
               ",\"getline_ns\":" + std::to_string(gpu3d.getline_ns) +
               ",\"getline_calls\":" + std::to_string(gpu3d.getline_calls) +
               ",\"vcount144_ns\":" + std::to_string(gpu3d.vcount144_ns) +
               ",\"vcount144_calls\":" +
               std::to_string(gpu3d.vcount144_calls) +
               ",\"compute_sync_ns\":" +
               std::to_string(gpu3d.compute_sync_ns) +
               ",\"compute_sync_calls\":" +
               std::to_string(gpu3d.compute_sync_calls) +
               ",\"compute_submit_ns\":" +
               std::to_string(gpu3d.compute_submit_ns) +
               ",\"compute_submit_calls\":" +
               std::to_string(gpu3d.compute_submit_calls) +
               ",\"compute_map_ns\":" +
               std::to_string(gpu3d.compute_map_ns) +
               ",\"compute_map_calls\":" +
               std::to_string(gpu3d.compute_map_calls) +
               "},\"sched\":{\"sampled_rounds\":" +
               std::to_string(sched.sampled_rounds) +
               ",\"rounds\":" + std::to_string(sched.rounds) +
               ",\"arm7_wakes\":" + std::to_string(sched.arm7_wakes) +
               ",\"offline_rounds\":" + std::to_string(sched.offline_rounds) +
               ",\"sampled_round_ns\":" + std::to_string(sched.sampled_round_ns) +
               ",\"next_event_ns\":" + std::to_string(sched.next_event_ns) +
               ",\"arm9_ns\":" + std::to_string(sched.arm9_ns) +
               ",\"arm7_ns\":" + std::to_string(sched.arm7_ns) +
               ",\"devices_ns\":" + std::to_string(sched.devices_ns) +
               ",\"display_ns\":" + std::to_string(sched.display_ns) +
               ",\"spu_ns\":" + std::to_string(sched.spu_ns) +
               ",\"wifi_ns\":" + std::to_string(sched.wifi_ns) +
               ",\"rtc_ns\":" + std::to_string(sched.rtc_ns) +
               ",\"sysev_ns\":" + std::to_string(sched.sysev_ns) +
               ",\"switch_ns\":" + std::to_string(sched.switch_ns) +
               ",\"switches\":" + std::to_string(sched.switches) +
               ",\"crs_words\":" + std::to_string(sched.crs_words) + "}}";
    }
    if (cmd == "capture_snapshot") {
        uint64_t texture = 0, palette = 0;
        const bool available = nds_gpu3d_capture_copy_counts(&texture, &palette);
        return std::string("{\"available\":") + (available ? "true" : "false") +
            ",\"texture_bytes_copied\":" + std::to_string(texture) +
            ",\"palette_bytes_copied\":" + std::to_string(palette) + "}";
    }
    if (cmd == "performance_policy") {
#if defined(NDS_LEAN_DIAGNOSTICS)
        constexpr bool lean = true;
#else
        constexpr bool lean = false;
#endif
        constexpr bool periodic = false;
#if defined(NDS_CAPTURE_VIEW_REUSE)
        constexpr bool capture_reuse = true;
#else
        constexpr bool capture_reuse = false;
#endif
        return std::string("{\"lean_diagnostics\":") + (lean ? "true" : "false") +
            ",\"periodic_deadline_cache\":" + (periodic ? "true" : "false") +
            ",\"capture_view_reuse\":" + (capture_reuse ? "true" : "false") +
            ",\"tier3_canonical_state\":" + (tier3_canonical_state_enabled() ? "true" : "false") +
            ",\"instruction_hook_armed\":" + std::to_string(g_insn_hook_armed) +
            ",\"deep_trace\":" + std::to_string(g_runtime_deep_trace) +
            ",\"pc_sampling\":" + (nds_pc_detail::g_enabled ? "true" : "false") +
            ",\"host_sampler\":" + (nds_hostprof_running() ? "true" : "false") +
            ",\"dispatch_modulus\":" + std::to_string(nds_dispatch_timing_modulus()) +
            ",\"emu_modulus\":" + std::to_string(nds_emu_modulus()) + "}";
    }
    if (cmd == "deep_trace") {
        // Query only: development rings are already recording. A request
        // cannot arm player diagnostics or disable development evidence.
        return "{\"deep_trace\":" + std::to_string(g_runtime_deep_trace) + "}";
    }
    if (cmd == "sched_state") {
        NdsSchedulerProfile profile{};
        scheduler_profile(&profile);
        char buf[1536];
        std::snprintf(buf, sizeof(buf),
            "{\"sys\":%llu,\"arm9\":%llu,\"arm7\":%llu,"
            "\"next\":%llu,\"spi\":%llu,\"card\":%llu,"
            "\"slices_late\":%llu,\"cycles_late\":%llu,"
            "\"slices_early\":%llu,\"cycles_early\":%llu,"
            "\"rounds_run\":{\"limit\":%llu,\"deadline\":%llu,\"shortened\":%llu,\"stopped\":%llu},"
            "\"rounds_waited\":{\"limit\":%llu,\"deadline\":%llu,\"timer\":%llu},"
            "\"terminal9\":%s,\"terminal7\":%s,"
            "\"reason9\":\"%s\",\"reason7\":\"%s\"}",
            (unsigned long long)scheduler_system_timestamp(),
            (unsigned long long)scheduler_cpu_cycles(0),
            (unsigned long long)scheduler_cpu_cycles(1),
            (unsigned long long)scheduler_next_event_timestamp(),
            (unsigned long long)nds_debug_spi_deadline(),
            (unsigned long long)nds_debug_card_deadline(),
            (unsigned long long)profile.arm9_slices_late,
            (unsigned long long)profile.arm9_cycles_late,
            (unsigned long long)profile.arm9_slices_early,
            (unsigned long long)profile.arm9_cycles_early,
            (unsigned long long)profile.rounds_run.limit,
            (unsigned long long)profile.rounds_run.deadline,
            (unsigned long long)profile.rounds_run.shortened,
            (unsigned long long)profile.rounds_run.stopped,
            (unsigned long long)profile.rounds_waited.limit,
            (unsigned long long)profile.rounds_waited.deadline,
            (unsigned long long)profile.rounds_waited.timer,
            scheduler_cpu_terminal_halted(0) ? "true" : "false",
            scheduler_cpu_terminal_halted(1) ? "true" : "false",
            scheduler_cpu_halt_reason(0), scheduler_cpu_halt_reason(1));
        return buf;
    }
    // Execution-driving commands are serve-mode only: in play mode the
    // frontend owns execution; a handler advancing the machine here would
    // fight the frame loop. Query the always-on rings / event_counts and
    // sample twice instead.
    if (g_play_mode && (cmd == "run_to_pc" || cmd == "run_to_event" ||
                        cmd == "run_cycles" || cmd == "run_rounds" || cmd == "run_vblanks"))
        return "{\"error\":\"" + cmd + " unavailable in play mode: the "
               "frontend owns execution; query rings/event_counts and sample "
               "twice\"}";
    if (cmd == "run_to_pc") {
        const uint32_t pc = static_cast<uint32_t>(json_u64(line, "pc", 0));
        uint64_t max_rounds = json_u64(line, "max_rounds", 50000000);
        if (!pc) return "{\"error\":\"pc must be nonzero\"}";
        if (max_rounds > 100000000u) max_rounds = 100000000u;
        g_runtime_break_pc = pc;
        // Re-arm site: the break-PC predicate is per-PC, not cycle-based, so
        // a deadline published while it was clear would let the guest run to
        // the slice boundary before noticing it. Debug intervention from
        // another thread must drop the deadline.
        runtime_clear_fast_limit();
        uint64_t rounds = 0;
        const auto more = [&] {
            return !scheduler_cpu_terminal_halted(0) &&
                   !scheduler_cpu_terminal_halted(1) && rounds < max_rounds;
        };
        auto after_round = [&] { ++rounds; return !more(); };
        if (more()) scheduler_run_until(after_round);
        g_runtime_break_pc = 0;
        runtime_clear_fast_limit();
        const bool reached = ((g_cpu.R[15] & ~1u) == (pc & ~1u)) &&
            (scheduler_cpu_terminal_halted(0) || scheduler_cpu_terminal_halted(1));
        return std::string("{\"reached\":") + (reached ? "true" : "false") +
            ",\"rounds\":" + std::to_string(rounds) +
            ",\"reason9\":\"" + scheduler_cpu_halt_reason(0) + "\"" +
            ",\"reason7\":\"" + scheduler_cpu_halt_reason(1) + "\"" +
            ",\"counts\":" + counts_json() + "}";
    }
    if (cmd == "cp15_state") {
        std::string out = "{\"control\":" + std::to_string(g_cp15.control) +
                          ",\"regions\":[";
        for (unsigned i = 0; i < 8; ++i) {
            if (i) out += ',';
            out += std::to_string(cp15_debug_mpu_region(i));
        }
        out += "],\"cache_cfg\":[";
        for (unsigned i = 0; i < 8; ++i) {
            if (i) out += ',';
            out += std::to_string(cp15_debug_cache_cfg(i));
        }
        out += "]}";
        return out;
    }

    if (cmd == "run_to_event") {
        std::string ev = json_str(line, "event");
        uint64_t target = json_u64(line, "count", 0);
        if (nds_event_value(ev.c_str()) == UINT64_MAX)
            return "{\"error\":\"unknown event\"}";

        // Arm the sub-event break so the slice stops AT the Nth event, not at
        // the next round boundary. The loop condition (checked each round)
        // guarantees we exit once the target is reached.
        nds_event_break_arm(ev.c_str(), target);
        const bool instruction_hook = g_insn_hook_armed != 0u;
        uint64_t rounds = 0;
        // Long firmware-menu waits eventually exceed the original fixed 5M
        // scheduler-round ceiling even though both CPUs and devices are still
        // progressing. Keep a defensive cap, but make it an explicit protocol
        // control so a failed run can never masquerade as a CPU divergence.
        uint64_t max_rounds = json_u64(line, "max_rounds", 50000000);
        if (max_rounds > 100000000u) max_rounds = 100000000u;
        // No-progress early-out: if the watched counter has not advanced for
        // this many consecutive rounds the boot has stalled (diverged into an
        // idle loop / halt that never reaches the Nth event), so bail with
        // reached=false instead of grinding to kMaxRounds (minutes). Sized far
        // above the largest legitimate inter-event gap during boot (a few
        // VBlank waits ~ hundreds of rounds); overridable via "stall".
        uint64_t stall_limit = json_u64(line, "stall", 300000);
        uint64_t last_val = nds_event_value(ev.c_str());
        uint64_t last_sys = scheduler_system_timestamp();
        uint64_t last_cyc9 = scheduler_cpu_cycles(0);
        uint64_t last_cyc7 = scheduler_cpu_cycles(1);
        uint64_t stale = 0;
        bool stalled = false;
        bool terminal = false;
        const auto more = [&] {
            return nds_event_value(ev.c_str()) < target && rounds < max_rounds;
        };
        auto after_round = [&] {
            ++rounds;
            uint64_t v = nds_event_value(ev.c_str());
            const uint64_t sys = scheduler_system_timestamp();
            const uint64_t cyc9 = scheduler_cpu_cycles(0);
            const uint64_t cyc7 = scheduler_cpu_cycles(1);
            if (scheduler_cpu_terminal_halted(0) ||
                scheduler_cpu_terminal_halted(1)) {
                terminal = true;
                stalled = true;
                return true;
            }
            if (v > last_val || sys != last_sys ||
                cyc9 != last_cyc9 || cyc7 != last_cyc7) {
                last_val = v;
                last_sys = sys;
                last_cyc9 = cyc9;
                last_cyc7 = cyc7;
                stale = 0;
            } else if (++stale >= stall_limit) {
                stalled = true;
                return true;
            }
            return !more();
        };
        if (more()) scheduler_run_until(after_round);
        nds_event_break_disarm();
        bool reached = nds_event_value(ev.c_str()) >= target;
        bool exhausted = !reached && !stalled && rounds >= max_rounds;
        return std::string("{\"reached\":") + (reached ? "true" : "false") +
            ",\"instruction_hook\":" + (instruction_hook ? "true" : "false") +
            ",\"stalled\":" + (stalled ? "true" : "false") +
            ",\"terminal\":" + (terminal ? "true" : "false") +
            ",\"reason9\":\"" + scheduler_cpu_halt_reason(0) + "\"" +
            ",\"reason7\":\"" + scheduler_cpu_halt_reason(1) + "\"" +
            ",\"exhausted\":" + (exhausted ? "true" : "false") +
            ",\"rounds\":" + std::to_string(rounds) +
            ",\"counts\":" + counts_json() + "}";
    }

    if (cmd == "run_cycles") {
        uint64_t target = json_u64(line, "arm9", 0);
        uint64_t rounds = 0;
        constexpr uint64_t kMaxRounds = 5000000;
        uint64_t before = scheduler_cpu_cycles(0);
        bool more = before < target;
        auto after_round = [&] {
            ++rounds;
            const uint64_t cycles = scheduler_cpu_cycles(0);
            more = cycles != before && cycles < target && rounds < kMaxRounds;
            before = cycles;
            return !more;
        };
        // Again after a halt of the ARM9: only a round without progress ends it.
        while (more) scheduler_run_until(after_round);
        char buf[768];
        std::snprintf(buf, sizeof(buf),
            "{\"reached\":%s,\"cycles\":[%llu,%llu],\"counts\":%s}",
            scheduler_cpu_cycles(0) >= target ? "true" : "false",
            (unsigned long long)scheduler_cpu_cycles(0),
            (unsigned long long)scheduler_cpu_cycles(1),
            counts_json().c_str());
        return buf;
    }

    if (cmd == "run_vblanks") {
        // HLE replaces instructions, so compare equal simulated frames without
        // arming the per-instruction event hook used by run_to_event.
        const uint64_t frames = json_u64(line, "count", 0);
        if (!frames || frames > 6000u) return "{\"error\":\"count must be 1..6000\"}";
        const uint64_t first = nds_event_counts().vblank9;
        uint64_t rounds = 0;
        const auto more = [&] {
            return nds_event_counts().vblank9 - first < frames && rounds < 100000000u &&
                   !scheduler_cpu_terminal_halted(0) && !scheduler_cpu_terminal_halted(1);
        };
        auto after_round = [&] { ++rounds; return !more(); };
        if (more()) scheduler_run_until(after_round);
        return std::string("{\"rounds\":") + std::to_string(rounds) +
            ",\"vblanks\":" + std::to_string(nds_event_counts().vblank9 - first) +
            ",\"terminal\":" +
            ((scheduler_cpu_terminal_halted(0) || scheduler_cpu_terminal_halted(1)) ? "true" : "false") +
            ",\"counts\":" + counts_json() + "}";
    }
    if (cmd == "run_rounds") {
        uint64_t count = json_u64(line, "count", 0);
        constexpr uint64_t kMaxRounds = 5000000;
        if (count > kMaxRounds) count = kMaxRounds;
        uint64_t rounds = 0;
        auto after_round = [&] { return ++rounds == count; };
        // Again after a halt of the ARM9: the count is what was asked for.
        while (rounds < count) scheduler_run_until(after_round);
        char buf[768];
        std::snprintf(buf, sizeof(buf),
            "{\"rounds\":%llu,\"cycles\":[%llu,%llu],\"counts\":%s}",
            (unsigned long long)count,
            (unsigned long long)scheduler_cpu_cycles(0),
            (unsigned long long)scheduler_cpu_cycles(1),
            counts_json().c_str());
        return buf;
    }

    // Always-on palette change ring (vram.cpp): query retained history from a
    // sequence number; nothing is armed. Each event is
    // [seq, frame, line, halfword index, old BGR555, new BGR555].
    if (cmd == "palette_changes") {
        const uint64_t from = json_u64(line, "from", 0);
        uint32_t max = static_cast<uint32_t>(json_u64(line, "count", 1024));
        if (max > 8192u) max = 8192u;
        std::vector<NdsPaletteChange> ev(max);
        const uint32_t got = nds_vram_palette_changes(from, max, ev.data());
        const uint64_t total = nds_vram_palette_change_total();
        const uint64_t oldest = total > NDS_PALETTE_CHANGE_RING
            ? total - NDS_PALETTE_CHANGE_RING : 0u;
        std::string out = "{\"total\":" + std::to_string(total) +
            ",\"oldest\":" + std::to_string(oldest) +
            ",\"frame\":" + std::to_string(nds_io_display_frame()) +
            ",\"events\":[";
        for (uint32_t i = 0; i < got; ++i) {
            char b[96];
            std::snprintf(b, sizeof(b), "%s[%llu,%llu,%u,%u,%u,%u]",
                i ? "," : "", (unsigned long long)ev[i].seq,
                (unsigned long long)ev[i].frame, ev[i].line, ev[i].index,
                ev[i].old_value, ev[i].new_value);
            out += b;
        }
        out += "]}";
        return out;
    }
    // Always-on VRAMCNT remap ring (vram.cpp). Each event is
    // [seq, frame, line, bank, old value, new value].
    if (cmd == "vram_remaps") {
        const uint64_t from = json_u64(line, "from", 0);
        uint32_t max = static_cast<uint32_t>(json_u64(line, "count", 1024));
        if (max > 8192u) max = 8192u;
        std::vector<NdsVramRemap> ev(max);
        const uint32_t got = nds_vram_remaps(from, max, ev.data());
        const uint64_t total = nds_vram_remap_total();
        const uint64_t oldest = total > NDS_VRAM_REMAP_RING
            ? total - NDS_VRAM_REMAP_RING : 0u;
        std::string out = "{\"total\":" + std::to_string(total) +
            ",\"oldest\":" + std::to_string(oldest) +
            ",\"frame\":" + std::to_string(nds_io_display_frame()) +
            ",\"events\":[";
        for (uint32_t i = 0; i < got; ++i) {
            char b[96];
            std::snprintf(b, sizeof(b), "%s[%llu,%llu,%u,%u,%u,%u]",
                i ? "," : "", (unsigned long long)ev[i].seq,
                (unsigned long long)ev[i].frame, ev[i].line, ev[i].bank,
                ev[i].old_value, ev[i].new_value);
            out += b;
        }
        out += "]}";
        return out;
    }
    // Always-on 2D register change ring (gpu2d.cpp). Each event is
    // [seq, frame, line, engine, offset, width, value].
    if (cmd == "gpu2d_reg_changes") {
        const uint64_t from = json_u64(line, "from", 0);
        uint32_t max = static_cast<uint32_t>(json_u64(line, "count", 1024));
        if (max > 8192u) max = 8192u;
        std::vector<NdsGpu2dRegChange> ev(max);
        const uint32_t got = nds_gpu2d_reg_changes(from, max, ev.data());
        const uint64_t total = nds_gpu2d_reg_change_total();
        const uint64_t oldest = total > NDS_GPU2D_REG_CHANGE_RING
            ? total - NDS_GPU2D_REG_CHANGE_RING : 0u;
        std::string out = "{\"total\":" + std::to_string(total) +
            ",\"oldest\":" + std::to_string(oldest) +
            ",\"frame\":" + std::to_string(nds_io_display_frame()) +
            ",\"events\":[";
        for (uint32_t i = 0; i < got; ++i) {
            char b[112];
            std::snprintf(b, sizeof(b), "%s[%llu,%llu,%u,%u,%u,%u,%u]",
                i ? "," : "", (unsigned long long)ev[i].seq,
                (unsigned long long)ev[i].frame, ev[i].line, ev[i].engine,
                ev[i].offset, ev[i].width, ev[i].value);
            out += b;
        }
        out += "]}";
        return out;
    }
    // Live 2D engine register latch (both units), for attributing what the
    // compositor samples: DISPCNT, BGCNT, scroll, windows, blend, brightness.
    if (cmd == "gpu2d_state") {
        NdsGpu2dSaveState s{};
        if (!gpu2d_savestate_export(&s))
            return "{\"error\":\"gpu2d state unavailable\"}";
        std::string out = "{\"frame\":" +
            std::to_string(nds_io_display_frame()) + ",\"units\":[";
        for (int e = 0; e < 2; ++e) {
            const NdsGpu2dUnitSaveState& u = s.unit[e];
            char b[512];
            std::snprintf(b, sizeof(b),
                "%s{\"dispcnt\":%u,\"bgcnt\":[%u,%u,%u,%u],"
                "\"bgx\":[%u,%u,%u,%u],\"bgy\":[%u,%u,%u,%u],"
                "\"win\":[%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u],"
                "\"bldcnt\":%u,\"bldalpha\":%u,\"master_bright\":%u}",
                e ? "," : "", u.dispcnt, u.bgcnt[0], u.bgcnt[1], u.bgcnt[2],
                u.bgcnt[3], u.bgx[0], u.bgx[1], u.bgx[2], u.bgx[3], u.bgy[0],
                u.bgy[1], u.bgy[2], u.bgy[3], u.win[0], u.win[1], u.win[2],
                u.win[3], u.win[4], u.win[5], u.win[6], u.win[7], u.win[8],
                u.win[9], u.win[10], u.win[11], u.bldcnt, u.bldalpha,
                u.master_bright);
            out += b;
        }
        out += "]}";
        return out;
    }
    if (cmd == "read_region") {
        BusRegion reg{};
        if (!bus_get_region(json_str(line, "region").c_str(), &reg))
            return "{\"error\":\"unknown or absent region\"}";
        std::string hex;
        append_hex(hex, reg.ptr, reg.len);
        return "{\"hex\":\"" + hex + "\"}";
    }

    // Debugger edits use the real bus write path so executable-page generations
    // and native-bank invalidation remain correct. Restrict this command to
    // canonical main RAM; device registers and aliased/TCM writes need explicit
    // device-aware commands. Handlers execute on the emulation thread.
    if (cmd == "write_mem") {
        const uint64_t cpu = json_u64(line, "cpu", 9);
        const uint64_t addr = json_u64(line, "addr", 0);
        const std::string hex = json_str(line, "hex");
        std::vector<uint8_t> bytes;
        if ((cpu != 7 && cpu != 9) || hex.empty() || hex.size() > 8192 ||
            !parse_hex_bytes(hex, bytes))
            return "{\"error\":\"write_mem needs cpu 7/9 and 1..4096 hex bytes\"}";
        if (addr < 0x02000000u || addr >= 0x02400000u ||
            bytes.size() > 0x02400000u - addr)
            return "{\"error\":\"write_mem is restricted to canonical main RAM\"}";
        const NdsCpu old = g_nds_active;
        g_nds_active = cpu == 7 ? NDS_ARM7 : NDS_ARM9;
        for (size_t i = 0; i < bytes.size(); ++i)
            bus_write_u8_slow(static_cast<uint32_t>(addr + i), bytes[i]);
        g_nds_active = old;
        return "{\"ok\":true,\"written\":" + std::to_string(bytes.size()) + "}";
    }

    if (cmd == "read_mem") {
        uint64_t cpu = json_u64(line, "cpu", 9);
        uint32_t addr = (uint32_t)json_u64(line, "addr", 0);
        uint32_t len = (uint32_t)json_u64(line, "len", 0);
        std::vector<uint8_t> tmp(len);
        for (uint32_t i = 0; i < len; ++i)
            tmp[i] = bus_debug_read8(cpu == 7 ? 7 : 9, addr + i);
        std::string hex;
        append_hex(hex, tmp.data(), tmp.size());
        return "{\"hex\":\"" + hex + "\"}";
    }

    if (cmd == "read_io") {
        uint64_t cpu = json_u64(line, "cpu", 9);
        uint32_t addr = (uint32_t)json_u64(line, "addr", 0);
        uint32_t width = (uint32_t)json_u64(line, "width", 32);
        if (width != 8 && width != 16 && width != 32)
            return "{\"error\":\"width must be 8, 16, or 32\"}";
        char buf[64];
        std::snprintf(buf, sizeof(buf), "{\"value\":%u}",
            nds_io_debug_read(cpu == 7 ? 7 : 9, addr, width));
        return buf;
    }

    if (cmd == "watch") {
        uint32_t max = (uint32_t)json_u64(line, "max", 128);
        if (max > 512) max = 512;
        std::vector<BusWatchEvent> ev(max);
        uint32_t count = bus_debug_watch_copy(ev.data(), max);
        std::string out = "{\"events\":[";
        for (uint32_t i = 0; i < count; ++i) {
            char b[240];
            std::snprintf(b, sizeof(b),
                "%s{\"seq\":%llu,\"cycles\":%llu,\"insn\":%llu,"
                "\"cpu\":%u,\"write\":%u,\"width\":%u,"
                "\"pc\":%u,\"addr\":%u,\"value\":%u}",
                i ? "," : "",
                (unsigned long long)ev[i].seq,
                (unsigned long long)ev[i].cycles,
                (unsigned long long)ev[i].insn,
                ev[i].cpu, ev[i].write, ev[i].width,
                ev[i].pc, ev[i].addr, ev[i].value);
            out += b;
        }
        out += "]}";
        return out;
    }

    if (cmd == "tier3_trace") {
        uint32_t max = (uint32_t)json_u64(line, "max", 128);
        if (max > 4096) max = 4096;
        std::vector<Tier3TraceEvent> ev(max);
        uint32_t count = tier3_debug_trace_copy(ev.data(), max);
        std::string out = "{\"events\":[";
        for (uint32_t i = 0; i < count; ++i) {
            char b[360];
            std::snprintf(b, sizeof(b),
                "%s{\"seq\":%llu,\"cpu\":%u,\"thumb\":%u,\"phase\":%u,"
                "\"result\":%u,\"pc\":%u,\"raw\":%u,\"next_pc\":%u,"
                "\"cpsr\":%u,\"r0\":%u,\"r1\":%u,\"r2\":%u,\"r3\":%u,"
                "\"r12\":%u,\"sp\":%u,\"lr\":%u,\"cycles\":%llu}",
                i ? "," : "",
                (unsigned long long)ev[i].seq, ev[i].cpu, ev[i].thumb,
                ev[i].phase, ev[i].result, ev[i].pc, ev[i].raw,
                ev[i].next_pc, ev[i].cpsr, ev[i].r0, ev[i].r1, ev[i].r2,
                ev[i].r3, ev[i].r12, ev[i].sp, ev[i].lr,
                (unsigned long long)ev[i].cycles);
            out += b;
        }
        out += "]}";
        return out;
    }

    if (cmd == "runtime_trace") {
        uint32_t max = (uint32_t)json_u64(line, "max", 128);
        if (max > 4096) max = 4096;
        std::vector<RuntimeTraceEntry> ev(max);
        uint32_t count = runtime_trace_copy_recent(ev.data(), max);
        std::string out = "{\"events\":[";
        for (uint32_t i = 0; i < count; ++i) {
            char b[420];
            std::snprintf(b, sizeof(b),
                "%s{\"seq\":%u,\"cycles\":%llu,\"kind\":%u,\"pc\":%u,"
                "\"cpsr\":%u,\"addr\":%u,\"value\":%u,\"aux\":%u,"
                "\"r0\":%u,\"r1\":%u,\"r2\":%u,\"r3\":%u,\"r4\":%u,"
                "\"r5\":%u,\"r12\":%u,\"sp\":%u,\"lr\":%u}",
                i ? "," : "", ev[i].seq,
                (unsigned long long)ev[i].cycles, ev[i].kind, ev[i].pc,
                ev[i].cpsr, ev[i].addr, ev[i].value, ev[i].aux,
                ev[i].r0, ev[i].r1, ev[i].r2, ev[i].r3, ev[i].r4,
                ev[i].r5, ev[i].r12, ev[i].r13, ev[i].r14);
            out += b;
        }
        out += "]}";
        return out;
    }

    if (cmd == "presented_framebuffer") {
        std::vector<uint32_t> pixels;
        unsigned width = 0, height = 0;
        const std::string surface = json_str(line, "surface", "game");
        if (surface == "menu") {
            if (!nds_frontend_read_runtime_menu(pixels, &width, &height))
                return "{\"error\":\"no rendered runtime menu on this thread\"}";
        } else {
            if (surface != "game") return "{\"error\":\"unknown presentation surface\"}";
#if defined(NDS_HAVE_COMPUTE_RENDERER)
            if (!nds_compute_host_read_presented(pixels, width, height))
                return "{\"error\":\"no readable visible compute presentation\"}";
#else
            return "{\"error\":\"compute presentation not compiled\"}";
#endif
        }
        std::string rgb;
        rgb.reserve(pixels.size() * 6);
        for (uint32_t p : pixels) {
            const uint8_t c[3] = {static_cast<uint8_t>(p >> 16),
                static_cast<uint8_t>(p >> 8), static_cast<uint8_t>(p)};
            append_hex(rgb, c, sizeof(c));
        }
        return "{\"w\":" + std::to_string(width) + ",\"h\":" +
            std::to_string(height) + ",\"rgb\":\"" + rgb + "\"}";
    }
    if (cmd == "framebuffer") {
        const std::string engine = json_str(line, "engine", "A");
        const int screen = (engine == "B" || engine == "b") ? 1 : 0;
        uint16_t width = 256;
        const bool adaptive = json_bool(line, "adaptive", false);
        const uint32_t* fb = adaptive
            ? nds_gpu2d_adaptive_framebuffer(screen, &width)
            : nds_gpu2d_framebuffer(screen);
        if (!fb) return "{\"error\":\"framebuffer not ready\"}";
        std::string rgb;
        rgb.reserve(size_t{width} * 192u * 6u);
        for (size_t i = 0; i < size_t{width} * 192u; ++i) {
            const uint32_t px = fb[i];
            const uint8_t c[3] = {
                static_cast<uint8_t>(px >> 16),
                static_cast<uint8_t>(px >> 8),
                static_cast<uint8_t>(px),
            };
            append_hex(rgb, c, sizeof(c));
        }
        return "{\"w\":" + std::to_string(width) +
            ",\"h\":192,\"rgb\":\"" + rgb + "\"}";
    }
    if (cmd == "touch") {
        const uint16_t x = static_cast<uint16_t>(json_u64(line, "x", 0));
        const uint16_t y = static_cast<uint16_t>(json_u64(line, "y", 0));
        nds_set_touch(x, y, json_bool(line, "down", true));
        return "{\"ok\":true}";
    }
    if (cmd == "keys") {
        nds_set_key_mask(static_cast<uint32_t>(json_u64(line, "mask", 0x3FFu)));
        return "{\"ok\":true}";
    }
    if (cmd == "turbo") {
        nds_set_debug_turbo(json_bool(line, "on", true));
        return "{\"ok\":true}";
    }

    return "{\"error\":\"unknown cmd\"}";
}

}  // namespace

void debug_set_reset_fn(std::function<void()> fn) { g_reset_fn = std::move(fn); }
void debug_set_savestate_identity(const std::string& build_id,
                                  const std::string& rom_sha1) {
    g_savestate_identity = {build_id, rom_sha1};
}

namespace {
constexpr size_t kDebugLineLimit = 16u * 1024u * 1024u;
constexpr size_t kDebugResponseLimit = 64u * 1024u * 1024u;
void debug_framing_error(void*, DiagServer* server, const char* reason) {
    if (g_transport_closing.load(std::memory_order_relaxed)) return;
    const std::string response = "{\"error\":\"" + json_escape(reason) + "\"}";
    diag_server_reply(server, response.c_str());
}
DiagServer* debug_server_create(uint16_t port, DiagCommand dispatch) {
    if (!NDS_DIAGNOSTIC_RINGS && !NDS_REVIEW_INTERFACE) return nullptr;
    DiagServer* server = diag_server_create(port);
    if (!server) return nullptr;
    if (!diag_server_protocol(server, kDebugLineLimit, kDebugResponseLimit,
                              debug_framing_error, nullptr) ||
        !diag_server_raw_handler(server, dispatch, nullptr)) {
        diag_server_destroy(server);
        return nullptr;
    }
    return server;
}
bool g_serve_failed = false;
void serve_dispatch(void*, DiagServer* server, const char* line) {
    if (g_transport_closing.load(std::memory_order_relaxed)) return;
    const std::string response = handle(line);
    diag_server_reply(server, response.c_str());
    g_serve_failed = nds_gpu3d_compute_runtime_failed();
    if (g_serve_failed) g_transport_closing.store(true, std::memory_order_relaxed);
}
} // namespace

void debug_serve(uint16_t port) {
    g_transport_closing.store(false, std::memory_order_relaxed);
    DiagServer* server = debug_server_create(port, serve_dispatch);
    if (!server) {
        std::fprintf(stderr, "[debug] listen failed on port %u\n", port);
        return;
    }
    std::fprintf(stderr, "[debug] listening on 127.0.0.1:%u\n", port);
    g_serve_failed = false;
    while (diag_server_poll(server)) {
        if (g_serve_failed && !diag_server_pending_output(server)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    diag_server_destroy(server);
}

// The shared server owns transport/framing; guest requests still execute only
// at the frontend's between-frame safe point. Ping remains an I/O fast path.
namespace {
enum class PumpIo { Idle, Req, Resp };
std::thread g_pump_thread;
std::mutex g_pump_mutex;
std::condition_variable g_pump_resp_cv;
PumpIo g_pump_state = PumpIo::Idle;
std::string g_pump_req, g_pump_resp;
std::atomic<bool> g_pump_shutdown{false};
DiagServer* g_pump_server = nullptr;

void pump_dispatch(void*, DiagServer* server, const char* line) {
    if (g_transport_closing.load(std::memory_order_relaxed) ||
        g_pump_shutdown.load(std::memory_order_relaxed)) return;
    if (json_str(line, "cmd") == "ping") {
        diag_server_reply(server, "{\"pong\":true}");
        return;
    }
    std::unique_lock<std::mutex> lock(g_pump_mutex);
    g_pump_req = line;
    g_pump_state = PumpIo::Req;
    g_pump_resp_cv.wait(lock, [] {
        return g_pump_state == PumpIo::Resp ||
               g_pump_shutdown.load(std::memory_order_relaxed);
    });
    if (g_pump_state == PumpIo::Resp)
        diag_server_reply(server, g_pump_resp.c_str());
    g_pump_state = PumpIo::Idle;
}
void pump_io_thread() {
    while (!g_pump_shutdown.load(std::memory_order_relaxed) &&
           diag_server_poll(g_pump_server))
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    // Shutdown callbacks are gated; drain only already-produced replies. A
    // disconnected peer clears the shared stream's pending bytes on poll.
    while (diag_server_connected(g_pump_server) &&
           diag_server_pending_output(g_pump_server)) {
        if (!diag_server_poll(g_pump_server)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}
} // namespace

bool debug_pump_start(uint16_t port) {
    if (!NDS_DIAGNOSTIC_RINGS && !NDS_REVIEW_INTERFACE) return false;
    g_transport_closing.store(false, std::memory_order_relaxed);
    g_pump_server = debug_server_create(port, pump_dispatch);
    if (!g_pump_server) {
        std::fprintf(stderr, "[debug] play-mode surface unavailable on port %u\n", port);
        return false;
    }
    g_play_mode = true;
    g_pump_shutdown.store(false, std::memory_order_relaxed);
    g_pump_thread = std::thread(pump_io_thread);
    std::fprintf(stderr, "[debug] play-mode surface on 127.0.0.1:%u\n", port);
    return true;
}

void debug_pump() {
#if defined(NDS_OFFLINE_ARM7)
    // Frontend calls this between completed CPU frames, also without a TCP
    // listener. Reuse the full boot transaction rather than resetting IO alone.
    if (nds_offline_arm7_reset_pending() && g_reset_fn) {
        nds_savestate_wait_for_pending_save();
        g_reset_fn();
    }
#endif
#if defined(NDS_PLATFORM_EXTENSION)
    if (nds_platform_restarting() && g_reset_fn) g_reset_fn();
#endif
    if (!g_pump_server) return;
    std::unique_lock<std::mutex> lock(g_pump_mutex, std::try_to_lock);
    if (!lock.owns_lock() || g_pump_state != PumpIo::Req) return;
    const std::string req = g_pump_req;
    lock.unlock();
    std::string response = handle(req);
    if (json_str(req, "cmd") == "frontend_exit" &&
        json_u64(response, "requested", 0) == 1)
        g_transport_closing.store(true, std::memory_order_relaxed);
    lock.lock();
    g_pump_resp = std::move(response);
    g_pump_state = PumpIo::Resp;
    lock.unlock();
    g_pump_resp_cv.notify_one();
}

void debug_pump_stop() {
    if (!g_pump_server) return;
    g_transport_closing.store(true, std::memory_order_relaxed);
    {
        // The wait predicate and notification share the handoff mutex so
        // shutdown cannot be lost between predicate inspection and waiting.
        std::lock_guard<std::mutex> lock(g_pump_mutex);
        g_pump_shutdown.store(true, std::memory_order_relaxed);
    }
    g_pump_resp_cv.notify_all();
    if (g_pump_thread.joinable()) g_pump_thread.join();
    diag_server_destroy(g_pump_server);
    g_pump_server = nullptr;
    g_play_mode = false;
}

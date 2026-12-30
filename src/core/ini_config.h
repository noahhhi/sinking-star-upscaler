#pragma once

#include "config.h"
#include "logger.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <windows.h>

namespace ss {

inline std::string TrimStr(std::string s) {
    auto notSpace = [](unsigned char c) { return !std::isspace(c); };
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), notSpace));
    s.erase(std::find_if(s.rbegin(), s.rend(), notSpace).base(), s.end());
    return s;
}

inline std::string LowerStr(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

inline bool ParseBoolStr(const std::string& v, bool defVal) {
    std::string l = LowerStr(v);
    if (l == "1" || l == "true" || l == "yes" || l == "on") return true;
    if (l == "0" || l == "false" || l == "no" || l == "off") return false;
    return defVal;
}

inline void ComputeQualityResolution(const std::string& quality, int64_t dispW, int64_t dispH, int32_t& outW, int32_t& outH) {
    std::string q = LowerStr(quality);
    double scale = 1.0;
    if (q == "dlaa" || q == "native") scale = 1.0;
    else if (q == "ultra_quality" || q == "uq") scale = 1.0 / 1.3;
    else if (q == "quality" || q == "q") scale = 1.0 / 1.5;          // 2560x1440 for 4K
    else if (q == "balanced" || q == "b") scale = 1.0 / 1.7235;      // 2228x1254 for 4K
    else if (q == "performance" || q == "p") scale = 1.0 / 2.0;      // 1920x1080 for 4K
    else if (q == "ultra_performance" || q == "up") scale = 1.0 / 3.0;
    else scale = 1.0 / 1.5;

    // Round to even dimensions (D3D12 / DLSS / FSR requirement)
    outW = static_cast<int32_t>(std::lround((dispW * scale) / 2.0) * 2);
    outH = static_cast<int32_t>(std::lround((dispH * scale) / 2.0) * 2);
    if (outW < 320) outW = 320;
    if (outH < 180) outH = 180;
}

inline bool SaveUpscalerIniConfig(HMODULE selfModule, UpscalerBackend backend, const std::string& qualityTier,
                                  const std::string& dlssPreset, float sharpness, bool autoMipBias,
                                  float mipLodBias, float reactiveScale, float depthReactiveScale,
                                  int8_t gfxMode, bool hotkeysEnabled) {
    std::filesystem::path iniPath;
    {
        auto& st = State();
        if (!st.startup_ini.ini_path.empty()) {
            iniPath = std::filesystem::path(st.startup_ini.ini_path);
        }
    }
    if (iniPath.empty() && selfModule) {
        wchar_t modPath[MAX_PATH] = {};
        if (GetModuleFileNameW(selfModule, modPath, MAX_PATH) > 0) {
            iniPath = std::filesystem::path(modPath).parent_path() / L"sinking_star_upscaler.ini";
        }
    }
    if (iniPath.empty()) return false;

    const char* modeStr = "off";
    if (backend == UpscalerBackend::DLSS) modeStr = "dlss";
    else if (backend == UpscalerBackend::FSR4) modeStr = "fsr4";
    else if (backend == UpscalerBackend::FSR31) modeStr = "fsr31";

    const char* presetStr = "keep";
    if (gfxMode == 1) presetStr = "low";
    else if (gfxMode == 2) presetStr = "medium";
    else if (gfxMode == 3) presetStr = "balanced";
    else if (gfxMode == 4) presetStr = "quality";

    std::ofstream out(iniPath, std::ios::trunc);
    if (!out.is_open()) return false;

    out << "# Order of the Sinking Star Upscaler Mod Configuration\n";
    out << "# Auto-saved from in-game Graphics Menu (never touches game saves)\n\n";
    out << "[General]\n";
    out << "enabled = true\n";
    out << "hotkeys_enabled = " << (hotkeysEnabled ? "true" : "false") << "\n";
    out << "apply_delay_frames = 20\n\n";
    out << "[Graphics]\n";
    out << "preset = " << presetStr << "\n";
    out << "msaa = " << (backend != UpscalerBackend::Off ? "off" : "auto") << "\n";
    out << "fxaa = " << (backend != UpscalerBackend::Off ? "off" : "auto") << "\n\n";
    out << "[Upscaler]\n";
    out << "mode = " << modeStr << "\n";
    out << "quality = " << (qualityTier.empty() ? "quality" : qualityTier) << "\n";
    out << "dlss_preset = " << (dlssPreset.empty() ? "M" : dlssPreset) << "\n";
    out << "sharpness = " << sharpness << "\n";
    if (autoMipBias) out << "mip_lod_bias = auto\n";
    else out << "mip_lod_bias = " << mipLodBias << "\n";
    out << "reactive_scale = " << reactiveScale << "\n";
    out << "depth_reactive_scale = " << depthReactiveScale << "\n";
    out.flush();
    SS_LOG_INFO("IniConfig saved '%s': mode=%s quality=%s preset=%s",
        iniPath.string().c_str(), modeStr, qualityTier.c_str(), presetStr);
    return true;
}

inline bool LoadStartupIniConfig(HMODULE selfModule) {
    std::filesystem::path iniPath;

    wchar_t envBuf[MAX_PATH] = {};
    DWORD envLen = GetEnvironmentVariableW(L"SINKING_STAR_MOD_INI", envBuf, MAX_PATH);
    if (envLen > 0 && envLen < MAX_PATH) {
        std::wstring ws(envBuf, envLen);
        if (_wcsicmp(ws.c_str(), L"none") == 0 || _wcsicmp(ws.c_str(), L"off") == 0) {
            SS_LOG_INFO("IniConfig: disabled via SINKING_STAR_MOD_INI=%ls", ws.c_str());
            return false;
        }
        iniPath = std::filesystem::path(ws);
    } else if (selfModule) {
        wchar_t modPath[MAX_PATH] = {};
        if (GetModuleFileNameW(selfModule, modPath, MAX_PATH) > 0) {
            iniPath = std::filesystem::path(modPath).parent_path() / L"sinking_star_upscaler.ini";
        }
    }

    if (iniPath.empty() || !std::filesystem::exists(iniPath)) {
        return false;
    }

    std::ifstream f(iniPath);
    if (!f.is_open()) return false;

    StartupIniConfig cfg = {};
    cfg.loaded = true;
    cfg.ini_path = iniPath.string();
    std::string section;
    std::string line;
    while (std::getline(f, line)) {
        // Strip inline comments (# or ;)
        auto hashPos = line.find_first_of("#;");
        if (hashPos != std::string::npos) line = line.substr(0, hashPos);
        line = TrimStr(line);
        if (line.empty()) continue;

        if (line.front() == '[' && line.back() == ']') {
            section = LowerStr(TrimStr(line.substr(1, line.size() - 2)));
            continue;
        }
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = LowerStr(TrimStr(line.substr(0, eq)));
        std::string val = TrimStr(line.substr(eq + 1));
        std::string valL = LowerStr(val);

        if (section == "general" || section.empty()) {
            if (key == "enabled") cfg.enabled = ParseBoolStr(val, true);
            else if (key == "hotkeys_enabled") cfg.hotkeys_enabled = ParseBoolStr(val, true);
            else if (key == "apply_delay_frames") cfg.apply_delay_frames = std::max(5, std::atoi(val.c_str()));
            else if (key == "ipc_tcp_port") cfg.ipc_tcp_port = std::max(0, std::atoi(val.c_str()));
        } else if (section == "graphics") {
            if (key == "preset") {
                if (valL == "low" || valL == "1") cfg.gfx_mode = 1;
                else if (valL == "medium" || valL == "2") cfg.gfx_mode = 2;
                else if (valL == "balanced" || valL == "3") cfg.gfx_mode = 3;
                else if (valL == "quality" || valL == "high" || valL == "4") cfg.gfx_mode = 4;
                else cfg.gfx_mode = -1; // keep
            } else if (key == "msaa") {
                if (valL == "off" || valL == "0" || valL == "false") cfg.msaa_override = 0;
                else if (valL == "on" || valL == "1" || valL == "true") cfg.msaa_override = 1;
                else cfg.msaa_override = -1; // auto
            } else if (key == "fxaa") {
                if (valL == "off" || valL == "0" || valL == "false") cfg.fxaa_override = 0;
                else if (valL == "on" || valL == "1" || valL == "true") cfg.fxaa_override = 1;
                else cfg.fxaa_override = -1; // auto
            }
        } else if (section == "upscaler") {
            if (key == "mode") {
                if (valL == "dlss") cfg.backend = UpscalerBackend::DLSS;
                else if (valL == "fsr31" || valL == "fsr3") cfg.backend = UpscalerBackend::FSR31;
                else if (valL == "fsr4") cfg.backend = UpscalerBackend::FSR4;
                else cfg.backend = UpscalerBackend::Off;
            } else if (key == "quality") {
                cfg.quality_tier = valL;
            } else if (key == "render_w") {
                cfg.render_w = std::atoi(val.c_str());
            } else if (key == "render_h") {
                cfg.render_h = std::atoi(val.c_str());
            } else if (key == "dlss_preset") {
                cfg.dlss_preset = val;
            } else if (key == "sharpness") {
                cfg.sharpness = std::clamp(std::strtof(val.c_str(), nullptr), 0.0f, 1.0f);
            } else if (key == "mip_lod_bias") {
                if (valL == "auto") {
                    cfg.auto_mip_bias = true;
                } else {
                    cfg.auto_mip_bias = false;
                    cfg.mip_lod_bias = std::strtof(val.c_str(), nullptr);
                }
            } else if (key == "reactive_scale") {
                cfg.reactive_scale = std::clamp(std::strtof(val.c_str(), nullptr), 0.0f, 8.0f);
            } else if (key == "depth_reactive_scale") {
                cfg.depth_reactive_scale = std::clamp(std::strtof(val.c_str(), nullptr), 0.0f, 12.0f);
            } else if (key == "ffx_dll_path") {
                cfg.ffx_dll_path = val;
            }
        } else if (section == "hotkeys") {
            if (key == "enabled") cfg.hotkeys_enabled = ParseBoolStr(val, true);
        }
    }

    {
        auto& st = State();
        std::lock_guard<std::mutex> lock(st.mtx);
        st.startup_ini = cfg;
    }

    SS_LOG_INFO("IniConfig loaded '%s': enabled=%d backend=%d quality='%s' explicit=%dx%d dlssPreset=%s gfxMode=%d sharpness=%.2f hotkeys=%d",
        cfg.ini_path.c_str(), cfg.enabled ? 1 : 0, (int)cfg.backend, cfg.quality_tier.c_str(),
        cfg.render_w, cfg.render_h, cfg.dlss_preset.c_str(), (int)cfg.gfx_mode, cfg.sharpness, cfg.hotkeys_enabled ? 1 : 0);
    return true;
}

} // namespace ss

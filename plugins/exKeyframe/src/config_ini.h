#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "bezier_curve.h"
#include "keybind_manager.h"
#include "view_helpers.h"

namespace mmd_ux {

struct UxModelConfig {
    // 1. Keybinds
    bool     shiftArrowEnabled      = true;
    int      shiftArrowStep         = 2;
    KeyCombo keyToggleSelection     = {vk::kReturn, false, true, false}; // Shift+Enter
    KeyCombo keyJumpPrevRowKey      = {vk::kUp, true, false, false};     // Ctrl+Up
    KeyCombo keyJumpNextRowKey      = {vk::kDown, true, false, false};   // Ctrl+Down
    KeyCombo keyRegisterSelectedRow = {vk::kNone, false, false, false};  // None
    KeyCombo keyPlayStopFollow      = {'P', true, false, false};         // Ctrl+P

    // 2. Timeline Ops
    bool     shiftWheelHScroll      = true;
    int      shiftWheelStepFrames   = 5;
    bool     upDownSelectMorph      = true;
    bool     dragRowSelect          = true;
    bool     nameTooltipEnabled     = true;
    bool     disableMainIme         = true;
    bool     fastFrameMoveWav       = true;
    uint32_t wavStopWaitMaxMs       = 2;
    bool     crossRowPaste          = true;

    // 3. Morph Panel & Undo
    bool     morphPanelEnabled      = true;
    bool     morphPanelLongSlider   = false;
    bool     morphUndoEnabled       = true;
    size_t   morphUndoMaxDepth      = 128;

    // 4. Bezier Curve Presets
    BezierPresetManager bezierPresets;

    // 5. External Parent (.vod)
    bool     vodUndoEnabled         = true;

    // 6. View & Export Helpers
    StartupAutoEnableConfig startupAutoEnable{};
    AviExportConfig         aviExport{};
    QuadViewOverlayConfig   quadView{};
    bool                    liveOrderPreview = true;
};

namespace ini_detail {

inline std::string trim(const std::string &s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

inline bool parseBool(const std::string &v, bool fallback) {
    std::string s = trim(v);
    for (auto &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (s == "1" || s == "true" || s == "yes" || s == "on") return true;
    if (s == "0" || s == "false" || s == "no" || s == "off") return false;
    return fallback;
}

inline int parseInt(const std::string &v, int fallback) {
    try {
        return std::stoi(trim(v));
    } catch (...) {
        return fallback;
    }
}

} // namespace ini_detail

inline void applyConfigToKeybinds(const UxModelConfig &cfg, KeybindManager &km) {
    km.setShiftArrowEnabled(cfg.shiftArrowEnabled);
    if (cfg.shiftArrowEnabled) {
        km.setShiftArrowStep(cfg.shiftArrowStep);
    }
    km.setBinding(ActionId::ToggleKeySelection, cfg.keyToggleSelection);
    km.setBinding(ActionId::JumpPrevRowKey, cfg.keyJumpPrevRowKey);
    km.setBinding(ActionId::JumpNextRowKey, cfg.keyJumpNextRowKey);
    km.setBinding(ActionId::RegisterSelectedRows, cfg.keyRegisterSelectedRow);
    km.setBinding(ActionId::PlayStopFollowCursor, cfg.keyPlayStopFollow);
}

inline bool saveUxModelConfigIni(const std::string &path, const UxModelConfig &cfg) {
    std::error_code ec;
    const std::filesystem::path targetPath(path);
    const std::filesystem::path tmpPath(path + ".tmp");
    {
        std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            return false;
        }
        ofs << "; mmd-exKeyframe configuration (MMD_ExKeyframe.ini)\n\n";

        ofs << "[Keybinds]\n";
        ofs << "ShiftArrowEnabled=" << (cfg.shiftArrowEnabled ? 1 : 0) << "\n";
        ofs << "ShiftArrowStep=" << cfg.shiftArrowStep << "\n";
        ofs << "ToggleKeySelection=" << KeybindManager::formatCombo(cfg.keyToggleSelection) << "\n";
        ofs << "JumpPrevRowKey=" << KeybindManager::formatCombo(cfg.keyJumpPrevRowKey) << "\n";
        ofs << "JumpNextRowKey=" << KeybindManager::formatCombo(cfg.keyJumpNextRowKey) << "\n";
        ofs << "RegisterSelectedRows=" << KeybindManager::formatCombo(cfg.keyRegisterSelectedRow) << "\n";
        ofs << "PlayStopFollowCursor=" << KeybindManager::formatCombo(cfg.keyPlayStopFollow) << "\n\n";

        ofs << "[Timeline]\n";
        ofs << "ShiftWheelHScroll=" << (cfg.shiftWheelHScroll ? 1 : 0) << "\n";
        ofs << "ShiftWheelStepFrames=" << cfg.shiftWheelStepFrames << "\n";
        ofs << "UpDownSelectMorph=" << (cfg.upDownSelectMorph ? 1 : 0) << "\n";
        ofs << "DragRowSelect=" << (cfg.dragRowSelect ? 1 : 0) << "\n";
        ofs << "NameTooltipEnabled=" << (cfg.nameTooltipEnabled ? 1 : 0) << "\n";
        ofs << "DisableMainIme=" << (cfg.disableMainIme ? 1 : 0) << "\n";
        ofs << "FastFrameMoveWav=" << (cfg.fastFrameMoveWav ? 1 : 0) << "\n";
        ofs << "WavStopWaitMaxMs=" << cfg.wavStopWaitMaxMs << "\n";
        ofs << "CrossRowPaste=" << (cfg.crossRowPaste ? 1 : 0) << "\n\n";

        ofs << "[MorphPanel]\n";
        ofs << "Enabled=" << (cfg.morphPanelEnabled ? 1 : 0) << "\n";
        ofs << "LongSliderMode=" << (cfg.morphPanelLongSlider ? 1 : 0) << "\n";
        ofs << "MorphUndoEnabled=" << (cfg.morphUndoEnabled ? 1 : 0) << "\n";
        ofs << "MorphUndoMaxDepth=" << cfg.morphUndoMaxDepth << "\n\n";

        ofs << cfg.bezierPresets.serializeIniSection() << "\n";

        ofs << "[Vod]\n";
        ofs << "UndoEnabled=" << (cfg.vodUndoEnabled ? 1 : 0) << "\n\n";

        ofs << "[ViewHelpers]\n";
        ofs << "StartupEnableInfo=" << (cfg.startupAutoEnable.enableInfoDisplay ? 1 : 0) << "\n";
        ofs << "StartupEnableBeautifulShadow=" << (cfg.startupAutoEnable.enableBeautifulShadow ? 1 : 0) << "\n";
        ofs << "StartupEnableWavOnFrameMove=" << (cfg.startupAutoEnable.enableWavOnFrameMove ? 1 : 0) << "\n";
        ofs << "AviWidth=" << cfg.aviExport.width << "\n";
        ofs << "AviHeight=" << cfg.aviExport.height << "\n";
        ofs << "AviAutoCalcLastFrame=" << (cfg.aviExport.autoCalcLastFrame ? 1 : 0) << "\n";
        ofs << "AviForceEvenDimensions=" << (cfg.aviExport.forceEvenDimensions ? 1 : 0) << "\n";
        ofs << "QuadViewEnabled=" << (cfg.quadView.enabled ? 1 : 0) << "\n";
        ofs << "QuadViewOpacity=" << cfg.quadView.opacityPercent << "\n";
        ofs << "LiveOrderPreview=" << (cfg.liveOrderPreview ? 1 : 0) << "\n";

        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            std::filesystem::remove(tmpPath, ec);
            return false;
        }
    }
    std::filesystem::rename(tmpPath, targetPath, ec);
    if (ec) {
        std::filesystem::remove(tmpPath, ec);
        return false;
    }
    return true;
}

inline bool loadUxModelConfigIni(const std::string &path, UxModelConfig &cfg) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }

    std::string section;
    std::string line;
    while (std::getline(ifs, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        line = ini_detail::trim(line);
        if (line.empty() || line[0] == ';' || line[0] == '#') {
            continue;
        }
        if (line.front() == '[' && line.back() == ']') {
            section = ini_detail::trim(line.substr(1, line.size() - 2));
            continue;
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos || eq == 0) {
            continue;
        }
        const std::string k = ini_detail::trim(line.substr(0, eq));
        const std::string v = ini_detail::trim(line.substr(eq + 1));

        if (section == "Keybinds") {
            if (k == "ShiftArrowEnabled")       cfg.shiftArrowEnabled = ini_detail::parseBool(v, cfg.shiftArrowEnabled);
            else if (k == "ShiftArrowStep")     cfg.shiftArrowStep = std::clamp(ini_detail::parseInt(v, cfg.shiftArrowStep), 2, 9999);
            else if (k == "ToggleKeySelection") cfg.keyToggleSelection = KeybindManager::parseCombo(v);
            else if (k == "JumpPrevRowKey")     cfg.keyJumpPrevRowKey = KeybindManager::parseCombo(v);
            else if (k == "JumpNextRowKey")     cfg.keyJumpNextRowKey = KeybindManager::parseCombo(v);
            else if (k == "RegisterSelectedRows") cfg.keyRegisterSelectedRow = KeybindManager::parseCombo(v);
            else if (k == "PlayStopFollowCursor") cfg.keyPlayStopFollow = KeybindManager::parseCombo(v);
        } else if (section == "Timeline") {
            if (k == "ShiftWheelHScroll")        cfg.shiftWheelHScroll = ini_detail::parseBool(v, cfg.shiftWheelHScroll);
            else if (k == "ShiftWheelStepFrames") cfg.shiftWheelStepFrames = std::clamp(ini_detail::parseInt(v, cfg.shiftWheelStepFrames), 1, 100);
            else if (k == "UpDownSelectMorph")   cfg.upDownSelectMorph = ini_detail::parseBool(v, cfg.upDownSelectMorph);
            else if (k == "DragRowSelect")       cfg.dragRowSelect = ini_detail::parseBool(v, cfg.dragRowSelect);
            else if (k == "NameTooltipEnabled")  cfg.nameTooltipEnabled = ini_detail::parseBool(v, cfg.nameTooltipEnabled);
            else if (k == "DisableMainIme")      cfg.disableMainIme = ini_detail::parseBool(v, cfg.disableMainIme);
            else if (k == "FastFrameMoveWav")    cfg.fastFrameMoveWav = ini_detail::parseBool(v, cfg.fastFrameMoveWav);
            else if (k == "WavStopWaitMaxMs")    cfg.wavStopWaitMaxMs = static_cast<uint32_t>(std::clamp(ini_detail::parseInt(v, static_cast<int>(cfg.wavStopWaitMaxMs)), 0, 500));
            else if (k == "CrossRowPaste")       cfg.crossRowPaste = ini_detail::parseBool(v, cfg.crossRowPaste);
        } else if (section == "MorphPanel") {
            if (k == "Enabled")                  cfg.morphPanelEnabled = ini_detail::parseBool(v, cfg.morphPanelEnabled);
            else if (k == "LongSliderMode")      cfg.morphPanelLongSlider = ini_detail::parseBool(v, cfg.morphPanelLongSlider);
            else if (k == "MorphUndoEnabled")    cfg.morphUndoEnabled = ini_detail::parseBool(v, cfg.morphUndoEnabled);
            else if (k == "MorphUndoMaxDepth")   cfg.morphUndoMaxDepth = static_cast<size_t>(std::clamp(ini_detail::parseInt(v, static_cast<int>(cfg.morphUndoMaxDepth)), 1, 4096));
        } else if (section == "BezierPresets") {
            if (auto parsed = BezierCurve::fromCsv(v); parsed.has_value()) {
                cfg.bezierPresets.setPreset(k, *parsed);
            }
        } else if (section == "Vod") {
            if (k == "UndoEnabled")              cfg.vodUndoEnabled = ini_detail::parseBool(v, cfg.vodUndoEnabled);
        } else if (section == "ViewHelpers") {
            if (k == "StartupEnableInfo")               cfg.startupAutoEnable.enableInfoDisplay = ini_detail::parseBool(v, cfg.startupAutoEnable.enableInfoDisplay);
            else if (k == "StartupEnableBeautifulShadow") cfg.startupAutoEnable.enableBeautifulShadow = ini_detail::parseBool(v, cfg.startupAutoEnable.enableBeautifulShadow);
            else if (k == "StartupEnableWavOnFrameMove")  cfg.startupAutoEnable.enableWavOnFrameMove = ini_detail::parseBool(v, cfg.startupAutoEnable.enableWavOnFrameMove);
            else if (k == "AviWidth")                   cfg.aviExport.width = static_cast<uint32_t>(std::clamp(ini_detail::parseInt(v, static_cast<int>(cfg.aviExport.width)), 16, 15360));
            else if (k == "AviHeight")                  cfg.aviExport.height = static_cast<uint32_t>(std::clamp(ini_detail::parseInt(v, static_cast<int>(cfg.aviExport.height)), 16, 15360));
            else if (k == "AviAutoCalcLastFrame")       cfg.aviExport.autoCalcLastFrame = ini_detail::parseBool(v, cfg.aviExport.autoCalcLastFrame);
            else if (k == "AviForceEvenDimensions")     cfg.aviExport.forceEvenDimensions = ini_detail::parseBool(v, cfg.aviExport.forceEvenDimensions);
            else if (k == "QuadViewEnabled")            cfg.quadView.enabled = ini_detail::parseBool(v, cfg.quadView.enabled);
            else if (k == "QuadViewOpacity")            cfg.quadView.opacityPercent = std::clamp(ini_detail::parseInt(v, cfg.quadView.opacityPercent), 10, 100);
            else if (k == "LiveOrderPreview")           cfg.liveOrderPreview = ini_detail::parseBool(v, cfg.liveOrderPreview);
        }
    }
    return true;
}

} // namespace mmd_ux

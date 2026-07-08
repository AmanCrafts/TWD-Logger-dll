#include <windows.h>
#include <winnt.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

using FMOD_RESULT = int;
using ULONG_PTR_T = ULONG_PTR;

static std::mutex g_logMutex;
static std::wstring g_logPath;
static HANDLE g_pipe = INVALID_HANDLE_VALUE;
static std::mutex g_pipeMutex;

static std::unordered_map<void*, std::string> g_descPaths;
static std::unordered_map<void*, std::string> g_instancePaths;
static std::unordered_map<void*, std::string> g_busPaths;
static std::unordered_map<void*, std::string> g_vcaPaths;

// ------------------------------------------------------------
// Optional config file (written by GUI; safe if absent)
// ------------------------------------------------------------
struct Rule {
    bool enabled = true;
    float multiplier = 1.0f;
};

struct Config {
    Rule music;
    Rule dialogue;
    Rule ambient;
    Rule ui;
};

static std::mutex g_cfgMutex;
static Config g_cfg;

static std::wstring GetTempDir() {
    wchar_t buf[MAX_PATH] = {};
    DWORD n = GetTempPathW(MAX_PATH, buf);
    std::wstring path = (n > 0 && n <= MAX_PATH) ? buf : L".";
    if (!path.empty() && path.back() != L'\\') path.push_back(L'\\');
    return path;
}

static std::wstring GetTempLogPath() {
    return GetTempDir() + L"fmod_logger.txt";
}

static std::wstring GetConfigPath() {
    return GetTempDir() + L"fmod_logger_config.ini";
}

static std::string Lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    return s;
}

static bool ContainsI(const std::string& haystack, const std::string& needle) {
    auto h = Lower(haystack);
    auto n = Lower(needle);
    return h.find(n) != std::string::npos;
}

static std::string Trim(std::string s) {
    auto notspace = [](unsigned char ch) { return !std::isspace(ch); };
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), notspace));
    s.erase(std::find_if(s.rbegin(), s.rend(), notspace).base(), s.end());
    return s;
}

static float ClampMultiplier(float v) {
    return std::max(0.0f, std::min(2.0f, v));
}

static std::vector<std::string> Split(const std::string& s, char delim) {
    std::vector<std::string> parts;
    std::string cur;
    for (char ch : s) {
        if (ch == delim) {
            if (!cur.empty()) parts.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(ch);
        }
    }
    if (!cur.empty()) parts.push_back(cur);
    return parts;
}

static void LoadConfig() {
    std::ifstream in(std::filesystem::path(GetConfigPath()), std::ios::binary);
    if (!in) return;

    Config cfg;
    std::string line;
    while (std::getline(in, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        auto pos = line.find('=');
        if (pos == std::string::npos) continue;
        std::string key = Trim(line.substr(0, pos));
        std::string val = Trim(line.substr(pos + 1));
        auto toBool = [](const std::string& s) { return s == "1" || Lower(s) == "true" || Lower(s) == "yes"; };
        try {
            if (key == "music_enabled") cfg.music.enabled = toBool(val);
            else if (key == "music_multiplier") cfg.music.multiplier = ClampMultiplier(std::stof(val));
            else if (key == "dialogue_enabled") cfg.dialogue.enabled = toBool(val);
            else if (key == "dialogue_multiplier") cfg.dialogue.multiplier = ClampMultiplier(std::stof(val));
            else if (key == "ambient_enabled") cfg.ambient.enabled = toBool(val);
            else if (key == "ambient_multiplier") cfg.ambient.multiplier = ClampMultiplier(std::stof(val));
            else if (key == "ui_enabled") cfg.ui.enabled = toBool(val);
            else if (key == "ui_multiplier") cfg.ui.multiplier = ClampMultiplier(std::stof(val));
        } catch (...) {}
    }

    std::lock_guard<std::mutex> lock(g_cfgMutex);
    g_cfg = cfg;
}

static Config GetConfigSnapshot() {
    std::lock_guard<std::mutex> lock(g_cfgMutex);
    return g_cfg;
}

static void SendPipeLine(const std::string& line) {
    std::lock_guard<std::mutex> lock(g_pipeMutex);
    if (g_pipe == INVALID_HANDLE_VALUE) return;
    std::string payload = line;
    payload.push_back('\n');
    DWORD written = 0;
    if (!WriteFile(g_pipe, payload.data(), (DWORD)payload.size(), &written, nullptr)) {
        CloseHandle(g_pipe);
        g_pipe = INVALID_HANDLE_VALUE;
    }
}

static void LogLine(const std::string& line) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    std::ofstream out(std::filesystem::path(g_logPath), std::ios::app | std::ios::binary);
    if (!out) return;
    out << line << "\r\n";
    SendPipeLine(line);
}

static void LogFmt(const char* fmt, ...) {
    char buffer[8192] = {};
    va_list args;
    va_start(args, fmt);
    vsnprintf_s(buffer, _TRUNCATE, fmt, args);
    va_end(args);
    LogLine(buffer);
}

static float RuleMultiplier(const Config& cfg, const std::string& text) {
    const std::string lower = Lower(text);
    auto match = [&](std::initializer_list<const char*> needles) {
        for (auto* n : needles) if (lower.find(n) != std::string::npos) return true;
        return false;
    };

    if (match({"music", "bgm", "mus_", "song", "bus:/music"}))
        return cfg.music.enabled ? cfg.music.multiplier : 0.0f;
    if (match({"dialogue", "voice", "speech", "vo_", "bus:/vo"}))
        return cfg.dialogue.enabled ? cfg.dialogue.multiplier : 0.0f;
    if (match({"ambient", "amb_", "atmo", "environment"}))
        return cfg.ambient.enabled ? cfg.ambient.multiplier : 0.0f;
    if (match({"ui", "menu", "interface", "click", "bus:/ui"}))
        return cfg.ui.enabled ? cfg.ui.multiplier : 0.0f;
    return 1.0f;
}

static std::string NormalizeOrUnknown(const std::string& p, const char* unknown) {
    return p.empty() ? std::string(unknown) : p;
}

static std::string TryQueryPathFromDescription(void* desc);
static std::string TryQueryPathFromInstance(void* inst);
static std::string TryQueryPathFromBus(void* bus);
static std::string TryQueryPathFromVca(void* vca);

// ------------------------------------------------------------
// FMOD method signatures
// ------------------------------------------------------------
using FnSystemLoadBankFile = FMOD_RESULT(*)(void* self, const char* filename, unsigned int flags, void** bank);
using FnSystemGetEvent = FMOD_RESULT(*)(void* self, const char* path, void** desc);
using FnSystemGetBus = FMOD_RESULT(*)(void* self, const char* path, void** bus);
using FnSystemSetParameterByName = FMOD_RESULT(*)(void* self, const char* name, float value, bool ignoreSeekSpeed);
using FnSystemGetParameterByName = FMOD_RESULT(*)(void* self, const char* name, float* value, float* finalValue);
using FnSystemSetParameterByID = FMOD_RESULT(*)(void* self, unsigned long long id, float value, bool ignoreSeekSpeed);
using FnSystemGetParameterByID = FMOD_RESULT(*)(void* self, unsigned long long id, float* value, float* finalValue);

using FnEventDescriptionCreateInstance = FMOD_RESULT(*)(void* self, void** instance);
using FnEventDescriptionGetPath = FMOD_RESULT(*)(void* self, char* path, int capacity, int* retrieved);

using FnEventInstanceStart = FMOD_RESULT(*)(void* self);
using FnEventInstanceSetVolume = FMOD_RESULT(*)(void* self, float volume);
using FnEventInstanceSetParameterByName = FMOD_RESULT(*)(void* self, const char* name, float value, bool ignoreSeekSpeed);
using FnEventInstanceSetParameterByID = FMOD_RESULT(*)(void* self, unsigned long long id, float value, bool ignoreSeekSpeed);
using FnEventInstanceGetParameterByName = FMOD_RESULT(*)(void* self, const char* name, void** parameter);
using FnEventInstanceGetParameterByID = FMOD_RESULT(*)(void* self, unsigned long long id, float* value, float* finalValue);
using FnEventInstanceGetDescription = FMOD_RESULT(*)(void* self, void** desc);
using FnEventInstanceGetPath = FMOD_RESULT(*)(void* self, char* path, int capacity, int* retrieved);

using FnBusSetVolume = FMOD_RESULT(*)(void* self, float volume);
using FnBusGetVolume = FMOD_RESULT(*)(void* self, float* volume, float* finalVolume);
using FnBusSetMute = FMOD_RESULT(*)(void* self, bool mute);
using FnBusGetMute = FMOD_RESULT(*)(void* self, bool* mute);
using FnBusGetPath = FMOD_RESULT(*)(void* self, char* path, int capacity, int* retrieved);

using FnVcaSetVolume = FMOD_RESULT(*)(void* self, float volume);
using FnVcaGetVolume = FMOD_RESULT(*)(void* self, float* volume, float* finalVolume);
using FnVcaGetPath = FMOD_RESULT(*)(void* self, char* path, int capacity, int* retrieved);

static FnSystemLoadBankFile g_origSystemLoadBankFile = nullptr;
static FnSystemGetEvent g_origSystemGetEvent = nullptr;
static FnSystemGetBus g_origSystemGetBus = nullptr;
static FnSystemSetParameterByName g_origSystemSetParameterByName = nullptr;
static FnSystemGetParameterByName g_origSystemGetParameterByName = nullptr;
static FnSystemSetParameterByID g_origSystemSetParameterByID = nullptr;
static FnSystemGetParameterByID g_origSystemGetParameterByID = nullptr;
static FnEventDescriptionCreateInstance g_origEventDescriptionCreateInstance = nullptr;
static FnEventDescriptionGetPath g_origEventDescriptionGetPath = nullptr;
static FnEventInstanceStart g_origEventInstanceStart = nullptr;
static FnEventInstanceSetVolume g_origEventInstanceSetVolume = nullptr;
static FnEventInstanceSetParameterByName g_origEventInstanceSetParameterByName = nullptr;
static FnEventInstanceSetParameterByID g_origEventInstanceSetParameterByID = nullptr;
static FnEventInstanceGetParameterByName g_origEventInstanceGetParameterByName = nullptr;
static FnEventInstanceGetParameterByID g_origEventInstanceGetParameterByID = nullptr;
static FnEventInstanceGetDescription g_origEventInstanceGetDescription = nullptr;
static FnEventInstanceGetPath g_origEventInstanceGetPath = nullptr;
static FnBusSetVolume g_origBusSetVolume = nullptr;
static FnBusGetVolume g_origBusGetVolume = nullptr;
static FnBusSetMute g_origBusSetMute = nullptr;
static FnBusGetMute g_origBusGetMute = nullptr;
static FnBusGetPath g_origBusGetPath = nullptr;
static FnVcaSetVolume g_origVcaSetVolume = nullptr;
static FnVcaGetVolume g_origVcaGetVolume = nullptr;
static FnVcaGetPath g_origVcaGetPath = nullptr;

static std::string GetPath(void* obj, const std::unordered_map<void*, std::string>& map) {
    auto it = map.find(obj);
    return it == map.end() ? std::string() : it->second;
}

static std::string TryQueryPathFromDescription(void* desc) {
    if (!desc || !g_origEventDescriptionGetPath) return {};
    char path[1024] = {};
    int retrieved = 0;
    auto hr = g_origEventDescriptionGetPath(desc, path, (int)sizeof(path), &retrieved);
    return (hr == 0 && path[0]) ? std::string(path) : std::string();
}

static std::string TryQueryPathFromInstance(void* inst) {
    if (!inst || !g_origEventInstanceGetDescription) return {};
    void* desc = nullptr;
    auto hr = g_origEventInstanceGetDescription(inst, &desc);
    if (hr != 0 || !desc) return {};
    auto p = GetPath(desc, g_descPaths);
    if (p.empty()) p = TryQueryPathFromDescription(desc);
    return p;
}

static std::string TryQueryPathFromBus(void* bus) {
    if (!bus || !g_origBusGetPath) return {};
    char path[1024] = {};
    int retrieved = 0;
    auto hr = g_origBusGetPath(bus, path, (int)sizeof(path), &retrieved);
    return (hr == 0 && path[0]) ? std::string(path) : std::string();
}

static std::string TryQueryPathFromVca(void* vca) {
    if (!vca || !g_origVcaGetPath) return {};
    char path[1024] = {};
    int retrieved = 0;
    auto hr = g_origVcaGetPath(vca, path, (int)sizeof(path), &retrieved);
    return (hr == 0 && path[0]) ? std::string(path) : std::string();
}

static float ApplyScaling(const std::string& path, float volume) {
    auto cfg = GetConfigSnapshot();
    return volume * RuleMultiplier(cfg, path);
}

// ------------------------------------------------------------
// Hooked FMOD calls
// ------------------------------------------------------------
static FMOD_RESULT Hook_System_LoadBankFile(void* self, const char* filename, unsigned int flags, void** bank) {
    auto hr = g_origSystemLoadBankFile(self, filename, flags, bank);
    LogFmt("[FMOD] System::loadBankFile self=%p file=%s flags=0x%08X -> bank=%p hr=%d", self, filename ? filename : "<null>", flags, bank ? *bank : nullptr, hr);
    return hr;
}

static FMOD_RESULT Hook_System_GetEvent(void* self, const char* path, void** desc) {
    auto hr = g_origSystemGetEvent(self, path, desc);
    void* obj = desc ? *desc : nullptr;
    LogFmt("[FMOD] System::getEvent self=%p path=%s -> desc=%p hr=%d", self, path ? path : "<null>", obj, hr);
    if (obj && path) g_descPaths[obj] = path;
    return hr;
}

static FMOD_RESULT Hook_System_GetBus(void* self, const char* path, void** bus) {
    auto hr = g_origSystemGetBus(self, path, bus);
    void* obj = bus ? *bus : nullptr;
    LogFmt("[FMOD] System::getBus self=%p path=%s -> bus=%p hr=%d", self, path ? path : "<null>", obj, hr);
    if (obj && path) g_busPaths[obj] = path;
    return hr;
}

static FMOD_RESULT Hook_System_SetParameterByName(void* self, const char* name, float value, bool ignoreSeekSpeed) {
    LogFmt("[FMOD] System::setParameterByName self=%p name=%s value=%.6f ignoreSeekSpeed=%d", self, name ? name : "<null>", value, (int)ignoreSeekSpeed);
    return g_origSystemSetParameterByName(self, name, value, ignoreSeekSpeed);
}

static FMOD_RESULT Hook_System_GetParameterByName(void* self, const char* name, float* value, float* finalValue) {
    auto hr = g_origSystemGetParameterByName(self, name, value, finalValue);
    LogFmt("[FMOD] System::getParameterByName self=%p name=%s -> value=%s final=%s hr=%d", self, name ? name : "<null>", value ? std::to_string(*value).c_str() : "<null>", finalValue ? std::to_string(*finalValue).c_str() : "<null>", hr);
    return hr;
}

static FMOD_RESULT Hook_System_SetParameterByID(void* self, unsigned long long id, float value, bool ignoreSeekSpeed) {
    LogFmt("[FMOD] System::setParameterByID self=%p id=0x%016llX value=%.6f ignoreSeekSpeed=%d", self, id, value, (int)ignoreSeekSpeed);
    return g_origSystemSetParameterByID(self, id, value, ignoreSeekSpeed);
}

static FMOD_RESULT Hook_System_GetParameterByID(void* self, unsigned long long id, float* value, float* finalValue) {
    auto hr = g_origSystemGetParameterByID(self, id, value, finalValue);
    LogFmt("[FMOD] System::getParameterByID self=%p id=0x%016llX -> value=%s final=%s hr=%d", self, id, value ? std::to_string(*value).c_str() : "<null>", finalValue ? std::to_string(*finalValue).c_str() : "<null>", hr);
    return hr;
}

static FMOD_RESULT Hook_EventDescription_GetPath(void* self, char* path, int capacity, int* retrieved) {
    auto hr = g_origEventDescriptionGetPath(self, path, capacity, retrieved);
    LogFmt("[FMOD] EventDescription::getPath desc=%p -> path=%s cap=%d retrieved=%d hr=%d", self, path ? path : "<null>", capacity, retrieved ? *retrieved : -1, hr);
    if (hr == 0 && path && path[0]) g_descPaths[self] = path;
    return hr;
}

static FMOD_RESULT Hook_EventDescription_CreateInstance(void* self, void** instance) {
    auto hr = g_origEventDescriptionCreateInstance(self, instance);
    void* obj = instance ? *instance : nullptr;
    std::string path = GetPath(self, g_descPaths);
    if (path.empty()) path = TryQueryPathFromDescription(self);
    LogFmt("[FMOD] EventDescription::createInstance desc=%p event=%s -> instance=%p hr=%d", self, path.empty() ? "<unknown-event>" : path.c_str(), obj, hr);
    if (obj) g_instancePaths[obj] = path.empty() ? std::string("<unknown-event>") : path;
    return hr;
}

static FMOD_RESULT Hook_EventInstance_Start(void* self) {
    std::string path = GetPath(self, g_instancePaths);
    if (path.empty()) path = TryQueryPathFromInstance(self);
    LogFmt("[FMOD] EventInstance::start self=%p event=%s", self, path.empty() ? "<unknown-instance>" : path.c_str());
    return g_origEventInstanceStart(self);
}

static FMOD_RESULT Hook_EventInstance_SetVolume(void* self, float volume) {
    std::string path = GetPath(self, g_instancePaths);
    if (path.empty()) path = TryQueryPathFromInstance(self);
    float outVol = path.empty() ? volume : ApplyScaling(path, volume);
    if (!path.empty()) g_instancePaths[self] = path;
    if (outVol != volume)
        LogFmt("[FMOD] EventInstance::setVolume self=%p event=%s volume=%.6f scaled=%.6f", self, path.empty() ? "<unknown-instance>" : path.c_str(), volume, outVol);
    else
        LogFmt("[FMOD] EventInstance::setVolume self=%p event=%s volume=%.6f", self, path.empty() ? "<unknown-instance>" : path.c_str(), volume);
    return g_origEventInstanceSetVolume(self, outVol);
}

static FMOD_RESULT Hook_EventInstance_SetParameterByName(void* self, const char* name, float value, bool ignoreSeekSpeed) {
    std::string path = GetPath(self, g_instancePaths);
    if (path.empty()) path = TryQueryPathFromInstance(self);
    if (!path.empty()) g_instancePaths[self] = path;

    float out = value;
    if (name && (ContainsI(name, "volume") || ContainsI(name, "music")) && !path.empty()) out = ApplyScaling(path, value);
    LogFmt("[FMOD] EventInstance::setParameterByName self=%p event=%s name=%s value=%.6f ignoreSeekSpeed=%d", self, path.empty() ? "<unknown-instance>" : path.c_str(), name ? name : "<null>", out, (int)ignoreSeekSpeed);
    return g_origEventInstanceSetParameterByName(self, name, out, ignoreSeekSpeed);
}

static FMOD_RESULT Hook_EventInstance_SetParameterByID(void* self, unsigned long long id, float value, bool ignoreSeekSpeed) {
    std::string path = GetPath(self, g_instancePaths);
    if (path.empty()) path = TryQueryPathFromInstance(self);
    if (!path.empty()) g_instancePaths[self] = path;
    float out = path.empty() ? value : ApplyScaling(path, value);
    LogFmt("[FMOD] EventInstance::setParameterByID self=%p event=%s id=0x%016llX value=%.6f ignoreSeekSpeed=%d", self, path.empty() ? "<unknown-instance>" : path.c_str(), id, out, (int)ignoreSeekSpeed);
    return g_origEventInstanceSetParameterByID(self, id, out, ignoreSeekSpeed);
}

static FMOD_RESULT Hook_EventInstance_GetParameterByName(void* self, const char* name, void** parameter) {
    auto hr = g_origEventInstanceGetParameterByName(self, name, parameter);
    std::string path = GetPath(self, g_instancePaths);
    if (path.empty()) path = TryQueryPathFromInstance(self);
    LogFmt("[FMOD] EventInstance::getParameterByName self=%p event=%s name=%s -> param=%p hr=%d", self, path.empty() ? "<unknown-instance>" : path.c_str(), name ? name : "<null>", parameter ? *parameter : nullptr, hr);
    return hr;
}

static FMOD_RESULT Hook_EventInstance_GetParameterByID(void* self, unsigned long long id, float* value, float* finalValue) {
    auto hr = g_origEventInstanceGetParameterByID(self, id, value, finalValue);
    std::string path = GetPath(self, g_instancePaths);
    if (path.empty()) path = TryQueryPathFromInstance(self);
    LogFmt("[FMOD] EventInstance::getParameterByID self=%p event=%s id=0x%016llX -> value=%s final=%s hr=%d", self, path.empty() ? "<unknown-instance>" : path.c_str(), id, value ? std::to_string(*value).c_str() : "<null>", finalValue ? std::to_string(*finalValue).c_str() : "<null>", hr);
    return hr;
}

static FMOD_RESULT Hook_EventInstance_GetDescription(void* self, void** desc) {
    auto hr = g_origEventInstanceGetDescription(self, desc);
    std::string path;
    if (desc && *desc) {
        path = GetPath(*desc, g_descPaths);
        if (path.empty()) path = TryQueryPathFromDescription(*desc);
        if (!path.empty()) g_instancePaths[self] = path;
    }
    LogFmt("[FMOD] EventInstance::getDescription self=%p -> desc=%p event=%s hr=%d", self, desc ? *desc : nullptr, path.empty() ? "<unknown-instance>" : path.c_str(), hr);
    return hr;
}

static FMOD_RESULT Hook_EventInstance_GetPath(void* self, char* path, int capacity, int* retrieved) {
    auto hr = g_origEventInstanceGetPath(self, path, capacity, retrieved);
    LogFmt("[FMOD] EventInstance::getPath self=%p -> path=%s cap=%d retrieved=%d hr=%d", self, path ? path : "<null>", capacity, retrieved ? *retrieved : -1, hr);
    if (hr == 0 && path && path[0]) g_instancePaths[self] = path;
    return hr;
}

static FMOD_RESULT Hook_Bus_SetVolume(void* self, float volume) {
    std::string path = GetPath(self, g_busPaths);
    if (path.empty()) path = TryQueryPathFromBus(self);
    if (!path.empty()) g_busPaths[self] = path;
    float outVol = path.empty() ? volume : ApplyScaling(path, volume);
    if (outVol != volume)
        LogFmt("[FMOD] Bus::setVolume self=%p bus=%s volume=%.6f scaled=%.6f", self, path.empty() ? "<unknown-bus>" : path.c_str(), volume, outVol);
    else
        LogFmt("[FMOD] Bus::setVolume self=%p bus=%s volume=%.6f", self, path.empty() ? "<unknown-bus>" : path.c_str(), volume);
    return g_origBusSetVolume(self, outVol);
}

static FMOD_RESULT Hook_Bus_GetVolume(void* self, float* volume, float* finalVolume) {
    auto hr = g_origBusGetVolume(self, volume, finalVolume);
    std::string path = GetPath(self, g_busPaths);
    if (path.empty()) path = TryQueryPathFromBus(self);
    LogFmt("[FMOD] Bus::getVolume self=%p bus=%s -> volume=%s final=%s hr=%d", self, path.empty() ? "<unknown-bus>" : path.c_str(), volume ? std::to_string(*volume).c_str() : "<null>", finalVolume ? std::to_string(*finalVolume).c_str() : "<null>", hr);
    return hr;
}

static FMOD_RESULT Hook_Bus_SetMute(void* self, bool mute) {
    std::string path = GetPath(self, g_busPaths);
    if (path.empty()) path = TryQueryPathFromBus(self);
    if (!path.empty()) g_busPaths[self] = path;
    LogFmt("[FMOD] Bus::setMute self=%p bus=%s mute=%d", self, path.empty() ? "<unknown-bus>" : path.c_str(), (int)mute);
    return g_origBusSetMute(self, mute);
}

static FMOD_RESULT Hook_Bus_GetMute(void* self, bool* mute) {
    auto hr = g_origBusGetMute(self, mute);
    std::string path = GetPath(self, g_busPaths);
    if (path.empty()) path = TryQueryPathFromBus(self);
    LogFmt("[FMOD] Bus::getMute self=%p bus=%s -> mute=%d hr=%d", self, path.empty() ? "<unknown-bus>" : path.c_str(), mute ? (int)(*mute) : -1, hr);
    return hr;
}

static FMOD_RESULT Hook_Bus_GetPath(void* self, char* path, int capacity, int* retrieved) {
    auto hr = g_origBusGetPath(self, path, capacity, retrieved);
    LogFmt("[FMOD] Bus::getPath self=%p -> path=%s cap=%d retrieved=%d hr=%d", self, path ? path : "<null>", capacity, retrieved ? *retrieved : -1, hr);
    if (hr == 0 && path && path[0]) g_busPaths[self] = path;
    return hr;
}

static FMOD_RESULT Hook_Vca_SetVolume(void* self, float volume) {
    std::string path = GetPath(self, g_vcaPaths);
    if (path.empty()) path = TryQueryPathFromVca(self);
    if (!path.empty()) g_vcaPaths[self] = path;
    float outVol = path.empty() ? volume : ApplyScaling(path, volume);
    if (outVol != volume)
        LogFmt("[FMOD] VCA::setVolume self=%p vca=%s volume=%.6f scaled=%.6f", self, path.empty() ? "<unknown-vca>" : path.c_str(), volume, outVol);
    else
        LogFmt("[FMOD] VCA::setVolume self=%p vca=%s volume=%.6f", self, path.empty() ? "<unknown-vca>" : path.c_str(), volume);
    return g_origVcaSetVolume(self, outVol);
}

static FMOD_RESULT Hook_Vca_GetVolume(void* self, float* volume, float* finalVolume) {
    auto hr = g_origVcaGetVolume(self, volume, finalVolume);
    std::string path = GetPath(self, g_vcaPaths);
    if (path.empty()) path = TryQueryPathFromVca(self);
    LogFmt("[FMOD] VCA::getVolume self=%p vca=%s -> volume=%s final=%s hr=%d", self, path.empty() ? "<unknown-vca>" : path.c_str(), volume ? std::to_string(*volume).c_str() : "<null>", finalVolume ? std::to_string(*finalVolume).c_str() : "<null>", hr);
    return hr;
}

static FMOD_RESULT Hook_Vca_GetPath(void* self, char* path, int capacity, int* retrieved) {
    auto hr = g_origVcaGetPath(self, path, capacity, retrieved);
    LogFmt("[FMOD] VCA::getPath self=%p -> path=%s cap=%d retrieved=%d hr=%d", self, path ? path : "<null>", capacity, retrieved ? *retrieved : -1, hr);
    if (hr == 0 && path && path[0]) g_vcaPaths[self] = path;
    return hr;
}

// ------------------------------------------------------------
// Import patching
// ------------------------------------------------------------
static bool NameContains(const char* name, const std::string& pattern) {
    return name && std::strstr(name, pattern.c_str()) != nullptr;
}

static bool PatchImportEntry(IMAGE_THUNK_DATA64* thunk, void* hook, void** original, const char* moduleName, const char* funcName, const char* label) {
    if (!thunk || !hook || !funcName || !label) return false;
    void* current = reinterpret_cast<void*>(static_cast<uintptr_t>(thunk->u1.Function));
    if (current == hook) return false;

    DWORD oldProtect = 0;
    if (!VirtualProtect(&thunk->u1.Function, sizeof(ULONG_PTR_T), PAGE_EXECUTE_READWRITE, &oldProtect)) {
        LogFmt("[FMOD] VirtualProtect failed for %s in %s (err=%lu)", label, moduleName ? moduleName : "<module>", GetLastError());
        return false;
    }

    if (original && *original == nullptr) *original = current;
    thunk->u1.Function = static_cast<ULONGLONG>(reinterpret_cast<uintptr_t>(hook));
    DWORD dummy = 0;
    VirtualProtect(&thunk->u1.Function, sizeof(ULONG_PTR_T), oldProtect, &dummy);
    FlushInstructionCache(GetCurrentProcess(), &thunk->u1.Function, sizeof(ULONG_PTR_T));

    LogFmt("[FMOD] Patched %-28s in %-24s import=%s old=%p new=%p", label, moduleName ? moduleName : "<module>", funcName, current, hook);
    return true;
}

static bool PatchModuleImports(HMODULE module) {
    if (!module) return false;
    auto* base = reinterpret_cast<std::uint8_t*>(module);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress || !dir.Size) return false;
    auto* imports = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
    bool any = false;

    for (; imports->Name != 0; ++imports) {
        const char* importedDll = reinterpret_cast<const char*>(base + imports->Name);
        if (!importedDll || _stricmp(importedDll, "fmodstudio64.dll") != 0) continue;
        auto* originalThunk = imports->OriginalFirstThunk ? reinterpret_cast<IMAGE_THUNK_DATA64*>(base + imports->OriginalFirstThunk) : nullptr;
        auto* firstThunk = imports->FirstThunk ? reinterpret_cast<IMAGE_THUNK_DATA64*>(base + imports->FirstThunk) : nullptr;
        if (!firstThunk) continue;

        for (size_t i = 0; firstThunk[i].u1.Function != 0; ++i) {
            const char* importName = nullptr;
            if (originalThunk && !IMAGE_SNAP_BY_ORDINAL64(originalThunk[i].u1.Ordinal)) {
                auto* byName = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + originalThunk[i].u1.AddressOfData);
                importName = reinterpret_cast<const char*>(byName->Name);
            }
            if (!importName) continue;

            if (NameContains(importName, "?loadBankFile@System@Studio@FMOD")) any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_System_LoadBankFile), reinterpret_cast<void**>(&g_origSystemLoadBankFile), "fmodstudio64.dll", importName, "System::loadBankFile");
            else if (NameContains(importName, "?getEvent@System@Studio@FMOD")) any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_System_GetEvent), reinterpret_cast<void**>(&g_origSystemGetEvent), "fmodstudio64.dll", importName, "System::getEvent");
            else if (NameContains(importName, "?getBus@System@Studio@FMOD")) any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_System_GetBus), reinterpret_cast<void**>(&g_origSystemGetBus), "fmodstudio64.dll", importName, "System::getBus");
            else if (NameContains(importName, "?setParameterByName@System@Studio@FMOD")) any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_System_SetParameterByName), reinterpret_cast<void**>(&g_origSystemSetParameterByName), "fmodstudio64.dll", importName, "System::setParameterByName");
            else if (NameContains(importName, "?getParameterByName@System@Studio@FMOD")) any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_System_GetParameterByName), reinterpret_cast<void**>(&g_origSystemGetParameterByName), "fmodstudio64.dll", importName, "System::getParameterByName");
            else if (NameContains(importName, "?setParameterByID@System@Studio@FMOD")) any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_System_SetParameterByID), reinterpret_cast<void**>(&g_origSystemSetParameterByID), "fmodstudio64.dll", importName, "System::setParameterByID");
            else if (NameContains(importName, "?getParameterByID@System@Studio@FMOD")) any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_System_GetParameterByID), reinterpret_cast<void**>(&g_origSystemGetParameterByID), "fmodstudio64.dll", importName, "System::getParameterByID");
            else if (NameContains(importName, "?createInstance@EventDescription@Studio@FMOD")) any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_EventDescription_CreateInstance), reinterpret_cast<void**>(&g_origEventDescriptionCreateInstance), "fmodstudio64.dll", importName, "EventDescription::createInstance");
            else if (NameContains(importName, "?getPath@EventDescription@Studio@FMOD")) any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_EventDescription_GetPath), reinterpret_cast<void**>(&g_origEventDescriptionGetPath), "fmodstudio64.dll", importName, "EventDescription::getPath");
            else if (NameContains(importName, "?start@EventInstance@Studio@FMOD")) any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_EventInstance_Start), reinterpret_cast<void**>(&g_origEventInstanceStart), "fmodstudio64.dll", importName, "EventInstance::start");
            else if (NameContains(importName, "?setVolume@EventInstance@Studio@FMOD")) any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_EventInstance_SetVolume), reinterpret_cast<void**>(&g_origEventInstanceSetVolume), "fmodstudio64.dll", importName, "EventInstance::setVolume");
            else if (NameContains(importName, "?setParameterByName@EventInstance@Studio@FMOD")) any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_EventInstance_SetParameterByName), reinterpret_cast<void**>(&g_origEventInstanceSetParameterByName), "fmodstudio64.dll", importName, "EventInstance::setParameterByName");
            else if (NameContains(importName, "?setParameterByID@EventInstance@Studio@FMOD")) any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_EventInstance_SetParameterByID), reinterpret_cast<void**>(&g_origEventInstanceSetParameterByID), "fmodstudio64.dll", importName, "EventInstance::setParameterByID");
            else if (NameContains(importName, "?getParameter@EventInstance@Studio@FMOD")) any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_EventInstance_GetParameterByName), reinterpret_cast<void**>(&g_origEventInstanceGetParameterByName), "fmodstudio64.dll", importName, "EventInstance::getParameter");
            else if (NameContains(importName, "?getParameterByID@EventInstance@Studio@FMOD")) any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_EventInstance_GetParameterByID), reinterpret_cast<void**>(&g_origEventInstanceGetParameterByID), "fmodstudio64.dll", importName, "EventInstance::getParameterByID");
            else if (NameContains(importName, "?getDescription@EventInstance@Studio@FMOD")) any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_EventInstance_GetDescription), reinterpret_cast<void**>(&g_origEventInstanceGetDescription), "fmodstudio64.dll", importName, "EventInstance::getDescription");
            else if (NameContains(importName, "?getPath@EventInstance@Studio@FMOD")) any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_EventInstance_GetPath), reinterpret_cast<void**>(&g_origEventInstanceGetPath), "fmodstudio64.dll", importName, "EventInstance::getPath");
            else if (NameContains(importName, "?setVolume@Bus@Studio@FMOD")) any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_Bus_SetVolume), reinterpret_cast<void**>(&g_origBusSetVolume), "fmodstudio64.dll", importName, "Bus::setVolume");
            else if (NameContains(importName, "?getVolume@Bus@Studio@FMOD")) any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_Bus_GetVolume), reinterpret_cast<void**>(&g_origBusGetVolume), "fmodstudio64.dll", importName, "Bus::getVolume");
            else if (NameContains(importName, "?setMute@Bus@Studio@FMOD")) any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_Bus_SetMute), reinterpret_cast<void**>(&g_origBusSetMute), "fmodstudio64.dll", importName, "Bus::setMute");
            else if (NameContains(importName, "?getMute@Bus@Studio@FMOD")) any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_Bus_GetMute), reinterpret_cast<void**>(&g_origBusGetMute), "fmodstudio64.dll", importName, "Bus::getMute");
            else if (NameContains(importName, "?getPath@Bus@Studio@FMOD")) any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_Bus_GetPath), reinterpret_cast<void**>(&g_origBusGetPath), "fmodstudio64.dll", importName, "Bus::getPath");
            else if (NameContains(importName, "?setVolume@VCA@Studio@FMOD")) any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_Vca_SetVolume), reinterpret_cast<void**>(&g_origVcaSetVolume), "fmodstudio64.dll", importName, "VCA::setVolume");
            else if (NameContains(importName, "?getVolume@VCA@Studio@FMOD")) any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_Vca_GetVolume), reinterpret_cast<void**>(&g_origVcaGetVolume), "fmodstudio64.dll", importName, "VCA::getVolume");
            else if (NameContains(importName, "?getPath@VCA@Studio@FMOD")) any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_Vca_GetPath), reinterpret_cast<void**>(&g_origVcaGetPath), "fmodstudio64.dll", importName, "VCA::getPath");
        }
    }

    return any;
}

static void ScanAndPatchAllModules() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) {
        LogFmt("[FMOD] CreateToolhelp32Snapshot failed (err=%lu)", GetLastError());
        return;
    }

    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    if (!Module32FirstW(snap, &me)) {
        LogFmt("[FMOD] Module32FirstW failed (err=%lu)", GetLastError());
        CloseHandle(snap);
        return;
    }

    do {
        PatchModuleImports(reinterpret_cast<HMODULE>(me.modBaseAddr));
    } while (Module32NextW(snap, &me));

    CloseHandle(snap);
}

static void PipeConnectThread() {
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(g_pipeMutex);
            if (g_pipe != INVALID_HANDLE_VALUE) {
                Sleep(1000);
                continue;
            }
        }

        HANDLE h = CreateFileW(L"\\\\.\\pipe\\TWD_FMOD_Inspector", GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            DWORD mode = PIPE_READMODE_BYTE;
            SetNamedPipeHandleState(h, &mode, nullptr, nullptr);
            std::lock_guard<std::mutex> lock(g_pipeMutex);
            if (g_pipe == INVALID_HANDLE_VALUE) g_pipe = h;
            else CloseHandle(h);
        } else {
            Sleep(1000);
        }
    }
}

static void ConfigWatchThread() {
    for (;;) {
        LoadConfig();
        Sleep(1000);
    }
}

static DWORD WINAPI WorkerThread(LPVOID) {
    g_logPath = GetTempLogPath();
    LogFmt("[FMOD] logger started. log=%S", g_logPath.c_str());
    LoadConfig();
    CreateThread(nullptr, 0, [](LPVOID)->DWORD { PipeConnectThread(); return 0; }, nullptr, 0, nullptr);
    CreateThread(nullptr, 0, [](LPVOID)->DWORD { ConfigWatchThread(); return 0; }, nullptr, 0, nullptr);

    for (;;) {
        ScanAndPatchAllModules();
        Sleep(1000);
    }
    return 0;
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        HANDLE thread = CreateThread(nullptr, 0, WorkerThread, nullptr, 0, nullptr);
        if (thread) CloseHandle(thread);
    } else if (reason == DLL_PROCESS_DETACH) {
        std::lock_guard<std::mutex> lock(g_pipeMutex);
        if (g_pipe != INVALID_HANDLE_VALUE) CloseHandle(g_pipe);
        g_pipe = INVALID_HANDLE_VALUE;
    }
    return TRUE;
}

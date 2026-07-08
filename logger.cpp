// fmod_logger.cpp
// x64 DLL logger for The Walking Dead: Definitive Series FMOD Studio calls.
//
// Build notes:
// - Build as a 64-bit DLL
// - Add MinHook to the project (source or lib/include)
// - Inject this DLL into WDC.exe after the game loads
//
// What it logs:
// - System::loadBankFile
// - System::getEvent
// - System::getBus
// - EventDescription::createInstance
// - EventInstance::start
// - EventInstance::setVolume
// - EventInstance::setParameterByName
// - EventInstance::getParameter
// - EventInstance::getDescription
// - Bus::setVolume
// - Bus::setMute
//
// Log file:
// - %TEMP%\fmod_logger.txt

#include <windows.h>
#include <minhook.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

using FMOD_RESULT = int;
using uint32_t = unsigned int;

static std::mutex g_logMutex;
static std::wstring g_logPath;
static std::unordered_map<void*, std::string> g_descPaths;
static std::unordered_map<void*, std::string> g_instancePaths;
static std::unordered_map<void*, std::string> g_busPaths;

static void LogLine(const std::string& line) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    std::ofstream out(g_logPath, std::ios::app | std::ios::binary);
    if (!out) return;
    out << line << "\r\n";
}

static void LogFmt(const char* fmt, ...) {
    char buffer[4096] = {};
    va_list args;
    va_start(args, fmt);
    vsnprintf_s(buffer, _TRUNCATE, fmt, args);
    va_end(args);
    LogLine(buffer);
}

static std::wstring GetTempLogPath() {
    wchar_t buf[MAX_PATH] = {};
    DWORD n = GetTempPathW(MAX_PATH, buf);
    std::wstring path = (n > 0 && n <= MAX_PATH) ? buf : L"";
    if (path.empty()) path = L".";
    if (!path.empty() && path.back() != L'\\') path.push_back(L'\\');
    path += L"fmod_logger.txt";
    return path;
}

static std::string StripNewline(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n')) s.pop_back();
    return s;
}

struct ExportEntry {
    std::string name;
    void* addr;
};

static std::vector<ExportEntry> EnumerateExports(HMODULE module) {
    std::vector<ExportEntry> result;
    if (!module) return result;

    auto* base = reinterpret_cast<uint8_t*>(module);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return result;

    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return result;

    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!dir.VirtualAddress || !dir.Size) return result;

    auto* exp = reinterpret_cast<IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
    auto* names = reinterpret_cast<DWORD*>(base + exp->AddressOfNames);
    auto* ordinals = reinterpret_cast<WORD*>(base + exp->AddressOfNameOrdinals);
    auto* funcs = reinterpret_cast<DWORD*>(base + exp->AddressOfFunctions);

    result.reserve(exp->NumberOfNames);
    for (DWORD i = 0; i < exp->NumberOfNames; ++i) {
        const char* nm = reinterpret_cast<const char*>(base + names[i]);
        WORD ord = ordinals[i];
        DWORD rva = funcs[ord];
        void* addr = base + rva;
        result.push_back({ nm ? nm : "", addr });
    }
    return result;
}

static bool NameContainsAny(const std::string& name, const std::vector<std::string>& parts) {
    for (const auto& part : parts) {
        if (name.find(part) != std::string::npos) return true;
    }
    return false;
}

template <typename T>
static bool HookExportByPatterns(HMODULE module,
                                 const std::vector<std::string>& patterns,
                                 const char* label,
                                 T detour,
                                 T* original,
                                 std::string* matchedName = nullptr) {
    auto exports = EnumerateExports(module);
    for (const auto& e : exports) {
        if (!NameContainsAny(e.name, patterns)) continue;

        MH_STATUS st = MH_CreateHook(e.addr, reinterpret_cast<LPVOID>(detour), reinterpret_cast<LPVOID*>(original));
        if (st != MH_OK && st != MH_ERROR_ALREADY_CREATED) {
            LogFmt("[FMOD] MH_CreateHook failed for %s (%s) status=%d", label, e.name.c_str(), (int)st);
            continue;
        }

        st = MH_EnableHook(e.addr);
        if (st != MH_OK && st != MH_ERROR_ENABLED) {
            LogFmt("[FMOD] MH_EnableHook failed for %s (%s) status=%d", label, e.name.c_str(), (int)st);
            continue;
        }

        if (matchedName) *matchedName = e.name;
        LogFmt("[FMOD] Hooked %-28s -> %s @ %p", label, e.name.c_str(), e.addr);
        return true;
    }

    LogFmt("[FMOD] Could not find export for %s", label);
    return false;
}

// FMOD object method signatures (x64 default ABI)
using FnSystemLoadBankFile = FMOD_RESULT(*)(void* self, const char* filename, uint32_t flags, void** bank);
using FnSystemGetEvent = FMOD_RESULT(*)(void* self, const char* path, void** desc);
using FnSystemGetBus = FMOD_RESULT(*)(void* self, const char* path, void** bus);
using FnEventDescriptionCreateInstance = FMOD_RESULT(*)(void* self, void** instance);
using FnEventInstanceStart = FMOD_RESULT(*)(void* self);
using FnEventInstanceSetVolume = FMOD_RESULT(*)(void* self, float volume);
using FnEventInstanceSetParameterByName = FMOD_RESULT(*)(void* self, const char* name, float value, bool ignoreSeekSpeed);
using FnEventInstanceGetParameter = FMOD_RESULT(*)(void* self, const char* name, void** parameter);
using FnEventInstanceGetDescription = FMOD_RESULT(*)(void* self, void** desc);
using FnBusSetVolume = FMOD_RESULT(*)(void* self, float volume);
using FnBusSetMute = FMOD_RESULT(*)(void* self, bool mute);

static FnSystemLoadBankFile g_origSystemLoadBankFile = nullptr;
static FnSystemGetEvent g_origSystemGetEvent = nullptr;
static FnSystemGetBus g_origSystemGetBus = nullptr;
static FnEventDescriptionCreateInstance g_origEventDescriptionCreateInstance = nullptr;
static FnEventInstanceStart g_origEventInstanceStart = nullptr;
static FnEventInstanceSetVolume g_origEventInstanceSetVolume = nullptr;
static FnEventInstanceSetParameterByName g_origEventInstanceSetParameterByName = nullptr;
static FnEventInstanceGetParameter g_origEventInstanceGetParameter = nullptr;
static FnEventInstanceGetDescription g_origEventInstanceGetDescription = nullptr;
static FnBusSetVolume g_origBusSetVolume = nullptr;
static FnBusSetMute g_origBusSetMute = nullptr;

static FMOD_RESULT Hook_System_LoadBankFile(void* self, const char* filename, uint32_t flags, void** bank) {
    const char* file = filename ? filename : "<null>";
    FMOD_RESULT hr = g_origSystemLoadBankFile(self, filename, flags, bank);
    LogFmt("[FMOD] System::loadBankFile self=%p file=%s flags=0x%08X -> bank=%p hr=%d",
           self, file, flags, (bank ? *bank : nullptr), hr);
    return hr;
}

static FMOD_RESULT Hook_System_GetEvent(void* self, const char* path, void** desc) {
    const char* p = path ? path : "<null>";
    FMOD_RESULT hr = g_origSystemGetEvent(self, path, desc);
    void* obj = (desc ? *desc : nullptr);
    LogFmt("[FMOD] System::getEvent self=%p path=%s -> desc=%p hr=%d", self, p, obj, hr);
    if (obj && path) g_descPaths[obj] = StripNewline(path);
    return hr;
}

static FMOD_RESULT Hook_System_GetBus(void* self, const char* path, void** bus) {
    const char* p = path ? path : "<null>";
    FMOD_RESULT hr = g_origSystemGetBus(self, path, bus);
    void* obj = (bus ? *bus : nullptr);
    LogFmt("[FMOD] System::getBus  self=%p path=%s -> bus=%p hr=%d", self, p, obj, hr);
    if (obj && path) g_busPaths[obj] = StripNewline(path);
    return hr;
}

static FMOD_RESULT Hook_EventDescription_CreateInstance(void* self, void** instance) {
    FMOD_RESULT hr = g_origEventDescriptionCreateInstance(self, instance);
    void* obj = (instance ? *instance : nullptr);
    const auto it = g_descPaths.find(self);
    const char* path = (it != g_descPaths.end()) ? it->second.c_str() : "<unknown-event>";
    LogFmt("[FMOD] EventDescription::createInstance desc=%p event=%s -> instance=%p hr=%d",
           self, path, obj, hr);
    if (obj) g_instancePaths[obj] = (it != g_descPaths.end()) ? it->second : std::string("<unknown-event>");
    return hr;
}

static FMOD_RESULT Hook_EventInstance_Start(void* self) {
    const auto it = g_instancePaths.find(self);
    const char* path = (it != g_instancePaths.end()) ? it->second.c_str() : "<unknown-instance>";
    LogFmt("[FMOD] EventInstance::start self=%p event=%s", self, path);
    return g_origEventInstanceStart(self);
}

static FMOD_RESULT Hook_EventInstance_SetVolume(void* self, float volume) {
    const auto it = g_instancePaths.find(self);
    const char* path = (it != g_instancePaths.end()) ? it->second.c_str() : "<unknown-instance>";
    LogFmt("[FMOD] EventInstance::setVolume self=%p event=%s volume=%.6f", self, path, volume);
    return g_origEventInstanceSetVolume(self, volume);
}

static FMOD_RESULT Hook_EventInstance_SetParameterByName(void* self, const char* name, float value, bool ignoreSeekSpeed) {
    const auto it = g_instancePaths.find(self);
    const char* path = (it != g_instancePaths.end()) ? it->second.c_str() : "<unknown-instance>";
    LogFmt("[FMOD] EventInstance::setParameterByName self=%p event=%s name=%s value=%.6f ignoreSeekSpeed=%d",
           self, path, name ? name : "<null>", value, (int)ignoreSeekSpeed);
    return g_origEventInstanceSetParameterByName(self, name, value, ignoreSeekSpeed);
}

static FMOD_RESULT Hook_EventInstance_GetParameter(void* self, const char* name, void** parameter) {
    FMOD_RESULT hr = g_origEventInstanceGetParameter(self, name, parameter);
    const auto it = g_instancePaths.find(self);
    const char* path = (it != g_instancePaths.end()) ? it->second.c_str() : "<unknown-instance>";
    LogFmt("[FMOD] EventInstance::getParameter self=%p event=%s name=%s -> param=%p hr=%d",
           self, path, name ? name : "<null>", (parameter ? *parameter : nullptr), hr);
    return hr;
}

static FMOD_RESULT Hook_EventInstance_GetDescription(void* self, void** desc) {
    FMOD_RESULT hr = g_origEventInstanceGetDescription(self, desc);
    LogFmt("[FMOD] EventInstance::getDescription self=%p -> desc=%p hr=%d", self, (desc ? *desc : nullptr), hr);
    return hr;
}

static FMOD_RESULT Hook_Bus_SetVolume(void* self, float volume) {
    const auto it = g_busPaths.find(self);
    const char* path = (it != g_busPaths.end()) ? it->second.c_str() : "<unknown-bus>";
    LogFmt("[FMOD] Bus::setVolume self=%p bus=%s volume=%.6f", self, path, volume);
    return g_origBusSetVolume(self, volume);
}

static FMOD_RESULT Hook_Bus_SetMute(void* self, bool mute) {
    const auto it = g_busPaths.find(self);
    const char* path = (it != g_busPaths.end()) ? it->second.c_str() : "<unknown-bus>";
    LogFmt("[FMOD] Bus::setMute self=%p bus=%s mute=%d", self, path, (int)mute);
    return g_origBusSetMute(self, mute);
}

static HMODULE WaitForModule(const wchar_t* name, DWORD timeoutMs) {
    const DWORD step = 50;
    DWORD waited = 0;
    while (waited < timeoutMs) {
        HMODULE mod = GetModuleHandleW(name);
        if (mod) return mod;
        Sleep(step);
        waited += step;
    }
    return nullptr;
}

static void InstallHooks() {
    g_logPath = GetTempLogPath();
    LogFmt("[FMOD] logger starting. log=%S", g_logPath.c_str());

    if (MH_Initialize() != MH_OK) {
        LogLine("[FMOD] MH_Initialize failed");
        return;
    }

    HMODULE hStudio = WaitForModule(L"fmodstudio64.dll", 15000);
    HMODULE hCore = WaitForModule(L"fmod64.dll", 15000);

    LogFmt("[FMOD] fmodstudio64.dll=%p", hStudio);
    LogFmt("[FMOD] fmod64.dll=%p", hCore);

    if (!hStudio) {
        LogLine("[FMOD] fmodstudio64.dll not loaded; aborting");
        return;
    }

    HookExportByPatterns<FnSystemLoadBankFile>(
        hStudio,
        {"?loadBankFile@System@Studio@FMOD"},
        "System::loadBankFile",
        &Hook_System_LoadBankFile,
        &g_origSystemLoadBankFile);

    HookExportByPatterns<FnSystemGetEvent>(
        hStudio,
        {"?getEvent@System@Studio@FMOD"},
        "System::getEvent",
        &Hook_System_GetEvent,
        &g_origSystemGetEvent);

    HookExportByPatterns<FnSystemGetBus>(
        hStudio,
        {"?getBus@System@Studio@FMOD"},
        "System::getBus",
        &Hook_System_GetBus,
        &g_origSystemGetBus);

    HookExportByPatterns<FnEventDescriptionCreateInstance>(
        hStudio,
        {"?createInstance@EventDescription@Studio@FMOD"},
        "EventDescription::createInstance",
        &Hook_EventDescription_CreateInstance,
        &g_origEventDescriptionCreateInstance);

    HookExportByPatterns<FnEventInstanceStart>(
        hStudio,
        {"?start@EventInstance@Studio@FMOD"},
        "EventInstance::start",
        &Hook_EventInstance_Start,
        &g_origEventInstanceStart);

    HookExportByPatterns<FnEventInstanceSetVolume>(
        hStudio,
        {"?setVolume@EventInstance@Studio@FMOD"},
        "EventInstance::setVolume",
        &Hook_EventInstance_SetVolume,
        &g_origEventInstanceSetVolume);

    HookExportByPatterns<FnEventInstanceSetParameterByName>(
        hStudio,
        {"?setParameterByName@EventInstance@Studio@FMOD"},
        "EventInstance::setParameterByName",
        &Hook_EventInstance_SetParameterByName,
        &g_origEventInstanceSetParameterByName);

    HookExportByPatterns<FnEventInstanceGetParameter>(
        hStudio,
        {"?getParameter@EventInstance@Studio@FMOD"},
        "EventInstance::getParameter",
        &Hook_EventInstance_GetParameter,
        &g_origEventInstanceGetParameter);

    HookExportByPatterns<FnEventInstanceGetDescription>(
        hStudio,
        {"?getDescription@EventInstance@Studio@FMOD"},
        "EventInstance::getDescription",
        &Hook_EventInstance_GetDescription,
        &g_origEventInstanceGetDescription);

    HookExportByPatterns<FnBusSetVolume>(
        hStudio,
        {"?setVolume@Bus@Studio@FMOD"},
        "Bus::setVolume",
        &Hook_Bus_SetVolume,
        &g_origBusSetVolume);

    HookExportByPatterns<FnBusSetMute>(
        hStudio,
        {"?setMute@Bus@Studio@FMOD"},
        "Bus::setMute",
        &Hook_Bus_SetMute,
        &g_origBusSetMute);

    LogLine("[FMOD] hooks installed");
}

static DWORD WINAPI WorkerThread(LPVOID) {
    InstallHooks();
    return 0;
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        CreateThread(nullptr, 0, WorkerThread, nullptr, 0, nullptr);
    } else if (reason == DLL_PROCESS_DETACH) {
        if (MH_Initialized()) MH_Uninitialize();
    }
    return TRUE;
}

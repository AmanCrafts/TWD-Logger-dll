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

using FMOD_RESULT = int;
using ULONG_PTR_T = ULONG_PTR;

static std::mutex g_logMutex;
static std::wstring g_logPath;

static std::unordered_map<void*, std::string> g_descPaths;
static std::unordered_map<void*, std::string> g_instancePaths;
static std::unordered_map<void*, std::string> g_busPaths;

static void LogLine(const std::string& line) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    std::ofstream out(std::filesystem::path(g_logPath), std::ios::app | std::ios::binary);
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
    std::wstring path = (n > 0 && n <= MAX_PATH) ? buf : L".";
    if (!path.empty() && path.back() != L'\\') path.push_back(L'\\');
    path += L"fmod_logger.txt";
    return path;
}

struct HookSpec {
    std::string pattern;
    void* hook;
    void** original;
    const char* label;
};

using FnSystemLoadBankFile = FMOD_RESULT(*)(void* self, const char* filename, unsigned int flags, void** bank);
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

static FMOD_RESULT Hook_System_LoadBankFile(void* self, const char* filename, unsigned int flags, void** bank) {
    auto hr = g_origSystemLoadBankFile(self, filename, flags, bank);
    LogFmt("[FMOD] System::loadBankFile self=%p file=%s flags=0x%08X -> bank=%p hr=%d",
           self, filename ? filename : "<null>", flags, bank ? *bank : nullptr, hr);
    return hr;
}

static FMOD_RESULT Hook_System_GetEvent(void* self, const char* path, void** desc) {
    auto hr = g_origSystemGetEvent(self, path, desc);
    void* obj = desc ? *desc : nullptr;
    LogFmt("[FMOD] System::getEvent self=%p path=%s -> desc=%p hr=%d",
           self, path ? path : "<null>", obj, hr);
    if (obj && path) g_descPaths[obj] = path;
    return hr;
}

static FMOD_RESULT Hook_System_GetBus(void* self, const char* path, void** bus) {
    auto hr = g_origSystemGetBus(self, path, bus);
    void* obj = bus ? *bus : nullptr;
    LogFmt("[FMOD] System::getBus self=%p path=%s -> bus=%p hr=%d",
           self, path ? path : "<null>", obj, hr);
    if (obj && path) g_busPaths[obj] = path;
    return hr;
}

static FMOD_RESULT Hook_EventDescription_CreateInstance(void* self, void** instance) {
    auto hr = g_origEventDescriptionCreateInstance(self, instance);
    void* obj = instance ? *instance : nullptr;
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
    auto hr = g_origEventInstanceGetParameter(self, name, parameter);
    const auto it = g_instancePaths.find(self);
    const char* path = (it != g_instancePaths.end()) ? it->second.c_str() : "<unknown-instance>";
    LogFmt("[FMOD] EventInstance::getParameter self=%p event=%s name=%s -> param=%p hr=%d",
           self, path, name ? name : "<null>", parameter ? *parameter : nullptr, hr);
    return hr;
}

static FMOD_RESULT Hook_EventInstance_GetDescription(void* self, void** desc) {
    auto hr = g_origEventInstanceGetDescription(self, desc);
    LogFmt("[FMOD] EventInstance::getDescription self=%p -> desc=%p hr=%d", self, desc ? *desc : nullptr, hr);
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

    if (original && *original == nullptr) {
        *original = current;
    }

    thunk->u1.Function = static_cast<ULONGLONG>(reinterpret_cast<uintptr_t>(hook));

    DWORD dummy = 0;
    VirtualProtect(&thunk->u1.Function, sizeof(ULONG_PTR_T), oldProtect, &dummy);
    FlushInstructionCache(GetCurrentProcess(), &thunk->u1.Function, sizeof(ULONG_PTR_T));

    LogFmt("[FMOD] Patched %-28s in %-24s import=%s old=%p new=%p",
           label, moduleName ? moduleName : "<module>", funcName, current, hook);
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
        if (!importedDll) continue;
        if (_stricmp(importedDll, "fmodstudio64.dll") != 0) continue;

        auto* originalThunk = imports->OriginalFirstThunk
            ? reinterpret_cast<IMAGE_THUNK_DATA64*>(base + imports->OriginalFirstThunk)
            : nullptr;
        auto* firstThunk = imports->FirstThunk
            ? reinterpret_cast<IMAGE_THUNK_DATA64*>(base + imports->FirstThunk)
            : nullptr;

        if (!firstThunk) continue;

        for (size_t i = 0; firstThunk[i].u1.Function != 0; ++i) {
            const char* importName = nullptr;
            if (originalThunk && !IMAGE_SNAP_BY_ORDINAL64(originalThunk[i].u1.Ordinal)) {
                auto* byName = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + originalThunk[i].u1.AddressOfData);
                importName = reinterpret_cast<const char*>(byName->Name);
            }
            if (!importName) continue;

            if (NameContains(importName, "?loadBankFile@System@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_System_LoadBankFile), reinterpret_cast<void**>(&g_origSystemLoadBankFile), "fmodstudio64.dll", importName, "System::loadBankFile");
            } else if (NameContains(importName, "?getEvent@System@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_System_GetEvent), reinterpret_cast<void**>(&g_origSystemGetEvent), "fmodstudio64.dll", importName, "System::getEvent");
            } else if (NameContains(importName, "?getBus@System@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_System_GetBus), reinterpret_cast<void**>(&g_origSystemGetBus), "fmodstudio64.dll", importName, "System::getBus");
            } else if (NameContains(importName, "?createInstance@EventDescription@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_EventDescription_CreateInstance), reinterpret_cast<void**>(&g_origEventDescriptionCreateInstance), "fmodstudio64.dll", importName, "EventDescription::createInstance");
            } else if (NameContains(importName, "?start@EventInstance@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_EventInstance_Start), reinterpret_cast<void**>(&g_origEventInstanceStart), "fmodstudio64.dll", importName, "EventInstance::start");
            } else if (NameContains(importName, "?setVolume@EventInstance@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_EventInstance_SetVolume), reinterpret_cast<void**>(&g_origEventInstanceSetVolume), "fmodstudio64.dll", importName, "EventInstance::setVolume");
            } else if (NameContains(importName, "?setParameterByName@EventInstance@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_EventInstance_SetParameterByName), reinterpret_cast<void**>(&g_origEventInstanceSetParameterByName), "fmodstudio64.dll", importName, "EventInstance::setParameterByName");
            } else if (NameContains(importName, "?getParameter@EventInstance@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_EventInstance_GetParameter), reinterpret_cast<void**>(&g_origEventInstanceGetParameter), "fmodstudio64.dll", importName, "EventInstance::getParameter");
            } else if (NameContains(importName, "?getDescription@EventInstance@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_EventInstance_GetDescription), reinterpret_cast<void**>(&g_origEventInstanceGetDescription), "fmodstudio64.dll", importName, "EventInstance::getDescription");
            } else if (NameContains(importName, "?setVolume@Bus@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_Bus_SetVolume), reinterpret_cast<void**>(&g_origBusSetVolume), "fmodstudio64.dll", importName, "Bus::setVolume");
            } else if (NameContains(importName, "?setMute@Bus@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_Bus_SetMute), reinterpret_cast<void**>(&g_origBusSetMute), "fmodstudio64.dll", importName, "Bus::setMute");
            }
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

static DWORD WINAPI WorkerThread(LPVOID) {
    g_logPath = GetTempLogPath();
    LogFmt("[FMOD] logger started. log=%S", g_logPath.c_str());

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
    }
    return TRUE;
}

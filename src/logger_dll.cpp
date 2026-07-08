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

// FMOD Studio parameter IDs are two 32-bit integers in the public SDK.
// This matches the ABI used by the C++ methods in FMOD Studio.
struct FMOD_STUDIO_PARAMETER_ID {
    uint32_t data1;
    uint32_t data2;
};

static std::mutex g_logMutex;
static std::wstring g_logPath;

static std::unordered_map<void*, std::string> g_descPaths;
static std::unordered_map<void*, std::string> g_instancePaths;
static std::unordered_map<void*, std::string> g_busPaths;
static std::unordered_map<void*, std::string> g_vcaPaths;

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
using FnSystemSetParameterByName = FMOD_RESULT(*)(void* self, const char* name, float value, bool ignoreSeekSpeed);
using FnSystemGetParameterByName = FMOD_RESULT(*)(void* self, const char* name, float* value, float* finalValue);
using FnSystemSetParameterByID = FMOD_RESULT(*)(void* self, FMOD_STUDIO_PARAMETER_ID id, float value, bool ignoreSeekSpeed);
using FnSystemGetParameterByID = FMOD_RESULT(*)(void* self, FMOD_STUDIO_PARAMETER_ID id, float* value, float* finalValue);

using FnEventDescriptionCreateInstance = FMOD_RESULT(*)(void* self, void** instance);
using FnEventDescriptionGetPath = FMOD_RESULT(*)(void* self, char* path, int capacity, int* retrieved);

using FnEventInstanceStart = FMOD_RESULT(*)(void* self);
using FnEventInstanceSetVolume = FMOD_RESULT(*)(void* self, float volume);
using FnEventInstanceSetParameterByName = FMOD_RESULT(*)(void* self, const char* name, float value, bool ignoreSeekSpeed);
using FnEventInstanceSetParameterByID = FMOD_RESULT(*)(void* self, FMOD_STUDIO_PARAMETER_ID id, float value, bool ignoreSeekSpeed);
using FnEventInstanceGetParameterByName = FMOD_RESULT(*)(void* self, const char* name, void** parameter);
using FnEventInstanceGetParameterByID = FMOD_RESULT(*)(void* self, FMOD_STUDIO_PARAMETER_ID id, float* value, float* finalValue);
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

static std::string ResolveCachedPath(void* obj, const std::unordered_map<void*, std::string>& cache) {
    auto it = cache.find(obj);
    if (it != cache.end() && !it->second.empty() && it->second != "<unknown-event>" && it->second != "<unknown-bus>" && it->second != "<unknown-vca>") {
        return it->second;
    }
    return {};
}

static std::string QueryEventDescriptionPath(void* self) {
    if (!self || !g_origEventDescriptionGetPath) return {};
    char path[1024] = {};
    int retrieved = 0;
    auto hr = g_origEventDescriptionGetPath(self, path, (int)sizeof(path), &retrieved);
    if (hr == 0 && path[0] != '\0') return path;
    return {};
}

static std::string QueryEventInstancePath(void* self) {
    if (!self || !g_origEventInstanceGetDescription) return {};
    void* desc = nullptr;
    auto hr = g_origEventInstanceGetDescription(self, &desc);
    if (hr != 0 || !desc) return {};
    auto path = ResolveCachedPath(desc, g_descPaths);
    if (!path.empty()) return path;
    return QueryEventDescriptionPath(desc);
}

static std::string QueryBusPath(void* self) {
    if (!self || !g_origBusGetPath) return {};
    char path[1024] = {};
    int retrieved = 0;
    auto hr = g_origBusGetPath(self, path, (int)sizeof(path), &retrieved);
    if (hr == 0 && path[0] != '\0') return path;
    return {};
}

static std::string QueryVcaPath(void* self) {
    if (!self || !g_origVcaGetPath) return {};
    char path[1024] = {};
    int retrieved = 0;
    auto hr = g_origVcaGetPath(self, path, (int)sizeof(path), &retrieved);
    if (hr == 0 && path[0] != '\0') return path;
    return {};
}

static void StorePath(std::unordered_map<void*, std::string>& cache, void* obj, const std::string& path, const char* fallback) {
    if (!obj) return;
    if (!path.empty()) {
        cache[obj] = path;
    } else if (cache.find(obj) == cache.end()) {
        cache[obj] = fallback ? fallback : "<unknown>";
    }
}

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

static FMOD_RESULT Hook_System_SetParameterByName(void* self, const char* name, float value, bool ignoreSeekSpeed) {
    LogFmt("[FMOD] System::setParameterByName self=%p name=%s value=%.6f ignoreSeekSpeed=%d",
           self, name ? name : "<null>", value, (int)ignoreSeekSpeed);
    return g_origSystemSetParameterByName(self, name, value, ignoreSeekSpeed);
}

static FMOD_RESULT Hook_System_GetParameterByName(void* self, const char* name, float* value, float* finalValue) {
    auto hr = g_origSystemGetParameterByName(self, name, value, finalValue);
    LogFmt("[FMOD] System::getParameterByName self=%p name=%s -> value=%s final=%s hr=%d",
           self,
           name ? name : "<null>",
           value ? std::to_string(*value).c_str() : "<null>",
           finalValue ? std::to_string(*finalValue).c_str() : "<null>",
           hr);
    return hr;
}

static FMOD_RESULT Hook_System_SetParameterByID(void* self, FMOD_STUDIO_PARAMETER_ID id, float value, bool ignoreSeekSpeed) {
    LogFmt("[FMOD] System::setParameterByID self=%p id={%u,%u} value=%.6f ignoreSeekSpeed=%d",
           self, id.data1, id.data2, value, (int)ignoreSeekSpeed);
    return g_origSystemSetParameterByID(self, id, value, ignoreSeekSpeed);
}

static FMOD_RESULT Hook_System_GetParameterByID(void* self, FMOD_STUDIO_PARAMETER_ID id, float* value, float* finalValue) {
    auto hr = g_origSystemGetParameterByID(self, id, value, finalValue);
    LogFmt("[FMOD] System::getParameterByID self=%p id={%u,%u} -> value=%s final=%s hr=%d",
           self,
           id.data1,
           id.data2,
           value ? std::to_string(*value).c_str() : "<null>",
           finalValue ? std::to_string(*finalValue).c_str() : "<null>",
           hr);
    return hr;
}

static FMOD_RESULT Hook_EventDescription_GetPath(void* self, char* path, int capacity, int* retrieved) {
    auto hr = g_origEventDescriptionGetPath(self, path, capacity, retrieved);
    const char* out = path ? path : "<null>";
    LogFmt("[FMOD] EventDescription::getPath desc=%p -> path=%s cap=%d retrieved=%d hr=%d",
           self,
           out,
           capacity,
           retrieved ? *retrieved : -1,
           hr);
    if (hr == 0 && path && path[0] != '\0') g_descPaths[self] = path;
    return hr;
}

static FMOD_RESULT Hook_EventDescription_CreateInstance(void* self, void** instance) {
    auto hr = g_origEventDescriptionCreateInstance(self, instance);
    void* obj = instance ? *instance : nullptr;
    std::string path = ResolveCachedPath(self, g_descPaths);
    if (path.empty()) {
        path = QueryEventDescriptionPath(self);
        if (!path.empty()) g_descPaths[self] = path;
    }
    LogFmt("[FMOD] EventDescription::createInstance desc=%p event=%s -> instance=%p hr=%d",
           self,
           path.empty() ? "<unknown-event>" : path.c_str(),
           obj,
           hr);
    if (obj) g_instancePaths[obj] = path.empty() ? std::string("<unknown-event>") : path;
    return hr;
}

static FMOD_RESULT Hook_EventInstance_Start(void* self) {
    std::string path = ResolveCachedPath(self, g_instancePaths);
    if (path.empty()) {
        path = QueryEventInstancePath(self);
        if (!path.empty()) g_instancePaths[self] = path;
    }
    LogFmt("[FMOD] EventInstance::start self=%p event=%s", self, path.empty() ? "<unknown-instance>" : path.c_str());
    return g_origEventInstanceStart(self);
}

static FMOD_RESULT Hook_EventInstance_SetVolume(void* self, float volume) {
    std::string path = ResolveCachedPath(self, g_instancePaths);
    if (path.empty()) {
        path = QueryEventInstancePath(self);
        if (!path.empty()) g_instancePaths[self] = path;
    }
    LogFmt("[FMOD] EventInstance::setVolume self=%p event=%s volume=%.6f", self, path.empty() ? "<unknown-instance>" : path.c_str(), volume);
    return g_origEventInstanceSetVolume(self, volume);
}

static FMOD_RESULT Hook_EventInstance_SetParameterByName(void* self, const char* name, float value, bool ignoreSeekSpeed) {
    std::string path = ResolveCachedPath(self, g_instancePaths);
    if (path.empty()) {
        path = QueryEventInstancePath(self);
        if (!path.empty()) g_instancePaths[self] = path;
    }
    LogFmt("[FMOD] EventInstance::setParameterByName self=%p event=%s name=%s value=%.6f ignoreSeekSpeed=%d",
           self,
           path.empty() ? "<unknown-instance>" : path.c_str(),
           name ? name : "<null>",
           value,
           (int)ignoreSeekSpeed);
    return g_origEventInstanceSetParameterByName(self, name, value, ignoreSeekSpeed);
}

static FMOD_RESULT Hook_EventInstance_SetParameterByID(void* self, FMOD_STUDIO_PARAMETER_ID id, float value, bool ignoreSeekSpeed) {
    std::string path = ResolveCachedPath(self, g_instancePaths);
    if (path.empty()) {
        path = QueryEventInstancePath(self);
        if (!path.empty()) g_instancePaths[self] = path;
    }
    LogFmt("[FMOD] EventInstance::setParameterByID self=%p event=%s id={%u,%u} value=%.6f ignoreSeekSpeed=%d",
           self,
           path.empty() ? "<unknown-instance>" : path.c_str(),
           id.data1,
           id.data2,
           value,
           (int)ignoreSeekSpeed);
    return g_origEventInstanceSetParameterByID(self, id, value, ignoreSeekSpeed);
}

static FMOD_RESULT Hook_EventInstance_GetParameterByName(void* self, const char* name, void** parameter) {
    auto hr = g_origEventInstanceGetParameterByName(self, name, parameter);
    std::string path = ResolveCachedPath(self, g_instancePaths);
    if (path.empty()) {
        path = QueryEventInstancePath(self);
        if (!path.empty()) g_instancePaths[self] = path;
    }
    LogFmt("[FMOD] EventInstance::getParameterByName self=%p event=%s name=%s -> param=%p hr=%d",
           self,
           path.empty() ? "<unknown-instance>" : path.c_str(),
           name ? name : "<null>",
           parameter ? *parameter : nullptr,
           hr);
    return hr;
}

static FMOD_RESULT Hook_EventInstance_GetParameterByID(void* self, FMOD_STUDIO_PARAMETER_ID id, float* value, float* finalValue) {
    auto hr = g_origEventInstanceGetParameterByID(self, id, value, finalValue);
    std::string path = ResolveCachedPath(self, g_instancePaths);
    if (path.empty()) {
        path = QueryEventInstancePath(self);
        if (!path.empty()) g_instancePaths[self] = path;
    }
    LogFmt("[FMOD] EventInstance::getParameterByID self=%p event=%s id={%u,%u} -> value=%s final=%s hr=%d",
           self,
           path.empty() ? "<unknown-instance>" : path.c_str(),
           id.data1,
           id.data2,
           value ? std::to_string(*value).c_str() : "<null>",
           finalValue ? std::to_string(*finalValue).c_str() : "<null>",
           hr);
    return hr;
}

static FMOD_RESULT Hook_EventInstance_GetDescription(void* self, void** desc) {
    auto hr = g_origEventInstanceGetDescription(self, desc);
    std::string path;
    if (desc && *desc) {
        path = ResolveCachedPath(*desc, g_descPaths);
        if (path.empty()) {
            path = QueryEventDescriptionPath(*desc);
            if (!path.empty()) g_descPaths[*desc] = path;
        }
        if (!path.empty()) g_instancePaths[self] = path;
    }
    LogFmt("[FMOD] EventInstance::getDescription self=%p -> desc=%p event=%s hr=%d",
           self,
           desc ? *desc : nullptr,
           path.empty() ? "<unknown-instance>" : path.c_str(),
           hr);
    return hr;
}

static FMOD_RESULT Hook_EventInstance_GetPath(void* self, char* path, int capacity, int* retrieved) {
    auto hr = g_origEventInstanceGetPath(self, path, capacity, retrieved);
    LogFmt("[FMOD] EventInstance::getPath self=%p -> path=%s cap=%d retrieved=%d hr=%d",
           self,
           path ? path : "<null>",
           capacity,
           retrieved ? *retrieved : -1,
           hr);
    if (hr == 0 && path && path[0] != '\0') g_instancePaths[self] = path;
    return hr;
}

static FMOD_RESULT Hook_Bus_SetVolume(void* self, float volume) {
    std::string path = ResolveCachedPath(self, g_busPaths);
    if (path.empty()) {
        path = QueryBusPath(self);
        if (!path.empty()) g_busPaths[self] = path;
    }
    LogFmt("[FMOD] Bus::setVolume self=%p bus=%s volume=%.6f", self, path.empty() ? "<unknown-bus>" : path.c_str(), volume);
    return g_origBusSetVolume(self, volume);
}

static FMOD_RESULT Hook_Bus_GetVolume(void* self, float* volume, float* finalVolume) {
    auto hr = g_origBusGetVolume(self, volume, finalVolume);
    std::string path = ResolveCachedPath(self, g_busPaths);
    if (path.empty()) {
        path = QueryBusPath(self);
        if (!path.empty()) g_busPaths[self] = path;
    }
    LogFmt("[FMOD] Bus::getVolume self=%p bus=%s -> volume=%s final=%s hr=%d",
           self,
           path.empty() ? "<unknown-bus>" : path.c_str(),
           volume ? std::to_string(*volume).c_str() : "<null>",
           finalVolume ? std::to_string(*finalVolume).c_str() : "<null>",
           hr);
    return hr;
}

static FMOD_RESULT Hook_Bus_SetMute(void* self, bool mute) {
    std::string path = ResolveCachedPath(self, g_busPaths);
    if (path.empty()) {
        path = QueryBusPath(self);
        if (!path.empty()) g_busPaths[self] = path;
    }
    LogFmt("[FMOD] Bus::setMute self=%p bus=%s mute=%d", self, path.empty() ? "<unknown-bus>" : path.c_str(), (int)mute);
    return g_origBusSetMute(self, mute);
}

static FMOD_RESULT Hook_Bus_GetMute(void* self, bool* mute) {
    auto hr = g_origBusGetMute(self, mute);
    std::string path = ResolveCachedPath(self, g_busPaths);
    if (path.empty()) {
        path = QueryBusPath(self);
        if (!path.empty()) g_busPaths[self] = path;
    }
    LogFmt("[FMOD] Bus::getMute self=%p bus=%s -> mute=%d hr=%d",
           self,
           path.empty() ? "<unknown-bus>" : path.c_str(),
           mute ? (int)(*mute) : -1,
           hr);
    return hr;
}

static FMOD_RESULT Hook_Bus_GetPath(void* self, char* path, int capacity, int* retrieved) {
    auto hr = g_origBusGetPath(self, path, capacity, retrieved);
    LogFmt("[FMOD] Bus::getPath self=%p -> path=%s cap=%d retrieved=%d hr=%d",
           self,
           path ? path : "<null>",
           capacity,
           retrieved ? *retrieved : -1,
           hr);
    if (hr == 0 && path && path[0] != '\0') g_busPaths[self] = path;
    return hr;
}

static FMOD_RESULT Hook_Vca_SetVolume(void* self, float volume) {
    std::string path = ResolveCachedPath(self, g_vcaPaths);
    if (path.empty()) {
        path = QueryVcaPath(self);
        if (!path.empty()) g_vcaPaths[self] = path;
    }
    LogFmt("[FMOD] VCA::setVolume self=%p vca=%s volume=%.6f", self, path.empty() ? "<unknown-vca>" : path.c_str(), volume);
    return g_origVcaSetVolume(self, volume);
}

static FMOD_RESULT Hook_Vca_GetVolume(void* self, float* volume, float* finalVolume) {
    auto hr = g_origVcaGetVolume(self, volume, finalVolume);
    std::string path = ResolveCachedPath(self, g_vcaPaths);
    if (path.empty()) {
        path = QueryVcaPath(self);
        if (!path.empty()) g_vcaPaths[self] = path;
    }
    LogFmt("[FMOD] VCA::getVolume self=%p vca=%s -> volume=%s final=%s hr=%d",
           self,
           path.empty() ? "<unknown-vca>" : path.c_str(),
           volume ? std::to_string(*volume).c_str() : "<null>",
           finalVolume ? std::to_string(*finalVolume).c_str() : "<null>",
           hr);
    return hr;
}

static FMOD_RESULT Hook_Vca_GetPath(void* self, char* path, int capacity, int* retrieved) {
    auto hr = g_origVcaGetPath(self, path, capacity, retrieved);
    LogFmt("[FMOD] VCA::getPath self=%p -> path=%s cap=%d retrieved=%d hr=%d",
           self,
           path ? path : "<null>",
           capacity,
           retrieved ? *retrieved : -1,
           hr);
    if (hr == 0 && path && path[0] != '\0') g_vcaPaths[self] = path;
    return hr;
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
            } else if (NameContains(importName, "?setParameterByName@System@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_System_SetParameterByName), reinterpret_cast<void**>(&g_origSystemSetParameterByName), "fmodstudio64.dll", importName, "System::setParameterByName");
            } else if (NameContains(importName, "?getParameterByName@System@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_System_GetParameterByName), reinterpret_cast<void**>(&g_origSystemGetParameterByName), "fmodstudio64.dll", importName, "System::getParameterByName");
            } else if (NameContains(importName, "?setParameterByID@System@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_System_SetParameterByID), reinterpret_cast<void**>(&g_origSystemSetParameterByID), "fmodstudio64.dll", importName, "System::setParameterByID");
            } else if (NameContains(importName, "?getParameterByID@System@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_System_GetParameterByID), reinterpret_cast<void**>(&g_origSystemGetParameterByID), "fmodstudio64.dll", importName, "System::getParameterByID");
            } else if (NameContains(importName, "?createInstance@EventDescription@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_EventDescription_CreateInstance), reinterpret_cast<void**>(&g_origEventDescriptionCreateInstance), "fmodstudio64.dll", importName, "EventDescription::createInstance");
            } else if (NameContains(importName, "?getPath@EventDescription@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_EventDescription_GetPath), reinterpret_cast<void**>(&g_origEventDescriptionGetPath), "fmodstudio64.dll", importName, "EventDescription::getPath");
            } else if (NameContains(importName, "?start@EventInstance@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_EventInstance_Start), reinterpret_cast<void**>(&g_origEventInstanceStart), "fmodstudio64.dll", importName, "EventInstance::start");
            } else if (NameContains(importName, "?setVolume@EventInstance@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_EventInstance_SetVolume), reinterpret_cast<void**>(&g_origEventInstanceSetVolume), "fmodstudio64.dll", importName, "EventInstance::setVolume");
            } else if (NameContains(importName, "?setParameterByName@EventInstance@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_EventInstance_SetParameterByName), reinterpret_cast<void**>(&g_origEventInstanceSetParameterByName), "fmodstudio64.dll", importName, "EventInstance::setParameterByName");
            } else if (NameContains(importName, "?setParameterByID@EventInstance@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_EventInstance_SetParameterByID), reinterpret_cast<void**>(&g_origEventInstanceSetParameterByID), "fmodstudio64.dll", importName, "EventInstance::setParameterByID");
            } else if (NameContains(importName, "?getParameter@EventInstance@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_EventInstance_GetParameterByName), reinterpret_cast<void**>(&g_origEventInstanceGetParameterByName), "fmodstudio64.dll", importName, "EventInstance::getParameter");
            } else if (NameContains(importName, "?getParameterByID@EventInstance@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_EventInstance_GetParameterByID), reinterpret_cast<void**>(&g_origEventInstanceGetParameterByID), "fmodstudio64.dll", importName, "EventInstance::getParameterByID");
            } else if (NameContains(importName, "?getDescription@EventInstance@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_EventInstance_GetDescription), reinterpret_cast<void**>(&g_origEventInstanceGetDescription), "fmodstudio64.dll", importName, "EventInstance::getDescription");
            } else if (NameContains(importName, "?getPath@EventInstance@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_EventInstance_GetPath), reinterpret_cast<void**>(&g_origEventInstanceGetPath), "fmodstudio64.dll", importName, "EventInstance::getPath");
            } else if (NameContains(importName, "?setVolume@Bus@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_Bus_SetVolume), reinterpret_cast<void**>(&g_origBusSetVolume), "fmodstudio64.dll", importName, "Bus::setVolume");
            } else if (NameContains(importName, "?getVolume@Bus@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_Bus_GetVolume), reinterpret_cast<void**>(&g_origBusGetVolume), "fmodstudio64.dll", importName, "Bus::getVolume");
            } else if (NameContains(importName, "?setMute@Bus@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_Bus_SetMute), reinterpret_cast<void**>(&g_origBusSetMute), "fmodstudio64.dll", importName, "Bus::setMute");
            } else if (NameContains(importName, "?getMute@Bus@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_Bus_GetMute), reinterpret_cast<void**>(&g_origBusGetMute), "fmodstudio64.dll", importName, "Bus::getMute");
            } else if (NameContains(importName, "?getPath@Bus@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_Bus_GetPath), reinterpret_cast<void**>(&g_origBusGetPath), "fmodstudio64.dll", importName, "Bus::getPath");
            } else if (NameContains(importName, "?setVolume@VCA@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_Vca_SetVolume), reinterpret_cast<void**>(&g_origVcaSetVolume), "fmodstudio64.dll", importName, "VCA::setVolume");
            } else if (NameContains(importName, "?getVolume@VCA@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_Vca_GetVolume), reinterpret_cast<void**>(&g_origVcaGetVolume), "fmodstudio64.dll", importName, "VCA::getVolume");
            } else if (NameContains(importName, "?getPath@VCA@Studio@FMOD")) {
                any |= PatchImportEntry(&firstThunk[i], reinterpret_cast<void*>(&Hook_Vca_GetPath), reinterpret_cast<void**>(&g_origVcaGetPath), "fmodstudio64.dll", importName, "VCA::getPath");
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

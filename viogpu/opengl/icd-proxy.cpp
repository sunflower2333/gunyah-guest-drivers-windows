// SPDX-License-Identifier: MIT
// Architecture-specific adapter for the genuine Mesa ICD. No rendering code.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <setupapi.h>
#include <GL/gl.h>
extern "C"
{
#include <gldrv.h>
}
#include <vulkan/vulkan_core.h>
#include <cstring>
#include <cstdlib>
#include <cwchar>
#include <viogpu_private_gl.h>
#include "provider-selection.h"

static INIT_ONCE modules_once = INIT_ONCE_STATIC_INIT;
static INIT_ONCE gallium_once = INIT_ONCE_STATIC_INIT;
static HMODULE turnip, gallium;

// The system Vulkan loader reaches this ICD from DWM's D3D adapter discovery.
// Those worker threads can have much less than 128 KiB of stack available.
// Preserve full Windows path capacity without putting two long-path buffers
// on the caller's stack or throwing a C++ allocation exception across the ICD.
struct ModulePaths
{
    wchar_t path[32768];
    wchar_t actual[32768];
};

struct ScopedModulePaths
{
    ModulePaths *value = static_cast<ModulePaths *>(HeapAlloc(GetProcessHeap(), 0, sizeof(ModulePaths)));
    ~ScopedModulePaths()
    {
        DWORD error = GetLastError();
        if (value)
        {
            HeapFree(GetProcessHeap(), 0, value);
        }
        SetLastError(error);
    }
};

static bool sibling_path(const wchar_t *name, wchar_t (&path)[32768])
{
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&modules_once),
                            &self))
    {
        return false;
    }
    DWORD length = GetModuleFileNameW(self, path, _countof(path));
    if (!length || length >= _countof(path))
    {
        return false;
    }
    wchar_t *slash = wcsrchr(path, L'\\');
    if (!slash)
    {
        return false;
    }
    slash[1] = 0;
    if (wcscat_s(path, name))
    {
        return false;
    }
    return true;
}

static HMODULE load_sibling(const wchar_t *name)
{
    ScopedModulePaths storage;
    if (!storage.value)
    {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    auto &path = storage.value->path;
    auto &actual = storage.value->actual;
    if (!sibling_path(name, path))
        return nullptr;
    DWORD length;
    // A full-path load can coexist with a different DLL of the same basename.
    // Reject an existing private module from a different driver package.
    HMODULE existing = GetModuleHandleW(name);
    if (existing)
    {
        length = GetModuleFileNameW(existing, actual, _countof(actual));
        if (!length || length >= _countof(actual) || _wcsicmp(path, actual))
        {
            SetLastError(ERROR_INVALID_DLL);
            return nullptr;
        }
    }
    HMODULE result = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!result)
    {
        return nullptr;
    }
    length = GetModuleFileNameW(result, actual, _countof(actual));
    if (!length || length >= _countof(actual) || _wcsicmp(path, actual))
    {
        FreeLibrary(result);
        SetLastError(ERROR_INVALID_DLL);
        return nullptr;
    }
    // Keep modules loaded for the lifetime of returned GL/Vulkan function pointers.
    return result;
}

static bool select_provider(OpenGLProvider &provider)
{
    provider = OpenGLProvider::Zink;
    ScopedModulePaths storage;
    if (!storage.value)
    {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return false;
    }
    if (!sibling_path(L"viogpuopengl.dll", storage.value->path))
        return false;
    // HKR in the display install section is the device's software/driver key.
    // Match this exact DriverStore package; never select another GPU's value.
    static const GUID display_class = {0x4d36e968, 0xe325, 0x11ce, {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18}};
    HDEVINFO devices = SetupDiGetClassDevsW(&display_class, nullptr, nullptr, DIGCF_PRESENT);
    if (devices == INVALID_HANDLE_VALUE)
        return false;
    DWORD failure = ERROR_SUCCESS;
    bool found = false;
    for (DWORD index = 0;; ++index)
    {
        SP_DEVINFO_DATA device = {};
        device.cbSize = sizeof(device);
        if (!SetupDiEnumDeviceInfo(devices, index, &device))
        {
            DWORD error = GetLastError();
            if (error != ERROR_NO_MORE_ITEMS)
                failure = error;
            break;
        }
        HKEY key = SetupDiOpenDevRegKey(devices, &device, DICS_FLAG_GLOBAL, 0, DIREG_DRV, KEY_QUERY_VALUE);
        if (key == INVALID_HANDLE_VALUE)
            continue;
        auto &registered = storage.value->actual;
        DWORD type = 0, bytes = sizeof(registered);
        LONG status = RegQueryValueExW(key, L"OpenGLDriverName", nullptr, &type,
                                      reinterpret_cast<BYTE *>(registered), &bytes);
        bool matches = false;
        if (status == ERROR_SUCCESS && type == REG_MULTI_SZ && bytes >= 2 * sizeof(wchar_t) &&
            bytes % sizeof(wchar_t) == 0 && !registered[bytes / sizeof(wchar_t) - 1] &&
            !registered[bytes / sizeof(wchar_t) - 2])
        {
            for (const wchar_t *entry = registered; *entry; entry += wcslen(entry) + 1)
                matches = matches || !_wcsicmp(entry, storage.value->path);
        }
        if (matches)
        {
            wchar_t value[64] = {};
            bytes = sizeof(value);
            status = RegQueryValueExW(key, L"OpenGLProvider", nullptr, &type,
                                     reinterpret_cast<BYTE *>(value), &bytes);
            OpenGLProvider current = OpenGLProvider::Zink;
            if (status != ERROR_FILE_NOT_FOUND &&
                (status != ERROR_SUCCESS || type != REG_SZ || bytes % sizeof(wchar_t) != 0 ||
                 !decode_provider(value, bytes / sizeof(wchar_t), current)))
                failure = ERROR_INVALID_DATA;
            else if (found && current != provider)
                failure = ERROR_INVALID_DATA;
            else
            {
                provider = current;
                found = true;
            }
        }
        RegCloseKey(key);
        if (failure)
            break;
    }
    SetupDiDestroyDeviceInfoList(devices);
    if (failure)
        SetLastError(failure);
    return failure == ERROR_SUCCESS;
}

static HMODULE load_provider(OpenGLProvider provider)
{
    HMODULE module = load_sibling(provider_dll(provider));
    if (!module)
        return nullptr;
    const char *identity = reinterpret_cast<const char *>(GetProcAddress(module, "viogpuOpenGLProviderIdentity"));
    const char *expected = provider == OpenGLProvider::Freedreno ? "droidvm-opengl:freedreno-wddm" : "droidvm-opengl:zink";
    if (!identity || strcmp(identity, expected))
    {
        FreeLibrary(module);
        SetLastError(ERROR_INVALID_DLL);
        return nullptr;
    }
    return module;
}

static BOOL CALLBACK initialize_modules(PINIT_ONCE, PVOID, PVOID *)
{
    turnip = load_sibling(VIOGPU_WIDE(VIOGPU_GL_VK_DLL));
    if (!turnip)
    {
        return FALSE;
    }
    return TRUE;
}

static BOOL CALLBACK initialize_gallium(PINIT_ONCE, PVOID, PVOID *)
{
    OpenGLProvider provider;
    if (!select_provider(provider))
        return FALSE;
    // Freedreno owns a direct Gallium/WDDM path. Loading Zink, a Vulkan ICD or
    // the private Vulkan loader here would silently change the chosen backend.
    if (provider == OpenGLProvider::Freedreno)
    {
        gallium = load_provider(provider);
        return gallium != nullptr;
    }
    if (!InitOnceExecuteOnce(&modules_once, initialize_modules, nullptr, nullptr))
    {
        return FALSE;
    }
    // Direct Vulkan clients already own their loader. Only the GL path needs
    // to preload the loader used by Zink; do not constrain Vulkan negotiation
    // to the sidecar loader's location.
    HMODULE loader = load_sibling(VIOGPU_WIDE(VIOGPU_GL_LOADER_DLL));
    if (!loader)
    {
        return FALSE;
    }
    gallium = load_provider(provider);
    // Older signed packages contain only viogpu_gl_<arch>.dll. Preserve their
    // default Zink path only when the canonical provider itself is absent.
    if (!gallium && GetLastError() == ERROR_MOD_NOT_FOUND)
    {
        ScopedModulePaths storage;
        if (storage.value && sibling_path(provider_dll(provider), storage.value->path) &&
            GetFileAttributesW(storage.value->path) == INVALID_FILE_ATTRIBUTES &&
            GetLastError() == ERROR_FILE_NOT_FOUND)
            gallium = load_sibling(VIOGPU_WIDE(VIOGPU_GL_DLL));
    }
    if (!gallium)
    {
        FreeLibrary(loader);
    }
    return gallium != nullptr;
}

template <typename T> static T gl_entry(const char *name)
{
    if (!InitOnceExecuteOnce(&gallium_once, initialize_gallium, nullptr, nullptr))
    {
        return nullptr;
    }
    FARPROC symbol = GetProcAddress(gallium, name);
    T result;
    static_assert(sizeof(result) == sizeof(symbol), "function pointer ABI");
    std::memcpy(&result, &symbol, sizeof(result));
    return result;
}

// Types come directly from the pinned Mesa gldrv.h, including ULONG DHGLRC
// (which is deliberately not pointer-sized) and the SetProcTable callback.
#define GL_FORWARD(result, name, args, call, failure)                                                                  \
    extern "C" result APIENTRY name args                                                                               \
    {                                                                                                                  \
        auto entry = gl_entry<decltype(&name)>(#name);                                                                 \
        return entry ? entry call : failure;                                                                           \
    }
GL_FORWARD(BOOL, DrvCopyContext, (DHGLRC a, DHGLRC b, UINT c), (a, b, c), FALSE)
GL_FORWARD(DHGLRC, DrvCreateContext, (HDC a), (a), 0)
GL_FORWARD(DHGLRC, DrvCreateLayerContext, (HDC a, int b), (a, b), 0)
GL_FORWARD(BOOL, DrvDeleteContext, (DHGLRC a), (a), FALSE)
GL_FORWARD(BOOL, DrvDescribeLayerPlane, (HDC a, INT b, INT c, UINT d, LPLAYERPLANEDESCRIPTOR e), (a, b, c, d, e), FALSE)
GL_FORWARD(LONG, DrvDescribePixelFormat, (HDC a, INT b, ULONG c, PIXELFORMATDESCRIPTOR *d), (a, b, c, d), 0)
GL_FORWARD(INT, DrvGetLayerPaletteEntries, (HDC a, INT b, INT c, INT d, COLORREF *e), (a, b, c, d, e), 0)
GL_FORWARD(PROC, DrvGetProcAddress, (LPCSTR a), (a), nullptr)
GL_FORWARD(BOOL, DrvPresentBuffers, (HDC a, LPPRESENTBUFFERS b), (a, b), FALSE)
GL_FORWARD(BOOL, DrvRealizeLayerPalette, (HDC a, INT b, BOOL c), (a, b, c), FALSE)
GL_FORWARD(BOOL, DrvReleaseContext, (DHGLRC a), (a), FALSE)
extern "C" VOID APIENTRY DrvSetCallbackProcs(INT a, PROC *b)
{
    auto entry = gl_entry<decltype(&DrvSetCallbackProcs)>("DrvSetCallbackProcs");
    if (entry)
    {
        entry(a, b);
    }
}
GL_FORWARD(PGLCLTPROCTABLE, DrvSetContext, (HDC a, DHGLRC b, PFN_SETPROCTABLE c), (a, b, c), nullptr)
GL_FORWARD(INT, DrvSetLayerPaletteEntries, (HDC a, INT b, INT c, INT d, const COLORREF *e), (a, b, c, d, e), 0)
GL_FORWARD(BOOL, DrvSetPixelFormat, (HDC a, LONG b), (a, b), FALSE)
GL_FORWARD(BOOL, DrvShareLists, (DHGLRC a, DHGLRC b), (a, b), FALSE)
GL_FORWARD(BOOL, DrvSwapBuffers, (HDC a), (a), FALSE)
GL_FORWARD(BOOL, DrvSwapLayerBuffers, (HDC a, UINT b), (a, b), FALSE)
GL_FORWARD(BOOL, DrvValidateVersion, (ULONG a), (a), FALSE)

template <typename T> static T vk_entry(const char *name)
{
    if (!InitOnceExecuteOnce(&modules_once, initialize_modules, nullptr, nullptr))
    {
        return nullptr;
    }
    FARPROC symbol = GetProcAddress(turnip, name);
    T result;
    static_assert(sizeof(result) == sizeof(symbol), "function pointer ABI");
    std::memcpy(&result, &symbol, sizeof(result));
    return result;
}
extern "C" VkResult VKAPI_CALL vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *version)
{
    auto entry = vk_entry<decltype(&vk_icdNegotiateLoaderICDInterfaceVersion)>("vk_"
                                                                               "icdNegotiateLoaderICDInterfaceVersion");
    return entry ? entry(version) : VK_ERROR_INITIALIZATION_FAILED;
}
extern "C" PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *name)
{
    auto entry = vk_entry<decltype(&vk_icdGetInstanceProcAddr)>("vk_icdGetInstanceProcAddr");
    return entry ? entry(instance, name) : nullptr;
}
extern "C" PFN_vkVoidFunction VKAPI_CALL vk_icdGetPhysicalDeviceProcAddr(VkInstance instance, const char *name)
{
    auto entry = vk_entry<decltype(&vk_icdGetPhysicalDeviceProcAddr)>("vk_icdGetPhysicalDeviceProcAddr");
    return entry ? entry(instance, name) : nullptr;
}

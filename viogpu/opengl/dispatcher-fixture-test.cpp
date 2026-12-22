// SPDX-License-Identifier: MIT
// Real Windows registry/loading calls with an isolated HKCU adapter fixture.
// Only SetupAPI discovery is substituted; no display adapter is accessed.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <setupapi.h>
#include <cassert>
#include <cstdio>
#include <cwchar>

static HKEY fixture_keys[2];
static DWORD fixture_count;
static HDEVINFO fixture_devices(const GUID *, PCWSTR, HWND, DWORD)
{
    return reinterpret_cast<HDEVINFO>(1);
}
static BOOL fixture_enum(HDEVINFO, DWORD index, SP_DEVINFO_DATA *device)
{
    if (index >= fixture_count)
    {
        SetLastError(ERROR_NO_MORE_ITEMS);
        return FALSE;
    }
    device->Reserved = index;
    return TRUE;
}
static HKEY fixture_key(HDEVINFO, SP_DEVINFO_DATA *device, DWORD, DWORD, DWORD, REGSAM)
{
    HKEY result = nullptr;
    LONG status = RegOpenKeyExW(fixture_keys[device->Reserved], L"", 0, KEY_QUERY_VALUE, &result);
    return status == ERROR_SUCCESS ? result : reinterpret_cast<HKEY>(INVALID_HANDLE_VALUE);
}
static BOOL fixture_destroy(HDEVINFO)
{
    return TRUE;
}
#define SetupDiGetClassDevsW fixture_devices
#define SetupDiEnumDeviceInfo fixture_enum
#define SetupDiOpenDevRegKey fixture_key
#define SetupDiDestroyDeviceInfoList fixture_destroy
#include "icd-proxy.cpp"

int main()
{
    wchar_t key_path[128] = {};
    LARGE_INTEGER nonce;
    assert(QueryPerformanceCounter(&nonce));
    swprintf_s(key_path, L"Software\\DroidVM-OpenGL-Fixture-%lu-%llu", GetCurrentProcessId(),
               static_cast<unsigned long long>(nonce.QuadPart));
    HKEY root = nullptr;
    assert(RegCreateKeyExW(HKEY_CURRENT_USER, key_path, 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &root, nullptr) == ERROR_SUCCESS);
    assert(RegCreateKeyExW(root, L"one", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &fixture_keys[0], nullptr) == ERROR_SUCCESS);
    assert(RegCreateKeyExW(root, L"two", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &fixture_keys[1], nullptr) == ERROR_SUCCESS);
    wchar_t path[32768] = {};
    assert(sibling_path(L"viogpuopengl.dll", path));
    path[wcslen(path) + 1] = 0;
    DWORD path_bytes = static_cast<DWORD>((wcslen(path) + 2) * sizeof(wchar_t));
    for (HKEY key : fixture_keys)
        assert(RegSetValueExW(key, L"OpenGLDriverName", 0, REG_MULTI_SZ, reinterpret_cast<const BYTE *>(path), path_bytes) == ERROR_SUCCESS);
    auto set = [](HKEY key, DWORD type, const wchar_t *value, DWORD bytes) {
        assert(RegSetValueExW(key, L"OpenGLProvider", 0, type, reinterpret_cast<const BYTE *>(value), bytes) == ERROR_SUCCESS);
    };
    auto expect = [](bool valid, OpenGLProvider expected) {
        static unsigned int check = 0;
        ++check;
        OpenGLProvider actual = OpenGLProvider::Freedreno;
        bool result = select_provider(actual);
        if (result != valid || (valid && actual != expected))
            std::fprintf(stderr, "registry check %u valid=%u actual=%u expected=%u Win32=%lu\n", check,
                         static_cast<unsigned int>(result), static_cast<unsigned int>(actual),
                         static_cast<unsigned int>(expected), GetLastError());
        assert(result == valid);
        if (valid)
            assert(actual == expected);
        else
            assert(GetLastError() == ERROR_INVALID_DATA);
    };
    fixture_count = 1;
    expect(true, OpenGLProvider::Zink); // missing value: old package
    const wchar_t fd[] = L"opengl_fd.dll";
    const wchar_t zink[] = L"OPENGL_ZINK.DLL";
    set(fixture_keys[0], REG_SZ, fd, sizeof(fd));
    expect(true, OpenGLProvider::Freedreno);
    set(fixture_keys[0], REG_SZ, zink, sizeof(zink));
    expect(true, OpenGLProvider::Zink);
    set(fixture_keys[0], REG_MULTI_SZ, fd, sizeof(fd));
    expect(false, OpenGLProvider::Zink);
    set(fixture_keys[0], REG_SZ, fd, sizeof(fd) - sizeof(wchar_t));
    // Some registry implementations append a terminator during SetValueEx.
    // Inspect what was stored; malformed buffers are also tested directly by
    // provider-selection-test.cpp, without registry write normalization.
    wchar_t readback[64] = {};
    DWORD read_type = 0, read_bytes = sizeof(readback);
    assert(RegQueryValueExW(fixture_keys[0], L"OpenGLProvider", nullptr, &read_type,
                            reinterpret_cast<BYTE *>(readback), &read_bytes) == ERROR_SUCCESS);
    expect(read_bytes == sizeof(fd) && !readback[_countof(fd) - 1], OpenGLProvider::Freedreno);
    const wchar_t extra[] = L"opengl_fd.dll\0";
    set(fixture_keys[0], REG_SZ, extra, sizeof(extra));
    expect(false, OpenGLProvider::Zink);
    const wchar_t other[] = L"C:\\other\\opengl_fd.dll";
    set(fixture_keys[0], REG_SZ, other, sizeof(other));
    expect(false, OpenGLProvider::Zink);
    set(fixture_keys[0], REG_SZ, fd, sizeof(fd));
    fixture_count = 2; // second matching device defaults to Zink
    expect(false, OpenGLProvider::Zink);
    set(fixture_keys[1], REG_SZ, fd, sizeof(fd));
    expect(true, OpenGLProvider::Freedreno);
    const wchar_t unrelated[] = L"C:\\other\\viogpuopengl.dll\0";
    assert(RegSetValueExW(fixture_keys[0], L"OpenGLDriverName", 0, REG_MULTI_SZ,
                          reinterpret_cast<const BYTE *>(unrelated), sizeof(unrelated)) == ERROR_SUCCESS);
    set(fixture_keys[0], REG_SZ, zink, sizeof(zink));
    expect(true, OpenGLProvider::Freedreno); // unrelated package ignored
    fixture_count = 0;
    expect(true, OpenGLProvider::Zink); // unregistered build/load probe
    for (HKEY key : fixture_keys)
        RegCloseKey(key);
    RegCloseKey(root);
    assert(RegDeleteTreeW(HKEY_CURRENT_USER, key_path) == ERROR_SUCCESS);
    std::puts("PASS actual registry typing, canonical names, package matching, missing-value compatibility and conflicting-device controls");
}

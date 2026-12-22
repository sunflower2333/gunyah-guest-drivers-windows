// SPDX-License-Identifier: MIT
// The load modes never create a context. The system modes use Microsoft's runtime.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <GL/gl.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cwchar>
#include <vulkan/vulkan_core.h>
#include <viogpu_private_gl.h>
#include "provider-selection.h"

static int error(const char *what)
{
    std::fprintf(stderr, "FAIL %s Win32=%lu\n", what, GetLastError());
    const wchar_t *names[] = {L"viogpuopengl.dll",
                              L"viogpuopengl_arm64.dll",
                              L"viogpuopengl_x64.dll",
                              L"viogpuopengl_x86.dll",
                              VIOGPU_WIDE(VIOGPU_GL_DLL),
                              provider_dll(OpenGLProvider::Zink),
                              provider_dll(OpenGLProvider::Freedreno),
                              VIOGPU_WIDE(VIOGPU_GL_LOADER_DLL),
                              VIOGPU_WIDE(VIOGPU_GL_VK_DLL)};
    for (const wchar_t *name : names)
    {
        HMODULE module = GetModuleHandleW(name);
        wchar_t path[32768];
        if (module && GetModuleFileNameW(module, path, _countof(path)))
        {
            std::fwprintf(stderr, L"MODULE %ls=%ls\n", name, path);
        }
        else
        {
            std::fwprintf(stderr, L"MODULE %ls=not loaded\n", name);
        }
    }
    return 1;
}
int wmain(int argc, wchar_t **argv)
{
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    if (argc != 3 && !(argc == 4 && !wcscmp(argv[1], L"--load-foreign")))
    {
        return error("usage: system-probe --load-only|--load-freedreno|--load-default|--system|--system-freedreno <absolute package opengl directory>");
    }
    wchar_t path[32768];
    const DWORD length = GetFullPathNameW(argv[2], _countof(path), path, nullptr);
    if (!length || length >= _countof(path))
    {
        return error("package path");
    }
    if (wcscat_s(path, L"\\"))
    {
        return error("path length");
    }
#if defined(_M_IX86)
    const wchar_t *icd = L"viogpuopengl_x86.dll";
    const wchar_t *arch = L"x86";
#elif defined(_M_ARM64)
    const wchar_t *icd = L"viogpuopengl.dll";
    const wchar_t *arch = L"arm64";
#else
    const wchar_t *icd = L"viogpuopengl.dll";
    const wchar_t *arch = L"x64";
#endif
    if (argc == 4 && !LoadLibraryExW(argv[3], nullptr, LOAD_WITH_ALTERED_SEARCH_PATH))
    {
        error("preload foreign module control");
        return 2;
    }
    const bool requireFreedreno = !wcscmp(argv[1], L"--load-freedreno");
    bool freedreno = requireFreedreno || !wcscmp(argv[1], L"--system-freedreno");
    if (requireFreedreno || !wcscmp(argv[1], L"--load-only") || !wcscmp(argv[1], L"--load-default") || !wcscmp(argv[1], L"--load-foreign"))
    {
        if (wcscat_s(path, icd))
        {
            return error("ICD path length");
        }
        HMODULE module = !wcscmp(argv[1], L"--load-default") ? LoadLibraryW(path)
                                                             : LoadLibraryExW(path,
                                                                              nullptr,
                                                                              LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!module)
        {
            return error("load system ICD proxy");
        }
        FARPROC symbol = GetProcAddress(module, "DrvValidateVersion");
        BOOL(WINAPI * validate)(ULONG) = nullptr;
        static_assert(sizeof(validate) == sizeof(symbol), "ABI");
        std::memcpy(&validate, &symbol, sizeof(validate));
        if (!validate || !validate(1))
        {
            return error("real DrvValidateVersion");
        }
        // DrvValidateVersion initializes the production dispatcher's actual
        // HKR selection. Observe that loaded architecture provider instead of
        // assuming Zink. The final check below verifies its exact sibling path.
        const bool loadedFreedreno = GetModuleHandleW(provider_dll(OpenGLProvider::Freedreno)) != nullptr;
        const bool loadedZink = GetModuleHandleW(provider_dll(OpenGLProvider::Zink)) != nullptr;
        OpenGLProvider selected;
        if (!loaded_provider(loadedFreedreno, loadedZink, requireFreedreno, selected))
        {
            return error("unambiguous selected OpenGL provider");
        }
        freedreno = selected == OpenGLProvider::Freedreno;
        std::printf("OPENGL_PROVIDER=%s\n", freedreno ? "opengl_fd.dll" : "opengl_zink.dll");
        VkResult(VKAPI_PTR * negotiate)(uint32_t *) = nullptr;
        symbol = GetProcAddress(module, "vk_icdNegotiateLoaderICDInterfaceVersion");
        std::memcpy(&negotiate, &symbol, sizeof(negotiate));
        uint32_t version = 7;
        if (!negotiate || negotiate(&version) != VK_SUCCESS || version < 1 || version > 7)
        {
            return error("real Vulkan ICD interface negotiation");
        }
        std::printf("VULKAN_ICD_INTERFACE=%u\n", version);
        PFN_vkGetInstanceProcAddr getInstanceProcAddr = nullptr;
        symbol = GetProcAddress(module, "vk_icdGetInstanceProcAddr");
        std::memcpy(&getInstanceProcAddr, &symbol, sizeof(getInstanceProcAddr));
        if (!getInstanceProcAddr || !getInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance") ||
            !getInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties"))
        {
            return error("real Vulkan ICD global entry-point discovery");
        }
        if (!GetProcAddress(module, "vk_icdGetPhysicalDeviceProcAddr"))
        {
            return error("Vulkan ICD physical-device entry-point export");
        }
        std::printf("VULKAN_ICD_GLOBAL_ENTRYPOINTS=PASS (no instance or device created)\n");
    }
    else if (freedreno || !wcscmp(argv[1], L"--system"))
    {
        // The import table references Windows opengl32.dll, never Mesa's app-local wrapper.
        HMODULE runtime = GetModuleHandleW(L"opengl32.dll");
        wchar_t actual[32768], expected[32768];
        if (!runtime || !GetModuleFileNameW(runtime, actual, _countof(actual)) ||
            !GetSystemDirectoryW(expected, _countof(expected)) || wcscat_s(expected, L"\\opengl32.dll") ||
            _wcsicmp(actual, expected))
        {
            return error("Microsoft system OpenGL runtime identity");
        }
        std::wprintf(L"SYSTEM_OPENGL=%ls\n", actual);
        WNDCLASSW wc = {};
        wc.style = CS_OWNDC;
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"VioGpuSystemIcdProbe";
        if (!RegisterClassW(&wc))
        {
            return error("window class");
        }
        HWND window = CreateWindowW(wc.lpszClassName,
                                    L"System ICD probe",
                                    WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                    0,
                                    0,
                                    160,
                                    160,
                                    nullptr,
                                    nullptr,
                                    wc.hInstance,
                                    nullptr);
        HDC dc = GetDC(window);
        PIXELFORMATDESCRIPTOR format = {};
        format.nSize = sizeof(format);
        format.nVersion = 1;
        format.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
        format.iPixelType = PFD_TYPE_RGBA;
        format.cColorBits = 32;
        int index = ChoosePixelFormat(dc, &format);
        PIXELFORMATDESCRIPTOR selected = {};
        if (index && DescribePixelFormat(dc, index, sizeof(selected), &selected))
        {
            std::printf("PIXEL_FORMAT=%d FLAGS=0x%08lx\n", index, selected.dwFlags);
        }
        if (!index || !SetPixelFormat(dc, index, &format))
        {
            return error("system pixel format");
        }
        HGLRC context = wglCreateContext(dc);
        if (!context || !wglMakeCurrent(dc, context))
        {
            return error("system WGL context");
        }
        const char *renderer = reinterpret_cast<const char *>(glGetString(GL_RENDERER));
        std::printf("GL_RENDERER=%s\n", renderer ? renderer : "null");
        const char *vendor = reinterpret_cast<const char *>(glGetString(GL_VENDOR));
        const bool hardware = renderer && (freedreno
            ? vendor && !std::strcmp(vendor, "freedreno") && std::strstr(renderer, "Adreno")
            : std::strstr(renderer, "zink") && std::strstr(renderer, "TURNIP"));
        if (!hardware)
        {
            return error("accelerated renderer");
        }
        glViewport(0, 0, 64, 64);
        glClearColor(0, 0, 1, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glColor3f(1, 0, 0);
        glBegin(GL_TRIANGLES);
        glVertex2f(-1, -1);
        glVertex2f(1, -1);
        glVertex2f(0, 1);
        glEnd();
        glFinish();
        GLubyte pixel[4] = {};
        glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
        GLenum status = glGetError();
        std::printf("RGBA=%u,%u,%u,%u GL_ERROR=%u\n", pixel[0], pixel[1], pixel[2], pixel[3], status);
        if (status || pixel[0] < 240 || pixel[1] > 15 || pixel[2] > 15 || !SwapBuffers(dc))
        {
            return error("system raster/present");
        }
        wglMakeCurrent(nullptr, nullptr);
        wglDeleteContext(context);
        ReleaseDC(window, dc);
        DestroyWindow(window);
    }
    else
    {
        return error("unknown mode");
    }
    const auto provider = freedreno ? OpenGLProvider::Freedreno : OpenGLProvider::Zink;
    const wchar_t *name = provider_dll(provider);
    wchar_t actual[32768], expected[32768];
    const DWORD expectedLength = GetFullPathNameW(argv[2], _countof(expected), expected, nullptr);
    if (!expectedLength || expectedLength >= _countof(expected) || wcscat_s(expected, L"\\"))
    {
        return error("package path for Mesa ICD");
    }
    const size_t leaf = std::wcslen(expected);
    if (wcscat_s(expected, name))
    {
        return error("Mesa ICD path length");
    }
    if (!freedreno && GetFileAttributesW(expected) == INVALID_FILE_ATTRIBUTES &&
        GetLastError() == ERROR_FILE_NOT_FOUND)
    {
        name = VIOGPU_WIDE(VIOGPU_GL_DLL);
        expected[leaf] = L'\0';
        if (wcscat_s(expected, name))
            return error("legacy Mesa ICD path length");
    }
    HMODULE gallium = GetModuleHandleW(name);
    if (!gallium ||
        !GetModuleFileNameW(gallium, actual, _countof(actual)) || _wcsicmp(actual, expected))
    {
        return error("actual architecture Mesa ICD path");
    }
    std::wprintf(L"MESA_ICD=%ls\nPASS %ls architecture=%ls\n", actual, argv[1], arch);
    return 0;
}

// SPDX-License-Identifier: MIT
// Host-side policy tests; Windows registry and loading ABI are separate gates.
#include "provider-selection.h"
#include <cassert>
#include <cwchar>

int main()
{
    const bool states[] = {false, true};
    for (bool fd : states)
        for (bool zink_loaded : states)
            for (bool require_fd : states)
            {
                OpenGLProvider actual = OpenGLProvider::Zink;
                const bool valid = loaded_provider(fd, zink_loaded, require_fd, actual);
                assert(valid == (!(fd && zink_loaded) && (!require_fd || fd)));
                if (valid)
                    assert(actual == (fd ? OpenGLProvider::Freedreno : OpenGLProvider::Zink));
            }
    OpenGLProvider selected = OpenGLProvider::Zink;
    const wchar_t fd[] = L"opengl_fd.dll";
    assert(decode_provider(fd, sizeof(fd) / sizeof(*fd), selected));
    assert(selected == OpenGLProvider::Freedreno);
    const wchar_t zink[] = L"OPENGL_ZINK.DLL";
    assert(decode_provider(zink, sizeof(zink) / sizeof(*zink), selected));
    assert(selected == OpenGLProvider::Zink);
    const wchar_t *invalid[] = {L"", L"opengl_fd.dll ", L"opengl_fd_x64.dll", L".\\opengl_fd.dll",
                                L"C:\\other\\opengl_fd.dll", L"opengl32.dll", L"opengl_sw.dll"};
    for (const wchar_t *value : invalid)
        assert(!decode_provider(value, wcslen(value) + 1, selected));
    assert(!decode_provider(fd, 0, selected));
    assert(!decode_provider(fd, wcslen(fd), selected));
    const wchar_t multiple[] = L"opengl_fd.dll\0opengl_zink.dll";
    assert(!decode_provider(multiple, sizeof(multiple) / sizeof(*multiple), selected));
#if defined(_M_ARM64EC) || defined(_M_AMD64) || defined(_M_X64)
    assert(!wcscmp(provider_dll(OpenGLProvider::Freedreno), L"opengl_fd_x64.dll"));
    assert(!wcscmp(provider_dll(OpenGLProvider::Zink), L"opengl_zink_x64.dll"));
#elif defined(_M_IX86)
    assert(!wcscmp(provider_dll(OpenGLProvider::Freedreno), L"opengl_fd_x86.dll"));
    assert(!wcscmp(provider_dll(OpenGLProvider::Zink), L"opengl_zink_x86.dll"));
#else
    assert(!wcscmp(provider_dll(OpenGLProvider::Freedreno), L"opengl_fd.dll"));
    assert(!wcscmp(provider_dll(OpenGLProvider::Zink), L"opengl_zink.dll"));
#endif
}

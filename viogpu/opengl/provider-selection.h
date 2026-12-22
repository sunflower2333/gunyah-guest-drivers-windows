// SPDX-License-Identifier: MIT
#pragma once
#include <cstddef>

enum class OpenGLProvider
{
    Zink,
    Freedreno,
};

inline bool loaded_provider(bool freedreno, bool zink, bool require_freedreno, OpenGLProvider &provider)
{
    if ((freedreno && zink) || (require_freedreno && !freedreno))
        return false;
    provider = freedreno ? OpenGLProvider::Freedreno : OpenGLProvider::Zink;
    return true; // Neither canonical module may mean the legacy Zink DLL.
}

// The registry stores one canonical name for every process architecture.
// Accept only complete REG_SZ data, never a path or an arbitrary DLL name.
inline bool decode_provider(const wchar_t *value, std::size_t characters, OpenGLProvider &provider)
{
    const wchar_t *names[] = {L"opengl_zink.dll", L"opengl_fd.dll"};
    for (unsigned int index = 0; index < 2; ++index)
    {
        std::size_t at = 0;
        for (; at < characters && value[at] && names[index][at]; ++at)
        {
            wchar_t letter = value[at];
            if (letter >= L'A' && letter <= L'Z')
                letter += L'a' - L'A';
            if (letter != names[index][at])
                break;
        }
        if (at + 1 == characters && !value[at] && !names[index][at])
        {
            provider = index ? OpenGLProvider::Freedreno : OpenGLProvider::Zink;
            return true;
        }
    }
    return false;
}

inline const wchar_t *provider_dll(OpenGLProvider provider)
{
#if defined(_M_ARM64EC) || defined(_M_AMD64) || defined(_M_X64)
    return provider == OpenGLProvider::Freedreno ? L"opengl_fd_x64.dll" : L"opengl_zink_x64.dll";
#elif defined(_M_IX86)
    return provider == OpenGLProvider::Freedreno ? L"opengl_fd_x86.dll" : L"opengl_zink_x86.dll";
#elif defined(_M_ARM64)
    return provider == OpenGLProvider::Freedreno ? L"opengl_fd.dll" : L"opengl_zink.dll";
#else
#error Unsupported OpenGL provider architecture
#endif
}

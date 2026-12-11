# AIO Graphics Test x86 D3D8 bridge

The original x86 AIO Graphics Test 2.0.1 can use a private D3D8-to-D3D9 assembly. The bridge uses the installed Windows D3D9 runtime and the registered DroidVM DXVK UMD.

Apply d3d8to9-handles.patch to d3d8to9 at commit 255338f698c8270b537f0a91a13f795f4f988250. The patch stores shader and state block handles in tables and preserves the DWORD ABI. [d3d8to9 source](https://github.com/crosire/d3d8to9/tree/255338f698c8270b537f0a91a13f795f4f988250) · [BSD 2-Clause license](https://github.com/crosire/d3d8to9/blob/255338f698c8270b537f0a91a13f795f4f988250/LICENSE.md)

Build with LLVM-MinGW and CMake from the patched source directory.

    cmake -S . -B build-x86 -G Ninja \
      -DCMAKE_SYSTEM_NAME=Windows \
      -DCMAKE_CXX_COMPILER=i686-w64-mingw32-clang++ \
      -DCMAKE_RC_COMPILER=i686-w64-mingw32-windres \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_SHARED_LINKER_FLAGS=-static
    cmake --build build-x86

Copy d3d8.dll to Windows and run the installer with the path to the original x86 AIO executable.

    .\Install-AioD3D8Bridge.ps1 -Executable "$env:USERPROFILE\Desktop\AIO-Graphics-Test-32bit.exe" -BridgeDll .\d3d8.dll

To remove the bridge, close AIO, remove the .exe.manifest and the DroidVM.AIO.D3D8Bridge.x86 directory beside the executable, and update the executable's last-write timestamp to invalidate the activation context cache.

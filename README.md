# TibArchive-WCX

A read-only packer plugin for Total Commander x64 on Windows. Open supported legacy Acronis `.tib` disk backups and browse the NTFS volumes as `Partition 1`, `Partition 2`, and so on. The plugin reads the archive directly, without mounting a drive or converting the image.

## Install

1. Extract `TibArchive.wcx64` from the release ZIP into a permanent folder.
2. In Total Commander x64, open **Configuration → Options → Packer → Configure packer extension WCXs**.
3. Enter `tib` as the extension, select **New type**, and choose `TibArchive.wcx64`.
4. Select a supported archive and press **Ctrl+Page Down**. Use **F5** to copy files out.

## Compatibility

This experimental build supports legacy TIB images with the block-map and NTFS layouts implemented in `tib.hpp`. Other TIB layouts, TIBX, and encrypted backups are outside the supported scope. No Acronis software, Python, or ImDisk is needed at runtime.

## Build

Use an x64 MSVC toolchain with C++20 support and CMake 3.20 or newer. Supply zlib 1.3.1 and The Sleuth Kit 4.15.0 headers and static libraries built with the same static MSVC runtime.

```powershell
cmake -S . -B build -A x64 -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded "-DZLIB_INCLUDE_DIR=<path>" "-DZLIB_LIBRARY_RELEASE=<path-to-zlibstatic.lib>" "-DTSK_INCLUDE_DIR=<path-containing-tsk-directory>" "-DTSK_LIBRARY=<path-to-libtsk.lib>"
cmake --build build --config Release
```

The plugin is written to `build/Release/TibArchive.wcx64`.

## Third-party components

- [The Sleuth Kit 4.15.0](https://github.com/sleuthkit/sleuthkit/tree/sleuthkit-4.15.0) provides NTFS reading.
- [zlib 1.3.1](https://github.com/madler/zlib/tree/v1.3.1) provides decompression.
- [dennisss/acronis-tib](https://github.com/dennisss/acronis-tib) documents legacy archive structures.

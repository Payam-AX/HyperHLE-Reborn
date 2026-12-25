# arm64 probe (stage 1)

Standalone tool, separate from the emulator. Loads the arm64 slice of an app
executable, runs it on Dynarmic's A64 frontend and stops at the first imported
function that has no implementation.

Needs cmake, a C++20 compiler, Boost headers and the dynarmic submodule.

    git submodule update --init vendor/dynarmic
    cmake -S tools/arm64_probe -B build-probe -DCMAKE_BUILD_TYPE=Release
    cmake --build build-probe -j
    ./build-probe/probe Payload/App.app/App

Tested on an x86-64 Linux host with Modern Combat 2 1.35: 35 of 276 static
initializers complete, then it stops at `_objc_msgSend`.

Limits: no Objective-C runtime, no frameworks, no rebasing, LC_DYLD_INFO
binding only, and the library functions are minimal stubs.

## Next
1. 64-bit Objective-C class loading and `objc_msgSend`.
2. Move the loader into `src/mach_o.rs` and the CPU into `src/cpu`.
3. 64-bit guest pointers, keeping armv7 working.

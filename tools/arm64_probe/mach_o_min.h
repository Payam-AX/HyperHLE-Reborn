#pragma once
#include <cstdint>
constexpr uint32_t FAT_MAGIC = 0xcafebabe, MAGIC_64 = 0xfeedfacf, CPU_ARM64 = 0x0100000c;
constexpr uint32_t LC_SEGMENT_64 = 0x19, LC_MAIN = 0x80000028, LC_DYLD_INFO = 0x22, LC_DYLD_INFO_ONLY = 0x80000022;
constexpr uint32_t S_MOD_INIT = 9;

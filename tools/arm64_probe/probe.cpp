// Stage 1 arm64 probe: map a 64-bit iOS Mach-O, run it on Dynarmic A64 and
// report the imported functions it needs. Not part of the emulator yet.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>
#include <mach_o_min.h>
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/A64/config.h"
using u8 = uint8_t; using u32 = uint32_t; using u64 = uint64_t;

constexpr u64 BASE = 0x100000000ull, SIZE = 0x20000000ull;
constexpr u64 TRAPS = BASE + 0x18000000, HEAP = BASE + 0x19000000;
constexpr u64 RETURN = TRAPS - 16, STACK_TOP = BASE + SIZE - 0x1000;

struct Env : Dynarmic::A64::UserCallbacks {
    std::vector<u8> mem = std::vector<u8>(SIZE);
    std::vector<std::string> imports;
    Dynarmic::A64::Jit* jit = nullptr;
    u64 heap = HEAP, ticks = 2000000000ull;
    bool stopped = false;

    void fail(const char* why, u64 v) {
        if (!stopped) printf("STOP: %s 0x%llx (pc=0x%llx)\n", why, (unsigned long long)v, (unsigned long long)jit->GetPC());
        stopped = true; jit->HaltExecution();
    }
    u8* at(u64 a, u64 n) {
        if (a < BASE || n > SIZE || a - BASE > SIZE - n) return nullptr;
        return mem.data() + (a - BASE);
    }
    template<class T> T rd(u64 a) { T v{}; if (u8* p = at(a, sizeof v)) memcpy(&v, p, sizeof v); else fail("bad read", a); return v; }
    template<class T> void wr(u64 a, T v) { if (u8* p = at(a, sizeof v)) memcpy(p, &v, sizeof v); else fail("bad write", a); }

    std::optional<u32> MemoryReadCode(u64 a) override {
        if (a == RETURN) return 0xD4000001u | (0xFFFFu << 5);             // svc #0xffff
        if (a >= TRAPS && a < TRAPS + imports.size() * 16)                  // svc #n, then ret
            return (a & 15) ? 0xD65F03C0u : 0xD4000001u | (u32((a - TRAPS) / 16) << 5);
        return rd<u32>(a);
    }
    u8 MemoryRead8(u64 a) override { return rd<u8>(a); }
    uint16_t MemoryRead16(u64 a) override { return rd<uint16_t>(a); }
    u32 MemoryRead32(u64 a) override { return rd<u32>(a); }
    u64 MemoryRead64(u64 a) override { return rd<u64>(a); }
    Dynarmic::A64::Vector MemoryRead128(u64 a) override { return rd<Dynarmic::A64::Vector>(a); }
    void MemoryWrite8(u64 a, u8 v) override { wr(a, v); }
    void MemoryWrite16(u64 a, uint16_t v) override { wr(a, v); }
    void MemoryWrite32(u64 a, u32 v) override { wr(a, v); }
    void MemoryWrite64(u64 a, u64 v) override { wr(a, v); }
    void MemoryWrite128(u64 a, Dynarmic::A64::Vector v) override { wr(a, v); }
    bool MemoryWriteExclusive8(u64 a, u8 v, u8) override { wr(a, v); return true; }
    bool MemoryWriteExclusive16(u64 a, uint16_t v, uint16_t) override { wr(a, v); return true; }
    bool MemoryWriteExclusive32(u64 a, u32 v, u32) override { wr(a, v); return true; }
    bool MemoryWriteExclusive64(u64 a, u64 v, u64) override { wr(a, v); return true; }
    bool MemoryWriteExclusive128(u64 a, Dynarmic::A64::Vector v, Dynarmic::A64::Vector) override { wr(a, v); return true; }
    void InterpreterFallback(u64 pc, size_t) override { fail("unimplemented instruction at", pc); }
    void ExceptionRaised(u64 pc, Dynarmic::A64::Exception) override { fail("CPU exception at", pc); }
    void AddTicks(u64 t) override { ticks = t > ticks ? 0 : ticks - t; }
    u64 GetTicksRemaining() override { return ticks; }
    u64 GetCNTPCT() override { return 0; }

    u64 alloc(u64 n) {
        u64 p = heap; if (n > 0x4000000 || p + n + 16 > STACK_TOP - 0x1000000) { fail("out of heap", n); return 0; }
        heap += (n + 31) & ~15ull; return p;
    }
    void CallSVC(u32 n) override {
        if (n == 0xFFFF) { jit->HaltExecution(); return; }
        if (n >= imports.size()) { fail("unknown svc", n); return; }
        const std::string s = imports[n];
        u64 x0 = jit->GetRegister(0), x1 = jit->GetRegister(1), x2 = jit->GetRegister(2), r = 0;
        printf("  call %s(0x%llx, 0x%llx)\n", s.c_str(), (unsigned long long)x0, (unsigned long long)x1);
        if (s == "_malloc" || s == "__Znwm" || s == "__Znam") r = alloc(x0);
        else if (s == "_calloc") r = alloc(x0 * x1);
        else if (s == "_free" || s == "__ZdlPv" || s == "__ZdaPv") r = 0;
        else if (s == "_memset") { if (u8* d = at(x0, x2)) memset(d, int(x1), x2); r = x0; }
        else if (s == "_memcpy" || s == "_memmove") { u8* d = at(x0, x2); u8* q = at(x1, x2); if (d && q) memmove(d, q, x2); r = x0; }
        else if (s == "_bzero" || s == "___bzero") { if (u8* d = at(x0, x1)) memset(d, 0, x1); }
        else if (s == "_memcmp") { u8* a = at(x0, x2); u8* b = at(x1, x2); if (a && b) r = u64(int64_t(memcmp(a, b, x2))); }
        else if (s == "_strcmp") { u8 a, b; do { a = rd<u8>(x0++); b = rd<u8>(x1++); } while (a && a == b && !stopped); r = u64(int64_t(int(a) - int(b))); }
        else if (s == "_strcpy") { r = x0; u8 b; do { b = rd<u8>(x1++); wr<u8>(x0++, b); } while (b && !stopped); }
        else if (s == "_strlen") { while (!stopped && rd<u8>(x0 + r)) r++; }
        else if (s == "___cxa_atexit" || s.rfind("_pthread_mutex", 0) == 0 || s == "___cxa_guard_release") r = 0;
        else if (s == "___cxa_guard_acquire") { r = rd<u8>(x0) == 0; if (r) wr<u8>(x0, 1); }
        else { printf("STOP: first function with no implementation: %s\n", s.c_str()); stopped = true; jit->HaltExecution(); return; }
        jit->SetRegister(0, r);
    }
};

static u64 uleb(const u8*& p, const u8* end) {
    u64 v = 0; int s = 0;
    while (p < end) { u8 b = *p++; if (s < 64) v |= u64(b & 0x7f) << s; s += 7; if (!(b & 0x80)) break; }
    return v;
}

int main(int argc, char** argv) {
    if (argc != 2) { puts("usage: probe <app executable>"); return 2; }
    std::ifstream in(argv[1], std::ios::binary);
    std::vector<u8> f((std::istreambuf_iterator<char>(in)), {});
    auto le32 = [&](size_t o) { u32 v = 0; if (o + 4 <= f.size()) memcpy(&v, &f[o], 4); return v; };
    auto le64 = [&](size_t o) { return u64(le32(o)) | u64(le32(o + 4)) << 32; };
    auto be32 = [&](size_t o) { return __builtin_bswap32(le32(o)); };
    size_t slice = 0;
    if (be32(0) == FAT_MAGIC) for (u32 i = 0; i < be32(4); i++) if (be32(8 + 20 * i) == CPU_ARM64) slice = be32(16 + 20 * i);
    if (le32(slice) != MAGIC_64 || le32(slice + 4) != CPU_ARM64) { puts("no arm64 slice"); return 1; }

    Env env;
    struct Seg { u64 addr; }; std::vector<Seg> segs; std::vector<std::pair<u64, u64>> inits;
    u64 entry = 0, text = 0; std::vector<std::pair<u32, u32>> binds;
    size_t c = slice + 32;
    for (u32 i = 0; i < le32(slice + 16); i++, c += le32(c + 4)) {
        u32 cmd = le32(c);
        if (cmd == LC_SEGMENT_64) {
            u64 addr = le64(c + 24), off = le64(c + 40), len = le64(c + 48);
            segs.push_back({addr});
            if (!strncmp((const char*)&f[c + 8], "__TEXT", 16)) text = addr;
            if (len && addr >= BASE) {
                u8* d = env.at(addr, len);
                if (!d || slice + off + len > f.size()) { puts("segment does not fit"); return 1; }
                memcpy(d, &f[slice + off], len);
            }
            for (u32 s = 0; s < le32(c + 64); s++) {
                size_t h = c + 72 + 80 * s;
                if ((le32(h + 64) & 0xff) == S_MOD_INIT) inits.push_back({le64(h + 32), le64(h + 40)});
            }
        } else if (cmd == LC_MAIN) entry = le64(c + 8);
        else if (cmd == LC_DYLD_INFO || cmd == LC_DYLD_INFO_ONLY)
            for (int k : {16, 24, 32}) binds.push_back({le32(c + k), le32(c + k + 4)}); // bind, weak, lazy
    }
    // Point every imported symbol at its own trap address.
    for (size_t t = 0; t < binds.size(); t++) {
        const u8* p = f.data() + slice + binds[t].first; const u8* end = p + binds[t].second;
        std::string name; u64 addr = 0;
        auto bind = [&] {
            size_t n = std::find(env.imports.begin(), env.imports.end(), name) - env.imports.begin();
            if (n == env.imports.size()) env.imports.push_back(name);
            env.wr<u64>(addr, TRAPS + n * 16); addr += 8;
        };
        while (p < end) {
            u8 b = *p++, op = b & 0xf0, imm = b & 0x0f;
            if (op == 0x20 || op == 0x60) uleb(p, end);
            else if (op == 0x40) { name = (const char*)p; p += name.size() + 1; }
            else if (op == 0x70) { if (imm >= segs.size()) break; addr = segs[imm].addr + uleb(p, end); }
            else if (op == 0x80) addr += uleb(p, end);
            else if (op == 0x90) bind();
            else if (op == 0xa0) { bind(); addr += uleb(p, end); }
            else if (op == 0xb0) { bind(); addr += imm * 8; }
            else if (op == 0xc0) { u64 n = uleb(p, end), skip = uleb(p, end); while (n--) { bind(); addr += skip; } }
        }
    }
    if (env.imports.size() >= 0xFFFF) { puts("too many imports"); return 1; }

    Dynarmic::A64::UserConfig cfg; cfg.callbacks = &env;
    static u64 tpidr[64] = {}; static const u64 tpidrro = 0;
    cfg.tpidr_el0 = tpidr; cfg.tpidrro_el0 = &tpidrro;
    Dynarmic::A64::Jit jit{cfg}; env.jit = &jit;
    auto call = [&](u64 pc) {
        jit.SetSP(STACK_TOP); jit.SetRegister(30, RETURN); jit.SetPC(pc);
        jit.Run(); jit.ClearHalt();
        if (!env.ticks && !env.stopped) { puts("STOP: instruction budget used up"); env.stopped = true; }
    };
    size_t total = 0, done = 0;
    for (auto [a, n] : inits) total += n / 8;
    printf("imports: %zu, static initializers: %zu\n", env.imports.size(), total);
    for (auto [a, n] : inits)
        for (u64 i = 0; i < n && !env.stopped; i += 8) { call(env.rd<u64>(a + i)); if (!env.stopped) done++; }
    printf("initializers completed: %zu/%zu\n", done, total);
    if (!env.stopped) { puts("entering main"); jit.SetRegister(0, 0); jit.SetRegister(1, 0); call(text + entry); }
}

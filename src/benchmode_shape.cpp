// The pure part of the benchmark mode check (benchmode.h): the shape of the code behind IVEngineServer slot 107.
//
// SetDedicatedServerBenchmarkMode(bool on) is, in both builds:
//   g_bDedicatedServerBenchmarkMode = on; if (on) sv_stressbots.SetValue(1);
// Windows (MSVC, this=rcx, on=dl):  mov [rip+flag],dl; test dl,dl; je; mov edx,1; lea rcx,[rip+convar]; jmp SetValue; ret
// Linux (GCC, this=rdi, on=sil):    mov rax,[rip+GOT flag]; push rbp; test sil,sil; mov rbp,rsp; mov [rax],sil; jne; pop rbp; ret;
//                                   nop; mov rdi,[rip+GOT convar]; mov esi,1; pop rbp; jmp SetValue
// The decoder walks the bytes from the start and knows only these instructions (plus frame and padding ones): anything else
// is refused, so a function that does more, or something else, never passes. Registers and addresses are read, not compared
// with fixed values, so a rebuild that moves things still passes.
#include "benchmode.h"

#include <cstdio>

namespace benchmode {

namespace {

int32_t rd32(const std::vector<uint8_t> &c, size_t i) {
    return (int32_t)((uint32_t)c[i] | (uint32_t)c[i + 1] << 8 | (uint32_t)c[i + 2] << 16 | (uint32_t)c[i + 3] << 24);
}

}  // namespace

Shape decide(const std::vector<uint8_t> &c, Abi abi) {
    Shape s;
    const bool win = abi == Abi::Win64;
    bool stored = false, tested = false, one = false, convar = false, gotflag = false;
    size_t i = 0;
    auto fail = [&](const std::string &why) {
        s = Shape{};
        s.why = why;
        return s;
    };
    while (i < c.size()) {
        size_t left = c.size() - i;
        uint8_t b = c[i];
        if (b == 0x55 || b == 0x5d || b == 0x90 || b == 0xc3) {  // push rbp, pop rbp, nop, ret (Linux: the early return of `on == false`)
            // A return is only the early exit of `on == false` (Linux), after the store and the test: never walk past the end
            // of a short function into the one after it.
            if (b == 0xc3 && (win || !stored || !tested)) return fail("a return before the tail call");
            ++i;
            continue;
        }
        if (left >= 3 && c[i] == 0x48 && c[i + 1] == 0x89 && c[i + 2] == 0xe5) {  // mov rbp,rsp
            i += 3;
            continue;
        }
        if (left >= 3 && c[i] == 0x0f && c[i + 1] == 0x1f && c[i + 2] == 0x00) {  // nop dword [rax]
            i += 3;
            continue;
        }
        if (left >= 4 && c[i] == 0x0f && c[i + 1] == 0x1f && c[i + 2] == 0x40) {  // nop dword [rax+0]
            i += 4;
            continue;
        }
        if (left >= 2 && (b == 0x74 || b == 0x75)) {  // je / jne short: the `if (on)`
            if (!stored || !tested) return fail("a branch before the argument is stored and tested");
            i += 2;
            continue;
        }
        if (win) {
            if (left >= 6 && b == 0x88 && c[i + 1] == 0x15) {  // mov [rip+disp],dl
                if (stored) return fail("the argument is stored twice");
                stored = true;
                s.flag_rel = (int64_t)(i + 6) + rd32(c, i + 2);
                i += 6;
                continue;
            }
            if (left >= 2 && b == 0x84 && c[i + 1] == 0xd2) {  // test dl,dl
                tested = true;
                i += 2;
                continue;
            }
            if (left >= 5 && b == 0xba) {  // mov edx,imm32
                if (rd32(c, i + 1) != 1) return fail("sv_stressbots is not set to 1");
                one = true;
                i += 5;
                continue;
            }
            if (left >= 7 && b == 0x48 && c[i + 1] == 0x8d && c[i + 2] == 0x0d) {  // lea rcx,[rip+disp]
                convar = true;
                s.convar_rel = (int64_t)(i + 7) + rd32(c, i + 3);
                i += 7;
                continue;
            }
        } else {
            if (left >= 7 && b == 0x48 && c[i + 1] == 0x8b && c[i + 2] == 0x05) {  // mov rax,[rip+disp] (GOT entry of the flag)
                if (gotflag) return fail("two loads of rax");
                gotflag = true;
                s.flag_rel = (int64_t)(i + 7) + rd32(c, i + 3);
                i += 7;
                continue;
            }
            if (left >= 3 && b == 0x40 && c[i + 1] == 0x88 && c[i + 2] == 0x30) {  // mov [rax],sil
                if (!gotflag) return fail("the argument is stored through rax before rax is loaded");
                if (stored) return fail("the argument is stored twice");
                stored = true;
                i += 3;
                continue;
            }
            if (left >= 3 && b == 0x40 && c[i + 1] == 0x84 && c[i + 2] == 0xf6) {  // test sil,sil
                tested = true;
                i += 3;
                continue;
            }
            if (left >= 5 && b == 0xbe) {  // mov esi,imm32
                if (rd32(c, i + 1) != 1) return fail("sv_stressbots is not set to 1");
                one = true;
                i += 5;
                continue;
            }
            if (left >= 7 && b == 0x48 && c[i + 1] == 0x8b && c[i + 2] == 0x3d) {  // mov rdi,[rip+disp] (GOT entry of the ConVar)
                convar = true;
                s.convar_rel = (int64_t)(i + 7) + rd32(c, i + 3);
                i += 7;
                continue;
            }
        }
        if (left >= 5 && b == 0xe9) {  // jmp rel32: the tail call, the end of the function
            if (!stored) return fail("the argument is not stored to a global");
            if (!tested) return fail("the argument is not tested");
            if (!one) return fail("no value 1 is passed to the tail call");
            if (!convar) return fail("no ConVar is passed to the tail call");
            s.setter_rel = (int64_t)(i + 5) + rd32(c, i + 1);
            s.flag_indirect = s.convar_indirect = !win;
            s.ok = true;
            s.why.clear();
            return s;
        }
        char buf[64];
        std::snprintf(buf, sizeof buf, "unexpected instruction byte 0x%02x at +0x%zx", (unsigned)b, i);
        return fail(buf);
    }
    return fail("the code ends before a tail call");
}

}  // namespace benchmode

#include "cpu_impl.hpp"
#include "bus.hpp"
#include "strfmt.hpp"
#include <string>

// ============================================================================
// Disassembler
// ============================================================================

std::string Cpu::disasm(uint32_t addr) const {
    uint16_t raw = bus_.fetch16(addr);
    Insn i{raw};

    auto sx = [](uint32_t v, int bits) -> int32_t {
        return static_cast<int32_t>(sign_ext(v, bits));
    };

    std::string mnem;

    switch (i.cls()) {
    case 6: { // EXT
        mnem = piece::strprintf("ext\t%u", i.imm13());
        break;
    }
    case 0: { // Class 0a (c0_op1 0..3) / Class 0b (c0_op1 4..15)
        int op1_f = i.c0_op1(); // bits [12:9]
        int op2_f = i.c0_op2(); // bits [7:6]  (class 0a)
        bool d    = i.d();
        int rdn   = i.rd();

        if (op1_f < 4) { // Class 0a
            switch (op1_f) {
            case 0:
                switch (op2_f) {
                case 0: mnem = "nop"; break;
                case 1: mnem = "slp"; break;
                case 2: mnem = "halt"; break;
                default: mnem = "?0a_0_3"; break;
                }
                break;
            case 1:
                switch (op2_f) {
                case 0: mnem = piece::strprintf("pushn\t%%r%d", rdn); break;
                case 1: mnem = piece::strprintf("popn\t%%r%d", rdn); break;
                case 3: mnem = piece::strprintf("jpr%s\t%%r%d", d?".d":"", rdn); break;
                default: mnem = "?0a_1"; break;
                }
                break;
            case 2:
                switch (op2_f) {
                case 0: mnem = "brk"; break;
                case 1: mnem = "retd"; break;
                case 2: mnem = piece::strprintf("int\t%d", i.imm2()); break;
                case 3: mnem = "reti"; break;
                }
                break;
            case 3:
                switch (op2_f) {
                case 0: mnem = piece::strprintf("call%s\t%%r%d", d?".d":"", rdn); break;
                case 1: mnem = piece::strprintf("ret%s", d?".d":""); break;
                case 2: mnem = piece::strprintf("jp%s\t%%r%d", d?".d":"", rdn); break;
                default: mnem = "?0a_3_3"; break;
                }
                break;
            }
        } else { // Class 0b: PC-relative branches/calls
            int32_t off = sx(i.sign8(), 8);
            // Target = insn_addr + 2 * disp  (same as h_jr formula)
            uint32_t target = static_cast<uint32_t>(static_cast<int32_t>(addr) + 2 * off);
            static const char* br_names[12] = {
                "jrgt","jrge","jrlt","jrle","jrugt","jruge","jrult","jrule",
                "jreq","jrne","call","jp"
            };
            int bidx = op1_f - 4; // 0..11
            if (bidx < 12) {
                mnem = piece::strprintf("%s%s\t0x%06X", br_names[bidx], d?".d":"", target);
            } else {
                mnem = piece::strprintf("?0b_%d", op1_f);
            }
        }
        break;
    }
    case 1: { // Class 1: memory ops (o2=0/1) or ALU reg-reg (o2=2)
        int o1  = i.op1();
        int o2  = i.op2();
        int rbn = i.rb();
        int rdn = i.rd();
        if (o2 == 2) { // ALU reg-reg: op1 selects operation
            static const char* alunames[] = {"add","sub","cmp","ld.w","and","or","xor","not"};
            mnem = piece::strprintf("%s\t%%r%d, %%r%d", alunames[o1], rdn, rbn);
        } else { // memory: o2=0 → [%rb], o2=1 → [%rb]+
            const char* pi = (o2 == 1) ? "+" : "";
            if (o1 <= 3) { // loads: b/ub/h/uh
                static const char* ldnames[] = {"ld.b","ld.ub","ld.h","ld.uh"};
                mnem = piece::strprintf("%s\t%%r%d, [%%r%d]%s", ldnames[o1], rdn, rbn, pi);
            } else if (o1 == 4) {
                mnem = piece::strprintf("ld.w\t%%r%d, [%%r%d]%s", rdn, rbn, pi);
            } else if (o1 == 5) {
                mnem = piece::strprintf("ld.b\t[%%r%d]%s, %%r%d", rbn, pi, rdn);
            } else if (o1 == 6) {
                mnem = piece::strprintf("ld.h\t[%%r%d]%s, %%r%d", rbn, pi, rdn);
            } else { // o1 == 7: store word
                mnem = piece::strprintf("ld.w\t[%%r%d]%s, %%r%d", rbn, pi, rdn);
            }
        }
        break;
    }
    case 2: { // Class 2: SP-relative
        int o1   = i.op1();
        int rdrs = i.rd();
        int32_t off6 = sx(i.imm6(), 6);
        static const char* ldst2[] = {"ld.b","ld.ub","ld.h","ld.uh","ld.w","st.b","st.h","st.w"};
        static const int scales2[] = {1, 1, 2, 2, 4, 1, 2, 4};
        if (o1 <= 4) { // loads
            mnem = piece::strprintf("%s\t%%r%d, [%%sp+%d]", ldst2[o1], rdrs, off6 * scales2[o1]);
        } else { // stores
            mnem = piece::strprintf("%s\t[%%sp+%d], %%r%d", ldst2[o1], off6 * scales2[o1], rdrs);
        }
        break;
    }
    case 3: { // Class 3: immediate ALU
        int o1   = i.op1();
        int rdn  = i.rd();
        int32_t simm = sx(i.imm6(), 6);
        static const char* names3[] = {"add","sub","cmp","ld.w","and","or","xor","not"};
        mnem = piece::strprintf("%s\t%%r%d, %d", names3[o1], rdn, simm);
        break;
    }
    case 4: { // Class 4: SP adjust / shifts / misc
        int o1  = i.op1();
        int o2  = i.op2();
        int rdn = i.rd();
        int rsn = i.rs();
        if (o1 == 0) { // add %sp, imm10
            mnem = piece::strprintf("add\t%%sp, %u", i.imm10() * 4);
        } else if (o1 == 1) { // sub %sp, imm10
            mnem = piece::strprintf("sub\t%%sp, %u", i.imm10() * 4);
        } else if (o2 == 0) { // imm4 shifts
            static const char* shnames_imm[] = {"?","?","srl","sll","sra","sla","rr","rl"};
            mnem = piece::strprintf("%s\t%%r%d, %d", shnames_imm[o1], rdn, rsn);
        } else if (o2 == 1) { // reg shifts
            static const char* shnames_rs[] = {"?","?","srl","sll","sra","sla","rr","rl"};
            mnem = piece::strprintf("%s\t%%r%d, %%r%d", shnames_rs[o1], rdn, rsn);
        } else if (o2 == 2) { // scan/swap/mirror
            static const char* misc2[] = {"?","?","scan0","scan1","swap","mirror","?","?"};
            mnem = piece::strprintf("%s\t%%r%d, %%r%d", misc2[o1], rdn, rsn);
        } else { // o2==3: div steps
            static const char* divnames[] = {"?","?","div0s","div0u","div1","div2s","div3s","?"};
            mnem = piece::strprintf("%s\t%%r%d", divnames[o1], rsn);
        }
        break;
    }
    case 5: { // Class 5: op2 selects the group, op1 the variant (see cpu_dispatch.cpp)
        int o1  = i.op1();
        int o2  = i.op2();
        int rdn = i.rd();
        int rsn = i.rs(); // also the %rb field for bit ops
        static const char* spreg[] = {"%psr","%sp","%alr","%ahr"};
        if (o2 == 0) { // special-reg moves / bit ops / adc / sbc
            switch (o1) {
            case 0: // ld.w %special, %rs (write special)
                mnem = piece::strprintf("ld.w\t%s, %%r%d", spreg[rdn & 3], rsn);
                break;
            case 1: // ld.w %rd, %special (read special)
                mnem = piece::strprintf("ld.w\t%%r%d, %s", rdn, spreg[rsn & 3]);
                break;
            case 2: case 3: case 4: case 5: { // bit ops [%rb], imm3
                static const char* bop[] = {"btst","bclr","bset","bnot"};
                mnem = piece::strprintf("%s\t[%%r%d], %d", bop[o1 - 2], rsn, i.imm3());
                break;
            }
            case 6: mnem = piece::strprintf("adc\t%%r%d, %%r%d", rdn, rsn); break;
            case 7: mnem = piece::strprintf("sbc\t%%r%d, %%r%d", rdn, rsn); break;
            }
        } else if (o2 == 1) { // ld.b/ub/h/uh %rd, %rs (reg-reg)
            static const char* ldnames5[] = {"ld.b","ld.ub","ld.h","ld.uh"};
            if (o1 <= 3)
                mnem = piece::strprintf("%s\t%%r%d, %%r%d", ldnames5[o1], rdn, rsn);
            else
                mnem = piece::strprintf("?5_%d%d", o1, o2);
        } else if (o2 == 2) { // multiply / MAC
            if (o1 <= 3) {
                static const char* macnames[] = {"mlt.h","mltu.h","mlt.w","mltu.w"};
                mnem = piece::strprintf("%s\t%%r%d, %%r%d", macnames[o1], rdn, rsn);
            } else if (o1 == 4) {
                mnem = piece::strprintf("mac\t%%r%d", rsn);
            } else {
                mnem = piece::strprintf("?5_%d%d", o1, o2);
            }
        } else {
            mnem = piece::strprintf("?5_%d%d", o1, o2);
        }
        break;
    }
    default:
        mnem = piece::strprintf("?cls%d", i.cls());
        break;
    }

    return piece::strprintf("0x%06X: %04X  %s", addr, raw, mnem.c_str());
}

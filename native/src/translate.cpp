// SPDX-License-Identifier: GPL-3.0-or-later
//
// The game's pixel and vertex shaders, translated from GCN into GLSL for a PC's GPU.
//
// A GCN wave runs 64 lanes in step; a GPU through Vulkan runs each pixel as an invocation of
// its own. So each invocation plays one lane: the VGPRs become its own variables, and the
// SGPRs too, holding the same value in every invocation. A lane mask (exec, vcc, and any
// SGPR pair a comparison writes) is kept as the lane's own bit only, all ones or all zeros,
// in both halves of the pair: the bitwise operations the masks go through (s_and_b64,
// s_andn2_b64, s_and_saveexec_b64, ...) then give each lane its own bit of the result, as
// they would on the console. A vector instruction writes its result only where exec is set,
// as on the console; a texture is always read, and the result kept or dropped after, as
// reading one where only some of a quad's pixels go is undefined in GLSL.
//
// What a shader reads from memory through its scalar loads (constants, descriptors) is the
// same for every pixel of a draw. It is found before the draw (evaluate): the scalar
// instructions are followed with the draw's user SGPRs, and each load's dwords are read
// from the game's memory and handed to the shader in a buffer (U). Each image instruction's
// descriptors are found the same way, and become a texture and sampler bound for it.
//
// A vertex shader calls a fetch shader (s_swappc_b64), which reads the vertex's data through
// buffer descriptors and returns (s_setpc_b64); the fetch shader's instructions are put in
// the vertex shader's place, where it calls. Its loads (buffer_load_format,
// tbuffer_load_format, by the vertex's index) read a buffer's elements as the CPU unpacked
// them before the draw, one uvec4 each, with the value an index past the end reads after
// them.
//
// A compute shader runs a thread an invocation, in groups as the dispatch's. Its buffer loads
// and stores by index of memory kept on the GPU (a render target, or memory a store keeps
// there) read and write an image of it viewed as uints, an element a texel, unpacked and
// packed exactly as the CPU's interpreter does it.
//
// Branches, forward only so far. s_cbranch_execz skips code when no lane is on; the code then
// does nothing a lane can see (its vector writes go where exec is set, and compilers put the
// branch in only to save the time), so here it is gone through. The other branches (s_branch,
// s_cbranch_scc0 and _scc1) go on scalar values, the same in every lane, and are taken: a
// variable says which label the code is skipping to, each stretch of code runs only while it
// is 0, and the label it names sets it back. scc set by a 64-bit operation on lane masks
// differs from lane to lane here (each lane holds only its own bit): s_cbranch_scc0 on that is
// taken when no lane's bit is left (a shader's pixels all killed, say), and is gone through,
// as execz is; s_cbranch_scc1 on it isn't translated.
//
// s_cbranch_vccz and _vccnz are translated when vcc comes from comparing values that are the
// same in every lane that is on (uniform): constants, SGPRs other than lane masks, and VGPRs a
// vector op wrote from such values since exec last changed (lanes that come on hold others).
// Such an op also writes its result, unmasked, to a shadow variable that every invocation then
// holds, whether its lane is on or not, and the comparison writes vccu: every invocation takes
// the branch the same way, as the console's wave does.
//
// Loops (branches backwards) become GLSL loops, at most 65536 times round: a branch back sets
// skip to the loop's id, and the loop's end goes round again if it says so; anything else
// leaves. At the head no VGPR is taken as uniform, nor any SGPR the loop writes as a lane
// mask, and the end checks that the loop made no other differ. A loop on uniform values goes
// round the same in every invocation. In one each lane leaves on its own (s_cbranch_execnz
// back, or s_cbranch_scc0 out of it on lane masks) a lane whose bit is gone does nothing more
// in it on the console, so each invocation leaves when its own bit is gone, if the loop
// changes no SGPR but lane masks. An s_buffer_load by an offset in an SGPR (a loop's, say)
// reads the buffer's dwords the draw found (the whole buffer, up to 64 KiB, if the offset
// isn't known before the draw), by the offset the shader works out.
//
// A depth-compare sample (image_sample_c...) is done as the CPU's interpreter does it: the 2x2
// texels a bilinear read would use (textureGather), each compared with the reference by the
// sampler's function, then weighed as bilinear filtering weighs them (or the nearest alone).
//
// Not yet: other branches on vcc, buffer loads other than by index,
// other stores, LDS instructions, depth export, gathers, offsets, and
// the rarer ALU ops. A shader with any of them isn't translated, and says what stopped it.

#include "translate.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <map>
#include <set>

namespace mensis::translate {

namespace {

enum Enc : u32 { SOP2, SOPK, SOP1, SOPC, SOPP, SMRD, VOP1, VOP2, VOPC, VOP3, VINTRP, DS, MUBUF, MTBUF, MIMG, EXP };

const char* sample_suffix[8] = {"", "_cl", "_d", "_d_cl", "_l", "_b", "_b_cl", "_lz"};

std::string hex(u32 v) { return std::format("0x{:08x}u", v); }

// An SGPR (or special register) as a GLSL variable; empty if there is none for it
std::string sreg(u32 code) {
    if (code < 104) return std::format("s{}", code);
    switch (code) {
        case 106: return "vcc_lo";
        case 107: return "vcc_hi";
        case 124: return "m0";
        case 126: return "exec_lo";
        case 127: return "exec_hi";
        default: return {};
    }
}

u32 inline_float(u32 code) {
    static const u32 v[] = {0x3f000000, 0xbf000000, 0x3f800000, 0xbf800000,
                            0x40000000, 0xc0000000, 0x40800000, 0xc0800000};
    return v[code - 240];
}

// A branch's target (SOPP)
u64 branch_target(const Inst& in) { return in.at + 4 + u64(std::int64_t(std::int16_t(in.w0 & 0xffff)) * 4); }
bool is_branch(const Inst& in) {
    u32 op = (in.w0 >> 16) & 0x7f;
    return in.enc == SOPP && op >= 2 && op <= 9 && op != 3;
}

// The loops: each backward branch's target (the loop's head), and the last backward branch to it
std::map<u64, u64> find_loops(const Program& p) {
    std::map<u64, u64> loops;
    for (const Inst& in : p.code)
        if (is_branch(in) && branch_target(in) <= in.at) loops[branch_target(in)] = in.at;
    return loops;
}

// s_buffer_load by an offset in an SGPR: read, in the shader, from the buffer's dwords as the
// draw found them, by the offset it works out (a loop's, say)
bool dynamic_load(const Inst& in) {
    u32 op = (in.w0 >> 22) & 0x1f;
    return in.enc == SMRD && op >= 8 && op <= 12 && !((in.w0 >> 8) & 1) && (in.w0 & 0xff) < 128;
}

// The SGPRs an instruction may write (more, at times, than it does)
void sgpr_writes(const Inst& in, std::vector<u32>& out) {
    u32 w0 = in.w0;
    auto add = [&](u32 code, u32 n) {
        for (u32 k = 0; k < n; k++) out.push_back(code + k);
    };
    switch (in.enc) {
        case SOP1: {
            u32 op = (w0 >> 8) & 0xff;
            add((w0 >> 16) & 0x7f, 2);
            if (op >= 36 && op <= 43) add(126, 2);
            break;
        }
        case SOP2: add((w0 >> 16) & 0x7f, 2); break;
        case SOPK: {
            u32 op = (w0 >> 23) & 0x1f;
            if (op != 3 && !(op >= 4 && op <= 14)) add((w0 >> 16) & 0x7f, 1);
            break;
        }
        case SMRD: add((w0 >> 15) & 0x7f, 1u << (((w0 >> 22) & 0x1f) & 7)); break;
        case VOPC: add(106, 2); add(126, 2); break;
        case VOP2: {
            u32 op = (w0 >> 25) & 0x3f;
            if (op >= 0x25 && op <= 0x2a) add(106, 2);
            if (op == 1) add((w0 >> 17) & 0xff, 1);
            break;
        }
        case VOP3: {
            u32 op = (w0 >> 17) & 0x1ff;
            if (op < 0x100) add(126, 2);
            if (op < 0x100 || op == 0x101 || (op >= 0x125 && op <= 0x12a) || op == 0x16d || op == 0x182)
                add(op >= 0x125 && op != 0x182 ? (w0 >> 8) & 0x7f : w0 & 0xff, 2);
            break;
        }
        case VOP1:
            if (((w0 >> 9) & 0xff) == 2) add((w0 >> 17) & 0xff, 1);
            break;
        default: break;
    }
}

}  // namespace

// ---- decoding ----

namespace {

// Decodes from pc into p until s_endpgm (or, for a fetch shader, its s_setpc_b64)
void decode_into(Program& p, u64 pc, const shade::Memory& mem, const u32* user, u32 user_count, bool fetch) {
    for (int n = 0; n < 4096; n++) {
        if (!mem.ok(pc, 4)) {
            p.why = "code outside the game's memory";
            return;
        }
        Inst in;
        in.at = pc;
        u32 w0 = *reinterpret_cast<const u32*>(pc);
        in.w0 = w0;
        u32 size = 4;
        bool lit = false;
        if (!(w0 >> 31)) {
            u32 top7 = w0 >> 25;
            if (top7 == 0x3f) in.enc = VOP1;
            else if (top7 == 0x3e) in.enc = VOPC;
            else {
                in.enc = VOP2;
                u32 op = (w0 >> 25) & 0x3f;
                if (op == 32 || op == 33) lit = true;  // v_madmk_f32, v_madak_f32
            }
            if ((w0 & 0x1ff) == 255) lit = true;
        } else if ((w0 >> 30) == 2) {
            u32 top9 = w0 >> 23;
            if (top9 == 0x17f) {
                in.enc = SOPP;
            } else if (top9 == 0x17d) {
                in.enc = SOP1;
                lit = (w0 & 0xff) == 255;
            } else if (top9 == 0x17e) {
                in.enc = SOPC;
                lit = (w0 & 0xff) == 255 || ((w0 >> 8) & 0xff) == 255;
            } else if ((w0 >> 28) == 0xb) {
                in.enc = SOPK;
                lit = ((w0 >> 23) & 0x1f) == 21;
            } else {
                in.enc = SOP2;
                lit = (w0 & 0xff) == 255 || ((w0 >> 8) & 0xff) == 255;
            }
        } else {
            u32 enc = w0 >> 26;
            switch (enc) {
                case 0x30: case 0x31:
                    in.enc = SMRD;
                    lit = !((w0 >> 8) & 1) && (w0 & 0xff) == 255;
                    break;
                case 0x32: in.enc = VINTRP; break;
                case 0x34: in.enc = VOP3; size = 8; break;
                case 0x36: in.enc = DS; size = 8; break;
                case 0x38: in.enc = MUBUF; size = 8; break;
                case 0x3a: in.enc = MTBUF; size = 8; break;
                case 0x3c: in.enc = MIMG; size = 8; break;
                case 0x3e: in.enc = EXP; size = 8; break;
                default:
                    p.why = std::format("instruction format {:#x}", enc);
                    return;
            }
        }
        if (size == 8) {
            if (!mem.ok(pc + 4, 4)) {
                p.why = "code outside the game's memory";
                return;
            }
            in.w1 = *reinterpret_cast<const u32*>(pc + 4);
            if (in.enc == VOP3) {  // a literal can't follow VOP3 on this generation
                lit = false;
            }
        }
        if (lit) {
            if (!mem.ok(pc + size, 4)) {
                p.why = "code outside the game's memory";
                return;
            }
            in.lit = *reinterpret_cast<const u32*>(pc + size);
            size += 4;
        }
        pc += size;
        if (in.enc == SOP1) {
            u32 op = (w0 >> 8) & 0xff, src = w0 & 0xff;
            if (op == 32) {  // s_setpc_b64: a fetch shader's return
                if (fetch) return;
                p.why = "s_setpc_b64";
                return;
            }
            if (op == 33) {  // s_swappc_b64: a call to the fetch shader, whose address is user data
                if (fetch || src + 1 >= user_count) {
                    p.why = "a call to an address the shader works out";
                    return;
                }
                p.code.push_back(in);  // kept for its destination (the return address)
                decode_into(p, user[src] | (u64(user[src + 1]) << 32), mem, user, user_count, true);
                if (!p.why.empty()) return;
                continue;
            }
        }
        p.code.push_back(in);
        if (in.enc == SOPP) {
            u32 op = (w0 >> 16) & 0x7f;
            if (op == 1) {  // s_endpgm
                if (fetch) p.why = "a fetch shader that ends";
                return;
            }
            if ((op >= 2 && op <= 9) || op == 10) {
                std::int16_t offset = std::int16_t(w0 & 0xffff);
                if (op == 3 || op == 10 || (op == 9 && offset >= 0)) {
                    p.why = op == 10 ? "s_barrier" : op == 3 ? "SOPP op 3" : "branches taken when exec isn't 0, forward";
                    return;
                }
            }
        }
        if (in.enc == DS) {
            // ds_swizzle_b32 in its quad mode (offset bit 15) swaps values within each 2x2
            // quad, through no memory: a subgroup's quad operations do the same. The rest
            // reads and writes the LDS.
            // (reads of it are let through, for a domain shader: Writer::lds_op)
            u32 op = (w0 >> 18) & 0xff;
            bool read = op == 54 || op == 55 || op == 56 || op == 118 || op == 119 || op == 120;
            if (op == 53 && !(w0 & 0x8000)) p.why = "ds_swizzle_b32 in its bit-mask mode";
            else if (op != 53 && !read) p.why = "LDS instructions";
        }
        if (!p.why.empty()) return;
    }
    p.why = "no s_endpgm in 4096 instructions";
}

}  // namespace

Program decode(u64 pc, const shade::Memory& mem, const u32* user, u32 user_count) {
    Program p;
    decode_into(p, pc, mem, user, user_count, false);
    return p;
}

// ---- the draw's values ----

Values evaluate(const Program& p, const u32* user, u32 user_count, const shade::Memory& mem, bool compute) {
    Values v;
    u32 s[128] = {};
    bool known[128] = {};
    for (u32 k = 0; k < 16; k++) {
        v.u.push_back(k < user_count ? user[k] : 0);
        if (k < user_count) s[k] = user[k], known[k] = true;
    }
    if (user_count < 104 && !compute) known[user_count] = true;  // the primitive mask, 0 here
    auto forget = [&](u32 code, u32 n) {
        for (u32 k = 0; k < n; k++)
            if (code + k < 128) known[code + k] = false;
    };
    auto get = [&](u32 code, u32 lit, bool& ok) -> u32 {
        if (code < 128) {
            ok = ok && known[code];
            return s[code];
        }
        if (code <= 192) return code - 128;
        if (code <= 208) return u32(192 - int(code));
        if (code >= 240 && code <= 247) return inline_float(code);
        if (code == 255) return lit;
        ok = false;
        return 0;
    };
    // a branch's label, and the registers as they were at the branch: at the label, any the
    // code skipped may have changed aren't known
    std::map<u64, std::pair<std::array<u32, 128>, std::array<bool, 128>>> labels;
    // and SCC (the scalar condition), where it is known: so far only as the scalar arithmetic
    // below sets it, for the instructions after that read it (an add's carry, a select)
    bool scc = false, scc_known = false;
    std::map<u64, std::pair<bool, bool>> label_scc;
    auto get64 = [&](u32 code, u32 lit, bool& ok) -> u64 {
        if (code < 128) return u64(get(code, lit, ok)) | (u64(get(code + 1, lit, ok)) << 32);
        if (code >= 240 && code <= 247) ok = false;  // (a double's inline constants: not here)
        u32 lo = get(code, lit, ok);
        return u64(lo) | (code >= 193 && code <= 208 ? 0xffffffffull << 32 : 0);
    };
    // at a loop's head, what the loop writes isn't known: it changes from pass to pass
    std::map<u64, u64> loops = find_loops(p);
    // the dynamic loads' windows: where its first dword goes in U, the address, how many
    struct Window {
        size_t header;
        u64 at;
        u32 n;
    };
    std::vector<Window> windows;
    // past a branch always taken (its condition known), or the program's end: code not reached
    // from here, until a label a branch before reaches. It is still gone through (so that each
    // load keeps its place in U), but what it does to the registers is forgotten there
    bool dead = false;
    // SGPRs kept in a VGPR's lanes (v_writelane_b32, as a compiler spills them), for the
    // v_readlane_b32 that gets them back: by (VGPR, lane), what was written and whether it is
    // known (not if it was written twice: which of the two reaches the read isn't followed)
    std::map<std::pair<u32, u32>, std::pair<u32, bool>> lanes;
    std::set<u32> lanes_lost;  // VGPRs written at a lane not known: none of theirs is
    auto write_lane = [&](u32 v, u32 lane_code, u32 src_code, u32 lit) {
        bool lane_ok = true, ok = !dead;
        u32 lane = get(lane_code, lit, lane_ok) & 63, x = get(src_code, lit, ok);
        if (!lane_ok) {
            lanes_lost.insert(v);
            return;
        }
        auto [it, fresh] = lanes.try_emplace({v, lane}, x, ok);
        if (!fresh) it->second.second = false;
    };
    auto read_lane = [&](u32 dst, u32 v, u32 lane_code, u32 lit) {
        bool ok = true;
        u32 lane = get(lane_code, lit, ok) & 63;
        auto it = lanes.find({v, lane});
        if (ok && !lanes_lost.count(v) && it != lanes.end() && it->second.second && dst < 128) {
            s[dst] = it->second.first, known[dst] = true;
            return;
        }
        forget(dst, 1);
    };
    for (const Inst& in : p.code) {
        u32 w0 = in.w0;
        if (auto it = labels.find(in.at); it != labels.end()) {
            auto [was, was_known] = label_scc[in.at];
            if (dead) {  // reached only by the branches to it: as they had them
                std::copy_n(it->second.first.begin(), 128, s);
                std::copy_n(it->second.second.begin(), 128, known);
                scc = was, scc_known = was_known;
                dead = false;
            } else {
                for (u32 k = 0; k < 128; k++)
                    if (s[k] != it->second.first[k] || known[k] != it->second.second[k]) known[k] = false;
                if (!was_known || was != scc) scc_known = false;
            }
            labels.erase(it);
            label_scc.erase(in.at);
        }
        if (auto lp = loops.find(in.at); lp != loops.end()) {
            std::vector<u32> written;
            for (const Inst& x : p.code)
                if (x.at >= lp->first && x.at <= lp->second) sgpr_writes(x, written);
            for (u32 c : written) forget(c, 1);
            scc_known = false;
        }
        if (in.enc == SOPP && !dead) {
            u32 op = (w0 >> 16) & 0x7f;
            if (op == 2 || (op >= 4 && op <= 7)) {
                u64 to = in.at + 4 + u64(std::int64_t(std::int16_t(w0 & 0xffff)) * 4);
                // s_branch always; s_cbranch_scc0/1 as SCC is, if it is known
                bool sure = op == 2 || ((op == 4 || op == 5) && scc_known), taken = op == 2 || (op == 4 ? !scc : op == 5 && scc);
                if (!sure || taken) {
                    auto [snap, fresh] = labels.try_emplace(to);
                    if (fresh) {
                        std::copy_n(s, 128, snap->second.first.begin());
                        std::copy_n(known, 128, snap->second.second.begin());
                        label_scc[to] = {scc, scc_known};
                    } else {  // another branch there: what the two have differently isn't known
                        for (u32 k = 0; k < 128; k++)
                            if (!known[k] || s[k] != snap->second.first[k]) snap->second.second[k] = false;
                        auto& ls = label_scc[to];
                        if (!scc_known || scc != ls.first) ls.second = false;
                    }
                }
                if (sure && taken && to > in.at) dead = true;
            } else if (op == 1) {  // s_endpgm
                dead = true;
            }
        }
        switch (in.enc) {
            case SOP1: {
                u32 op = (w0 >> 8) & 0xff, dst = (w0 >> 16) & 0x7f, src = w0 & 0xff;
                if (op == 3 || op == 4) {  // s_mov_b32, s_mov_b64
                    for (u32 k = 0; k < (op == 4 ? 2u : 1u); k++) {
                        bool ok = true;
                        u32 x = get(src + (src < 128 ? k : 0), in.lit, ok);
                        if (op == 4 && src >= 128 && k == 1) x = (src >= 193 && src <= 208) ? ~0u : 0;
                        if (dst + k < 128) s[dst + k] = x, known[dst + k] = ok;
                    }
                } else {
                    forget(dst, 2);
                    if (op >= 36 && op <= 43) forget(126, 2);
                    scc_known = false;
                }
                break;
            }
            case SOPK: {
                u32 op = (w0 >> 23) & 0x1f, dst = (w0 >> 16) & 0x7f;
                if (op == 0) {
                    if (dst < 128) s[dst] = u32(std::int32_t(std::int16_t(w0 & 0xffff))), known[dst] = true;
                } else if (op != 3 && !(op >= 4 && op <= 14)) {
                    forget(dst, 1);
                }
                scc_known = false;
                break;
            }
            case SOPC: {  // a compare: SCC, if its operands are known
                u32 op = (w0 >> 16) & 0x7f;
                bool ok = op <= 15;
                u32 a = get(w0 & 0xff, in.lit, ok), b = get((w0 >> 8) & 0xff, in.lit, ok);
                std::int32_t ia = std::int32_t(a), ib = std::int32_t(b);
                switch (op) {
                    case 0: scc = ia == ib; break;
                    case 1: scc = ia != ib; break;
                    case 2: scc = ia > ib; break;
                    case 3: scc = ia >= ib; break;
                    case 4: scc = ia < ib; break;
                    case 5: scc = ia <= ib; break;
                    case 6: scc = a == b; break;
                    case 7: scc = a != b; break;
                    case 8: scc = a > b; break;
                    case 9: scc = a >= b; break;
                    case 10: scc = a < b; break;
                    case 11: scc = a <= b; break;
                    case 12: scc = !((a >> (b & 31)) & 1); break;
                    case 13: scc = (a >> (b & 31)) & 1; break;
                    default: ok = false;
                }
                scc_known = ok;
                break;
            }
            case SOP2: {  // worked out where its operands are known, as the CPU does them (shade.cpp's sop2)
                u32 op = (w0 >> 23) & 0x7f, dst = (w0 >> 16) & 0x7f, s0 = w0 & 0xff, s1 = (w0 >> 8) & 0xff;
                bool wide = (op >= 11 && op <= 29 && (op & 1)) || op == 31 || op == 33 || op == 35;
                bool ok = true, sets = op <= 9 || (op >= 14 && op <= 35) || op == 39 || op == 40;
                bool reads = op == 4 || op == 5 || op == 10 || op == 11;
                if (reads && !scc_known) ok = false;
                u64 r = 0;
                bool c = scc;
                if (wide) {
                    u64 a = get64(s0, in.lit, ok), b = get64(s1, in.lit, ok);
                    switch (op) {
                        case 11: r = scc ? a : b; break;
                        case 15: r = a & b; break;
                        case 17: r = a | b; break;
                        case 19: r = a ^ b; break;
                        case 21: r = a & ~b; break;
                        case 23: r = a | ~b; break;
                        case 31: r = a << (b & 63); break;
                        case 33: r = a >> (b & 63); break;
                        case 35: r = u64(std::int64_t(a) >> (b & 63)); break;
                        default: ok = false;
                    }
                    if (op != 11) c = r != 0;
                } else {
                    u32 a = get(s0, in.lit, ok), b = get(s1, in.lit, ok), x = 0;
                    switch (op) {
                        case 0: { u64 t = u64(a) + b; x = u32(t); c = t >> 32; break; }
                        case 1: x = a - b; c = b > a; break;
                        case 2: x = a + b; c = ((~(a ^ b)) & (a ^ x)) >> 31; break;
                        case 3: x = a - b; c = ((a ^ b) & (a ^ x)) >> 31; break;
                        case 4: { u64 t = u64(a) + b + scc; x = u32(t); c = t >> 32; break; }
                        case 5: { u64 t = u64(b) + scc; x = u32(a - t); c = t > a; break; }
                        case 6: c = std::int32_t(a) < std::int32_t(b); x = c ? a : b; break;
                        case 7: c = a < b; x = c ? a : b; break;
                        case 8: c = std::int32_t(a) > std::int32_t(b); x = c ? a : b; break;
                        case 9: c = a > b; x = c ? a : b; break;
                        case 10: x = scc ? a : b; break;
                        case 14: x = a & b; c = x != 0; break;
                        case 16: x = a | b; c = x != 0; break;
                        case 18: x = a ^ b; c = x != 0; break;
                        case 20: x = a & ~b; c = x != 0; break;
                        case 22: x = a | ~b; c = x != 0; break;
                        case 30: x = a << (b & 31); c = x != 0; break;
                        case 32: x = a >> (b & 31); c = x != 0; break;
                        case 34: x = u32(std::int32_t(a) >> (b & 31)); c = x != 0; break;
                        case 36: x = ((1u << (a & 31)) - 1) << (b & 31); break;
                        case 38: x = a * b; break;
                        case 39: {
                            u32 off = b & 31, width = (b >> 16) & 0x7f;
                            x = width ? (a >> off) & (width >= 32 ? ~0u : (1u << width) - 1) : 0;
                            c = x != 0;
                            break;
                        }
                        default: ok = false;
                    }
                    r = x;
                }
                u32 n = wide ? 2 : 1;
                if (ok) {
                    for (u32 k = 0; k < n; k++)
                        if (dst + k < 128) s[dst + k] = u32(r >> (32 * k)), known[dst + k] = true;
                    if (sets) scc = c, scc_known = true;
                } else {
                    // (s_bfm_b64, s_bfe_*64 and the rest not worked out here: two registers)
                    forget(dst, wide || op == 37 || op == 41 || op == 42 ? 2 : 1);
                    if (sets || op >= 41) scc_known = false;
                }
                break;
            }
            case SMRD: {
                u32 op = (w0 >> 22) & 0x1f, dst = (w0 >> 15) & 0x7f, base = ((w0 >> 9) & 0x3f) * 2;
                bool imm = (w0 >> 8) & 1;
                u32 off = w0 & 0xff;
                if (op > 12 || (op & 7) > 4) {
                    v.why = std::format("scalar memory op {}", op);
                    return v;
                }
                u32 count = 1u << (op & 7);
                bool ok = true;
                if (dynamic_load(in)) {
                    // the dwords at the offset, if it is known, else the whole buffer (the
                    // offset is checked against it in the shader); in U: where they are, the
                    // first one's index in the buffer, how many
                    u32 desc[4];
                    for (u32 k = 0; k < 4; k++) desc[k] = get(base + k, 0, ok);
                    if (!ok && dead) {
                        windows.push_back({v.u.size(), 0, 0});
                        v.u.insert(v.u.end(), {0, 0, 0});
                        forget(dst, count);
                        break;
                    }
                    if (!ok) {
                        v.why = "a scalar load through a buffer descriptor the shader works out";
                        return v;
                    }
                    bool known_offset = true;
                    u32 offset = get(off, 0, known_offset);
                    u64 buffer = desc[0] | (u64(desc[1] & 0xfff) << 32);
                    u32 stride = (desc[1] >> 16) & 0x3fff, first = 0, n = count;
                    if (known_offset) {
                        first = offset >> 2;
                    } else {
                        u64 bytes = stride ? u64(desc[2]) * stride : desc[2];
                        n = u32(std::min<u64>(bytes / 4, 1u << 20));
                        if (n > 16384 && dead) n = 0;
                        if (n > 16384) {
                            v.why = "a scalar load, by an offset the shader works out, from a buffer of more than 64 KiB";
                            return v;
                        }
                    }
                    windows.push_back({v.u.size(), buffer + u64(first) * 4, n});
                    v.u.push_back(0);
                    v.u.push_back(first);
                    v.u.push_back(n);
                    for (u32 k = 0; k < count; k++) {
                        u32 x = 0;
                        if (known_offset && mem.ok(buffer + u64(first + k) * 4, 4))
                            std::memcpy(&x, reinterpret_cast<const void*>(buffer + u64(first + k) * 4), 4);
                        if (dst + k < 128) s[dst + k] = x, known[dst + k] = known_offset;
                    }
                    break;
                }
                // (dwords in the instruction or its literal, bytes in an SGPR: as the CPU's smrd)
                u64 offset = imm ? u64(off) * 4 : off == 255 ? u64(in.lit) * 4 : get(off, in.lit, ok);
                u64 at;
                if (op >= 8) {  // through a buffer descriptor
                    u32 desc[4];
                    for (u32 k = 0; k < 4; k++) desc[k] = get(base + k, 0, ok);
                    at = (desc[0] | (u64(desc[1] & 0xfff) << 32)) + offset;
                } else {
                    at = ((s[base] | (u64(s[base + 1]) << 32)) & ~3ull) + offset;
                    ok = ok && known[base] && known[base + 1];
                }
                if (!ok && dead) {
                    v.u.insert(v.u.end(), count, 0u);
                    forget(dst, count);
                    break;
                }
                if (!ok) {
                    v.why = "a scalar load from an address the shader works out";
                    return v;
                }
                for (u32 k = 0; k < count; k++) {
                    u32 x = 0;
                    if (mem.ok(at + 4 * k, 4)) std::memcpy(&x, reinterpret_cast<const void*>(at + 4 * k), 4);
                    v.u.push_back(x);
                    if (dst + k < 128) s[dst + k] = x, known[dst + k] = true;
                }
                break;
            }
            case VOPC: forget(106, 2); break;
            case VOP2: {
                u32 op = (w0 >> 25) & 0x3f;
                if (op >= 0x25 && op <= 0x2a) forget(106, 2);
                if (op == 1) read_lane((w0 >> 17) & 0xff, (w0 & 0x1ff) - 256, (w0 >> 9) & 0xff, in.lit);
                if (op == 2) write_lane((w0 >> 17) & 0xff, (w0 >> 9) & 0xff, w0 & 0x1ff, in.lit);
                break;
            }
            case VOP3: {
                u32 op = (w0 >> 17) & 0x1ff, w1 = in.w1;
                if (op == 0x101) read_lane(w0 & 0xff, (w1 & 0x1ff) - 256, (w1 >> 9) & 0x1ff, in.lit);
                else if (op == 0x102) write_lane(w0 & 0xff, (w1 >> 9) & 0x1ff, w1 & 0x1ff, in.lit);
                else if (op < 0x100 || (op >= 0x125 && op <= 0x12a) || op == 0x16d || op == 0x182)
                    forget(op >= 0x125 && op != 0x182 ? (w0 >> 8) & 0x7f : w0 & 0xff, 2);
                break;
            }
            case VOP1:
                if (((w0 >> 9) & 0xff) == 2) forget((w0 >> 17) & 0xff, 1);  // v_readfirstlane_b32
                break;
            case MIMG: {
                u32 srsrc = ((in.w1 >> 16) & 0x1f) * 4, ssamp = ((in.w1 >> 21) & 0x1f) * 4;
                u32 op = (w0 >> 18) & 0x7f;
                if (compute && op == 8) {  // image_store: a store into the image's memory, a texel an element
                    u32 t[8];
                    bool ok = true;
                    for (u32 k = 0; k < 8; k++) t[k] = get(srsrc + k, 0, ok);
                    if (!ok) {
                        v.why = "an image descriptor the shader works out";
                        return v;
                    }
                    u64 base = ((u64(t[0]) | (u64(t[1] & 0xff) << 32)) << 8) & ((u64(1) << 44) - 1);  // (44 bits, as shade.cpp's Image)
                    u32 dfmt = (t[1] >> 20) & 0x3f, nfmt = (t[1] >> 26) & 0xf, tiling = (t[3] >> 20) & 0x1f, type = (t[3] >> 28) & 0xf;
                    u32 width = (t[2] & 0x3fff) + 1, height = ((t[2] >> 14) & 0x3fff) + 1, pitch = std::max(((t[4] >> 13) & 0x3fff) + 1, width);
                    bool micro = tiling == 5 || tiling == 9 || tiling == 13 || tiling == 19;
                    u32 bpp = dfmt < 16 && nfmt < 8 ? element_bytes(dfmt, nfmt) : 0;
                    if (type != 9 || micro || !bpp) {
                        v.why = std::format("image stores of type {}, tile mode {}, format {}", type, tiling, dfmt);
                        return v;
                    }
                    Values::Buffer b;
                    b.v[0] = u32(base);
                    b.v[1] = u32((base >> 32) & 0xfff) | (bpp << 16);
                    b.v[2] = pitch * height;
                    b.v[3] = 4 | (5 << 3) | (6 << 6) | (7 << 9);
                    b.dfmt = dfmt, b.nfmt = nfmt, b.width = width, b.height = height, b.pitch = pitch;
                    v.stores.push_back(b);
                    break;
                }
                bool sampled = op >= 32;
                Values::Image im;
                im.compare = op >= 32 && op < 96 && (((op - 32) & 31) & 8);
                bool ok = true;
                for (u32 k = 0; k < 8; k++) im.t[k] = get(srsrc + k, 0, ok);
                if (sampled)
                    for (u32 k = 0; k < 4; k++) im.s[k] = get(ssamp + k, 0, ok);
                if (!ok) {
                    v.why = "an image descriptor the shader works out";
                    return v;
                }
                v.images.push_back(im);
                break;
            }
            case MUBUF: case MTBUF: {
                bool typed = in.enc == MTBUF;
                u32 op = typed ? (w0 >> 16) & 7 : (w0 >> 18) & 0x7f;
                if (op > 3 && (typed || op > 7)) {
                    v.why = std::format("{} op {}", typed ? "MTBUF" : "MUBUF", op);
                    return v;
                }
                Values::Buffer b;
                bool ok = true;
                u32 srsrc = ((in.w1 >> 16) & 0x1f) * 4;
                for (u32 k = 0; k < 4; k++) b.v[k] = get(srsrc + k, 0, ok);
                b.offset = (w0 & 0xfff) + get(in.w1 >> 24, 0, ok);
                b.dfmt = typed ? (w0 >> 19) & 0xf : (b.v[3] >> 15) & 15;
                b.nfmt = typed ? (w0 >> 23) & 7 : (b.v[3] >> 12) & 7;
                if (!ok) {
                    v.why = "a buffer descriptor the shader works out";
                    return v;
                }
                (op > 3 ? v.stores : v.buffers).push_back(b);
                break;
            }
            default: break;
        }
    }
    for (const Window& w : windows) {
        v.u[w.header] = u32(v.u.size());
        for (u32 k = 0; k < w.n; k++) {
            u32 x = 0;
            if (mem.ok(w.at + 4 * k, 4)) std::memcpy(&x, reinterpret_cast<const void*>(w.at + 4 * k), 4);
            v.u.push_back(x);
        }
    }
    return v;
}

std::string PsState::key() const {
    std::string k = std::format("{}:{:x}:{:x}:{:x}:{}:{:x}:{:x}:{:x}", user_count, ena, addr, col_format, barycentric, add_tid, targets,
                                db_shader & 0x107);
    for (u32 c : input_cntl) k += std::format(":{:x}", c);
    for (size_t i = 0; i < image_types.size(); i++) k += std::format(":t{}{}", image_types[i], unnormalized[i] ? "u" : "");
    for (u32 c : compare) k += std::format(":c{:x}", c);
    for (u32 s : image_slot) k += std::format(":s{}", s);
    for (bool b : integer) k += b ? ":i" : ":f";
    for (u32 s : buffer_slot) k += std::format(":b{}", s);
    return k;
}

std::string VsState::key() const {
    std::string k = std::format("{}:{}:{:x}:{}:{}:{}", user_count, attributes, add_tid, step_rate[0], step_rate[1], domain);
    for (u32 c : input_cntl) k += std::format(":{:x}", c);
    return k;
}

// ---- GLSL ----

namespace {

struct Writer {
    const PsState& st;
    bool vertex = false;  // a vertex shader (else a pixel shader)
    const CsState* cs = nullptr;  // a compute shader's
    bool domain = false;  // a domain shader: its LDS reads from the buffer BL (lds_op)
    u32 store = 0;  // the next buffer store's
    bool scc_lanes = false;  // scc was last set by an operation on lane masks: it differs from lane to lane

    // Values the same in every lane that is on (uniform), for the branches on vcc. A vector op
    // whose sources are all uniform also writes its result, unmasked, to a shadow (vu<n>),
    // which every invocation then holds, on or not; a comparison of them into vcc writes vccu.
    struct Uniform {
        std::set<u32> vgprs;  // VGPRs whose shadows hold what every lane that is on has
        std::set<u32> varying;  // SGPRs (and m0) that may differ from lane to lane: lane masks
        bool vcc = false;  // vcc from a comparison of uniform values (vccu)
    } uni;
    std::map<u64, Uniform> uni_at;  // at each label, what is uniform on every branch to it
    // The loops open where the code is, outermost first: each a GLSL loop, which a backward
    // branch goes round (skip = its id) and anything else leaves
    struct Loop {
        u64 head = 0, end = 0;
        u32 id = 0;
        bool divergent = false;  // lanes leave it each on its own
        std::set<u32> varying;  // the SGPRs taken as differing from lane to lane in it
    };
    std::vector<Loop> open_loops;
    u32 loop_count = 0;
    bool shadow = false;  // writing an op as uniform: VGPR sources are their shadows
    bool varying_read = false;  // a source of this instruction may differ from lane to lane
    bool vccu_set = false;  // this instruction wrote vccu
    std::vector<u32> s_written, v_written, v_shadowed;  // this instruction's destinations, and shadows
    std::set<u32> shadows;  // the shadows used
    std::string body, why;
    u32 slot = 16;  // the next scalar load's place in U
    u32 image = 0;  // the next image instruction's binding
    u32 buffer = 0;  // the next buffer load's
    u32 buffers = 0;  // the buffers they read (fewer, if loads share them)
    std::vector<u32> image_loads, array_loads;  // a compute shader's loads: of kept memory, and of unpacked elements
    std::set<u32> raw_loads;  // which of the arrays are memory as it is
    bool depth_out = false;  // a pixel shader's: it exports the pixel's depth
    // VGPRs used as lanes (v_writelane_b32), each an array ln<n> of them, until written as a
    // value (a compiler's spill slot, its register then used again); and all that were
    std::set<u32> lane_regs, lane_arrays;

    // A store's value as the uvec4 written to a uint image (its texel the element as in
    // memory), from its components' registers, as the CPU's interpreter packs them
    std::string pack(u32 dfmt, u32 nfmt, const std::string c[4]) {
        auto F = [&](int k) { return "uintBitsToFloat(" + c[k] + ")"; };
        bool any = nfmt == 4 || nfmt == 5 || nfmt == 7;
        if (dfmt == 10 && nfmt == 0)
            return std::format("uvec4(unorm8({}) | (unorm8({}) << 8) | (unorm8({}) << 16) | (unorm8({}) << 24), 0u, 0u, 0u)", c[0], c[1], c[2], c[3]);
        if (dfmt == 4 && any) return std::format("uvec4({}, 0u, 0u, 0u)", c[0]);
        if (dfmt == 11 && any) return std::format("uvec4({}, {}, 0u, 0u)", c[0], c[1]);
        if (dfmt == 14 && any) return std::format("uvec4({}, {}, {}, {})", c[0], c[1], c[2], c[3]);
        if (dfmt == 12 && nfmt == 7)
            return std::format("uvec4(f2h({}) | (f2h({}) << 16), f2h({}) | (f2h({}) << 16), 0u, 0u)", F(0), F(1), F(2), F(3));
        if (dfmt == 5 && nfmt == 7) return std::format("uvec4(f2h({}) | (f2h({}) << 16), 0u, 0u, 0u)", F(0), F(1));
        if (dfmt == 6 && nfmt == 7)
            return std::format("uvec4(sf_pack({}, 11) | (sf_pack({}, 11) << 11) | (sf_pack({}, 10) << 22), 0u, 0u, 0u)", F(0), F(1), F(2));
        fail(std::format("buffer stores of format {}, number type {}", dfmt, nfmt));
        return {};
    }
    // A texel read from a uint image, as the CPU's interpreter unpacks the element (before
    // dst_sel): its components' bits
    std::string unpack(u32 dfmt, u32 nfmt, const std::string& texel) {
        bool integer = nfmt == 4 || nfmt == 5, any = integer || nfmt == 7;
        std::string one = integer ? "1u" : "0x3f800000u", t = "(" + texel + ")";
        if (dfmt == 10 && nfmt == 0)
            return std::format("uvec4(floatBitsToUint(float({0}.x & 255u) / 255.0), floatBitsToUint(float(({0}.x >> 8) & 255u) / 255.0), "
                               "floatBitsToUint(float(({0}.x >> 16) & 255u) / 255.0), floatBitsToUint(float({0}.x >> 24) / 255.0))", t);
        if (dfmt == 4 && any) return std::format("uvec4({}.x, 0u, 0u, {})", t, one);
        if (dfmt == 11 && any) return std::format("uvec4({0}.x, {0}.y, 0u, {1})", t, one);
        if (dfmt == 14 && any) return t;
        if (dfmt == 12 && nfmt == 7)
            return std::format("uvec4(floatBitsToUint(h2f({0}.x & 0xffffu)), floatBitsToUint(h2f({0}.x >> 16)), floatBitsToUint(h2f({0}.y & 0xffffu)), "
                               "floatBitsToUint(h2f({0}.y >> 16)))", t);
        if (dfmt == 5 && nfmt == 7)
            return std::format("uvec4(floatBitsToUint(h2f({0}.x & 0xffffu)), floatBitsToUint(h2f({0}.x >> 16)), 0u, 0x3f800000u)", t);
        if (dfmt == 6 && nfmt == 7)
            return std::format("uvec4(sf_unpack({0}.x & 0x7ffu, 11), sf_unpack(({0}.x >> 11) & 0x7ffu, 11), sf_unpack({0}.x >> 22, 10), 0x3f800000u)", t);
        fail(std::format("buffer loads of format {}, number type {}", dfmt, nfmt));
        return {};
    }
    u32 attrs = 0;  // how many attributes are read
    std::string interp[32];  // each attribute's interpolation qualifier
    bool outputs[8] = {};
    std::set<u32> vgprs;

    explicit Writer(const PsState& s) : st(s) {}

    void fail(const std::string& w) {
        if (why.empty()) why = w;
    }
    void line(const std::string& s) { body += "    " + s + "\n"; }

    // A 32-bit source operand, as a uint expression
    std::string src(u32 code, u32 lit) {
        if (code >= 256) {
            if (lane_regs.count(code - 256)) fail("a vector register used both as lanes and as a value");
            vgprs.insert(code - 256);
            if (!uni.vgprs.count(code - 256)) varying_read = true;
            else if (shadow) return std::format("vu{}", code - 256);
            return std::format("v{}", code - 256);
        }
        if (code <= 192 && code >= 128) return std::format("{}u", code - 128);
        if (code >= 193 && code <= 208) return hex(u32(192 - int(code)));
        if (code >= 240 && code <= 247) return hex(inline_float(code));
        if (code == 106 || code == 107 || code == 126 || code == 127 || code == 251 || code == 252 ||
            (code == 253 && scc_lanes) || uni.varying.count(code))
            varying_read = true;
        switch (code) {
            case 251: return "(vcc_lo == 0u ? 1u : 0u)";
            case 252: return "(exec_lo == 0u ? 1u : 0u)";
            case 253: return "(scc ? 1u : 0u)";
            case 255: return hex(lit);
            default: break;
        }
        std::string r = sreg(code);
        if (r.empty()) fail(std::format("operand {}", code));
        return r.empty() ? "0u" : r;
    }
    // The high half of a 64-bit scalar operand
    std::string src_hi(u32 code, u32 lit) {
        if (code < 128) return src(code + 1, lit);
        if (code >= 193 && code <= 208) return "0xffffffffu";
        return "0u";
    }
    std::string fsrc(u32 code, u32 lit, bool abs, bool neg) {
        std::string x = "uintBitsToFloat(" + src(code, lit) + ")";
        if (abs) x = "abs(" + x + ")";
        if (neg) x = "(-" + x + ")";
        return x;
    }
    std::string sdst(u32 code) {
        std::string r = sreg(code);
        if (r.empty()) fail(std::format("destination {}", code));
        s_written.push_back(code);
        return r.empty() ? "dummy" : r;
    }
    std::string vdst(u32 v) {
        lane_regs.erase(v);
        vgprs.insert(v);
        v_written.push_back(v);
        return std::format("v{}", v);
    }
    // A vector result, written where exec is set (and to its shadow, if uniform)
    void vwrite(u32 v, const std::string& expr) {
        line(std::format("{{ uint r = {}; if (exec_lo != 0u) {} = r;{} }}", expr, vdst(v), shadow_write(v)));
    }
    std::string shadow_write(u32 v) {
        if (!shadow) return "";
        shadows.insert(v);
        v_shadowed.push_back(v);
        return std::format(" vu{} = r;", v);
    }
    // A lane mask, from a condition, into an SGPR pair (inactive lanes' bits are 0)
    void mask_write(u32 code, const std::string& cond) {
        std::string lo = sdst(code), hi = sdst(code + 1);
        std::string u;
        if (shadow && code == 106) u = " vccu = c;", vccu_set = true;
        line(std::format("{{ bool c = {}; uint m = (exec_lo != 0u && c) ? 0xffffffffu : 0u; {} = m; {} = m;{} }}", cond, lo, hi, u));
    }

    std::map<u64, u32> labels;  // each branch's target, numbered from 1
    u32 label(u64 at) {
        auto [it, added] = labels.emplace(at, u32(labels.size() + 1));
        return it->second;
    }

    void scalar(const Inst& in);
    void vector(const Inst& in);
    void interp_op(const Inst& in);
    void image_op(const Inst& in);
    void buffer_op(const Inst& in);
    void export_op(const Inst& in);
    void swizzle_op(const Inst& in);
    void lds_op(const Inst& in);
    bool quad = false;  // quad operations used (GL_KHR_shader_subgroup_quad)
};

// ds_swizzle_b32 vdst, vaddr, quad mode: lane i of each quad takes the value of lane
// (pattern >> 2i) & 3 of its quad. The lanes of a subgroup's quad are the same four (in a
// pixel shader, the 2x2 pixels in the same order: top left, top right, bottom left, bottom
// right), helpers included; exec doesn't change which lanes are read.
void Writer::swizzle_op(const Inst& in) {
    if (vertex || cs) {
        fail("ds_swizzle_b32 outside a pixel shader");
        return;
    }
    u32 pattern = in.w0 & 0xff, d = in.w1 >> 24;
    std::string a = src(256 + (in.w1 & 0xff), 0);
    quad = true;
    u32 s0 = pattern & 3;
    if (pattern == s0 * 0x55) {  // every lane the same one
        vwrite(d, std::format("subgroupQuadBroadcast({}, {}u)", a, s0));
        return;
    }
    line(std::format("{{ uint x = {}; uint q[4] = uint[4](subgroupQuadBroadcast(x, 0u), subgroupQuadBroadcast(x, 1u), "
                     "subgroupQuadBroadcast(x, 2u), subgroupQuadBroadcast(x, 3u)); "
                     "uint r = q[({}u >> (2u * (gl_SubgroupInvocationID & 3u))) & 3u]; if (exec_lo != 0u) {} = r; }}",
                     a, pattern, vdst(d)));
}

// A domain shader's LDS reads (ds_read_b32, read2, read2st64, and the same of 64 bits): from
// BL, its group's LDS (64 KiB, from ldsbase, in dwords), where the CPU ran the LS and the HS
void Writer::lds_op(const Inst& in) {
    if (!domain) {
        fail("LDS instructions");
        return;
    }
    u32 op = (in.w0 >> 18) & 0xff, off0 = in.w0 & 0xff, off1 = (in.w0 >> 8) & 0xff;
    u32 d = in.w1 >> 24;
    std::string a = src(256 + (in.w1 & 0xff), 0);
    auto at = [&](u32 bytes) {  // the dword at address a + bytes
        return std::format("lds_read({} + {}u)", a, bytes);
    };
    switch (op) {
        case 54: vwrite(d, at(off0 | (off1 << 8))); break;
        case 55: case 56: {
            u32 unit = op == 55 ? 4 : 256;
            line(std::format("{{ uint r0 = {}, r1 = {}; if (exec_lo != 0u) {{ {} = r0; {} = r1; }} }}", at(off0 * unit), at(off1 * unit),
                             vdst(d), vdst(d + 1)));
            break;
        }
        case 118: {
            u32 o = off0 | (off1 << 8);
            line(std::format("{{ uint r0 = {}, r1 = {}; if (exec_lo != 0u) {{ {} = r0; {} = r1; }} }}", at(o), at(o + 4), vdst(d), vdst(d + 1)));
            break;
        }
        case 119: case 120: {
            u32 unit = op == 119 ? 8 : 512;
            line(std::format("{{ uint r0 = {}, r1 = {}, r2 = {}, r3 = {}; if (exec_lo != 0u) {{ {} = r0; {} = r1; {} = r2; {} = r3; }} }}",
                             at(off0 * unit), at(off0 * unit + 4), at(off1 * unit), at(off1 * unit + 4), vdst(d), vdst(d + 1), vdst(d + 2),
                             vdst(d + 3)));
            break;
        }
        default: fail("LDS instructions");
    }
}

void Writer::scalar(const Inst& in) {
    u32 w0 = in.w0;
    switch (in.enc) {
        case SOPP: {
            u32 op = (w0 >> 16) & 0x7f;
            if (op == 1 || op == 0 || op == 12 || (op >= 13 && op <= 17) || op == 19 || op == 20 || op == 21) return;
            if (op == 8) return;  // s_cbranch_execz: gone through (above)
            if (is_branch(in)) {
                u64 to = branch_target(in);
                bool back = to <= in.at;
                // the loops the branch leaves (forward, past their ends), and the one it goes round
                Loop* round = nullptr;
                for (Loop& l : open_loops)
                    if (back && l.head == to) round = &l;
                auto leaving = [&](bool each_lane) {
                    for (Loop& l : open_loops)
                        if (to > l.end) l.divergent = l.divergent || each_lane;
                };
                std::string c;
                if (op == 9) {  // s_cbranch_execnz, back: each lane goes round while it is on
                    if (!round) {
                        fail("a branch taken when exec isn't 0, forward");
                        return;
                    }
                    round->divergent = true;
                    c = "exec_lo != 0u";
                } else if ((op == 4 || op == 5) && scc_lanes) {
                    // scc from lane masks: scc0 is taken when no lane's bit is left. Forward,
                    // inside the loops it is in, it only saves the time, and is gone through;
                    // out of a loop, each lane leaves when its own bit is gone, as a lane
                    // whose bit is gone does nothing more in the loop on the console
                    bool out = std::any_of(open_loops.begin(), open_loops.end(), [&](const Loop& l) { return to > l.end; });
                    if (op == 4 && !back && !out) return;
                    if (op == 5 || back) {
                        fail("a branch on scc1, or backward, from lane masks");
                        return;
                    }
                    leaving(true);
                    c = "!scc";
                } else {
                    // vcc from comparing uniform values: the same in every lane that is on, and
                    // vccu says it in every invocation
                    if (op >= 6 && !uni.vcc) {
                        fail("a branch on vcc that differs from lane to lane");
                        return;
                    }
                    static const char* cond[] = {"", "", "true", "", "!scc", "scc", "!vccu", "vccu"};
                    c = cond[op];
                }
                u32 n;
                if (back) {
                    n = round->id;
                } else {
                    n = label(to);
                    // what is uniform at the label: what is on every way there
                    if (auto it = uni_at.find(to); it == uni_at.end()) {
                        uni_at[to] = uni;
                    } else {
                        std::erase_if(it->second.vgprs, [&](u32 v) { return !uni.vgprs.count(v); });
                        it->second.varying.insert(uni.varying.begin(), uni.varying.end());
                        it->second.vcc = it->second.vcc && uni.vcc;
                    }
                }
                line(std::format("if ({}) skip = {}u;", c, n));
                line("}");
                line("if (skip == 0u) {");
                return;
            }
            fail(std::format("SOPP op {}", op));
            return;
        }
        case SOPK: {
            u32 op = (w0 >> 23) & 0x1f, dst = (w0 >> 16) & 0x7f;
            u32 imm = u32(std::int32_t(std::int16_t(w0 & 0xffff)));
            if (op == 0) line(std::format("{} = {};", sdst(dst), hex(imm)));
            else if (op == 15) line(std::format("{{ int a = int({0}), b = int({1}); int r = a + b; {0} = uint(r); scc = (a >= 0) == (b >= 0) && (r >= 0) != (a >= 0); }}", sdst(dst), hex(imm)));
            else if (op == 16) line(std::format("{0} = uint(int({0}) * int({1}));", sdst(dst), hex(imm)));
            else fail(std::format("SOPK op {}", op));
            return;
        }
        case SOP1: {
            u32 op = (w0 >> 8) & 0xff, dst = (w0 >> 16) & 0x7f, s0 = w0 & 0xff;
            std::string a = src(s0, in.lit);
            switch (op) {
                case 3: line(std::format("{} = {};", sdst(dst), a)); return;
                case 33: return;  // s_swappc_b64: the fetch shader follows, put in its place
                case 4: line(std::format("{{ uint lo = {}, hi = {}; {} = lo; {} = hi; }}", a, src_hi(s0, in.lit), sdst(dst), sdst(dst + 1))); return;
                case 7: line(std::format("{} = ~{}; scc = {} != 0u;", sdst(dst), a, sdst(dst))); return;
                case 8: line(std::format("{{ uint lo = ~{}, hi = ~{}; {} = lo; {} = hi; scc = (lo | hi) != 0u; }}", a, src_hi(s0, in.lit), sdst(dst), sdst(dst + 1))); return;
                case 10:
                    // whole quad mode: a lane is on if any lane of its 2x2 quad is. Each
                    // invocation's quad has at least one pixel covered, so from exec it is all.
                    if (s0 != 126) fail("s_wqm_b64 of something other than exec");
                    line(std::format("{} = 0xffffffffu; {} = 0xffffffffu; scc = true;", sdst(dst), sdst(dst + 1)));
                    return;
                default: break;
            }
            if (op >= 36 && op <= 43) {  // s_<op>_saveexec_b64: the old exec out, exec = s0 <op> exec
                static const char* f[] = {"a & e", "a | e", "a ^ e", "a & ~e", "a | ~e", "~(a & e)", "~(a | e)", "~(a ^ e)"};
                line(std::format("{{ uint a = {}, e = exec_lo; {} = exec_lo; {} = exec_hi; exec_lo = {}; exec_hi = exec_lo; scc = exec_lo != 0u; }}",
                                 a, sdst(dst), sdst(dst + 1), f[op - 36]));
                s_written.push_back(126);
                varying_read = true;  // (the old exec)
                return;
            }
            fail(std::format("SOP1 op {}", op));
            return;
        }
        case SOP2: {
            u32 op = (w0 >> 23) & 0x7f, dst = (w0 >> 16) & 0x7f, s0 = w0 & 0xff, s1 = (w0 >> 8) & 0xff;
            std::string a = src(s0, in.lit), b = src(s1, in.lit), d = sdst(dst);
            static const char* bit[] = {"a & b", "a | b", "a ^ b", "a & ~b", "a | ~b", "~(a & b)", "~(a | b)", "~(a ^ b)"};
            if (op >= 14 && op <= 29) {
                const char* f = bit[(op - 14) / 2];
                if (op & 1)
                    line(std::format("{{ uint a = {}, b = {}; uint lo = {}; a = {}; b = {}; uint hi = {}; {} = lo; {} = hi; scc = (lo | hi) != 0u; }}",
                                     a, b, f, src_hi(s0, in.lit), src_hi(s1, in.lit), f, d, sdst(dst + 1)));
                else
                    line(std::format("{{ uint a = {}, b = {}; {} = {}; scc = {} != 0u; }}", a, b, d, f, d));
                return;
            }
            switch (op) {
                case 0: line(std::format("{{ uint a = {}, b = {}; {} = a + b; scc = a + b < a; }}", a, b, d)); return;
                case 1: line(std::format("{{ uint a = {}, b = {}; {} = a - b; scc = b > a; }}", a, b, d)); return;
                case 2: case 3:
                    line(std::format("{{ int a = int({}), b = int({}); int r = a {} b; {} = uint(r); scc = {}; }}", a, b, op == 2 ? "+" : "-", d,
                                     op == 2 ? "(a >= 0) == (b >= 0) && (r >= 0) != (a >= 0)" : "(a >= 0) != (b >= 0) && (r >= 0) != (a >= 0)"));
                    return;
                case 6: line(std::format("{{ int a = int({}), b = int({}); scc = a < b; {} = uint(min(a, b)); }}", a, b, d)); return;
                case 7: line(std::format("{{ uint a = {}, b = {}; scc = a < b; {} = min(a, b); }}", a, b, d)); return;
                case 8: line(std::format("{{ int a = int({}), b = int({}); scc = a > b; {} = uint(max(a, b)); }}", a, b, d)); return;
                case 9: line(std::format("{{ uint a = {}, b = {}; scc = a > b; {} = max(a, b); }}", a, b, d)); return;
                case 10: line(std::format("{} = scc ? {} : {};", d, a, b)); return;
                case 11: line(std::format("{{ uint lo = scc ? {} : {}, hi = scc ? {} : {}; {} = lo; {} = hi; }}", a, b, src_hi(s0, in.lit), src_hi(s1, in.lit), d, sdst(dst + 1))); return;
                case 30: line(std::format("{{ uint r = {} << ({} & 31u); {} = r; scc = r != 0u; }}", a, b, d)); return;
                case 32: line(std::format("{{ uint r = {} >> ({} & 31u); {} = r; scc = r != 0u; }}", a, b, d)); return;
                case 34: line(std::format("{{ uint r = uint(int({}) >> int({} & 31u)); {} = r; scc = r != 0u; }}", a, b, d)); return;
                case 36: line(std::format("{} = ((1u << ({} & 31u)) - 1u) << ({} & 31u);", d, a, b)); return;
                case 38: line(std::format("{} = uint(int({}) * int({}));", d, a, b)); return;
                case 39: line(std::format("{{ uint a = {}, b = {}; uint o = b & 31u, w = (b >> 16) & 127u; uint r = w == 0u ? 0u : w >= 32u ? a >> o : (a >> o) & ((1u << w) - 1u); {} = r; scc = r != 0u; }}", a, b, d)); return;
                default: fail(std::format("SOP2 op {}", op)); return;
            }
        }
        case SOPC: {
            u32 op = (w0 >> 16) & 0x7f;
            std::string a = src(w0 & 0xff, in.lit), b = src((w0 >> 8) & 0xff, in.lit);
            static const char* cmp[] = {"==", "!=", ">", ">=", "<", "<="};
            if (op <= 5) line(std::format("scc = int({}) {} int({});", a, cmp[op], b));
            else if (op <= 11) line(std::format("scc = {} {} {};", a, cmp[op - 6], b));
            else if (op == 12 || op == 13) line(std::format("scc = (({} >> ({} & 31u)) & 1u) == {}u;", a, b, op - 12));
            else fail(std::format("SOPC op {}", op));
            return;
        }
        case SMRD: {
            u32 op = (w0 >> 22) & 0x1f, dst = (w0 >> 15) & 0x7f;
            u32 count = 1u << (op & 7);
            if (dynamic_load(in)) {  // from the buffer's dwords in U (evaluate), by the offset
                std::string l = std::format("{{ uint at = U[{}], o = ({} >> 2u) - U[{}], n = U[{}];", slot, src(w0 & 0xff, in.lit), slot + 1, slot + 2);
                for (u32 k = 0; k < count; k++) l += std::format(" {} = o + {}u < n ? U[at + o + {}u] : 0u;", sdst(dst + k), k, k);
                line(l + " }");
                slot += 3;
                return;
            }
            for (u32 k = 0; k < count; k++) line(std::format("{} = U[{}];", sdst(dst + k), slot + k));
            slot += count;
            return;
        }
        default: break;
    }
}

// A 32-bit vector op's result (VOP3 numbering), from its sources as floats (fa, fb, fc) or
// uints (a, b, c) and what its destination held (d); empty if not done here
std::string alu(u32 op, bool& is_float) {
    is_float = true;
    switch (op) {
        case 0x103: return "fa + fb";
        case 0x104: return "fa - fb";
        case 0x105: return "fb - fa";
        case 0x106: return "((fa == 0.0 || fb == 0.0) ? 0.0 : fa * fb) + uintBitsToFloat(d)";
        case 0x107: return "(fa == 0.0 || fb == 0.0) ? 0.0 : fa * fb";
        case 0x108: return "fa * fb";
        case 0x10f: return "min(fa, fb)";
        case 0x110: return "max(fa, fb)";
        case 0x11f: return "fa * fb + uintBitsToFloat(d)";
        case 0x12b: return "ldexp(fa, int(b))";
        case 0x140: return "((fa == 0.0 || fb == 0.0) ? 0.0 : fa * fb) + fc";
        case 0x141: return "fa * fb + fc";
        case 0x14b: case 0x16f: return "fma(fa, fb, fc)";
        case 0x144: return "float(cube_face(fa, fb, fc))";
        case 0x145: return "cube_sc(fa, fb, fc)";
        case 0x146: return "cube_tc(fa, fb, fc)";
        case 0x147: return "2.0 * cube_ma(fa, fb, fc)";
        case 0x151: return "min(min(fa, fb), fc)";
        case 0x154: return "max(max(fa, fb), fc)";
        case 0x157: return "max(min(fa, fb), min(max(fa, fb), fc))";
        case 0x185: return "float(int(a))";
        case 0x186: return "float(a)";
        case 0x18b: return "h2f(a & 0xffffu)";
        case 0x191: case 0x192: case 0x193: case 0x194: return std::format("float((a >> {}u) & 255u)", 8 * (op - 0x191));
        case 0x1a0: return "min(fa - floor(fa), uintBitsToFloat(0x3f7fffffu))";
        case 0x1a1: return "trunc(fa)";
        case 0x1a2: return "ceil(fa)";
        case 0x1a3: return "roundEven(fa)";
        case 0x1a4: return "floor(fa)";
        case 0x1a5: return "exp2(fa)";
        case 0x1a7: return "log2(fa)";
        case 0x1a8: case 0x1a9: case 0x1aa: case 0x1ab: return "1.0 / fa";  // (the clamped and legacy forms as the plain)
        case 0x1ac: case 0x1ad: case 0x1ae: return "inversesqrt(fa)";
        case 0x1b3: return "sqrt(fa)";
        case 0x1b5: return "sin(fa * 6.28318530718)";
        case 0x1b6: return "cos(fa * 6.28318530718)";
        default: break;
    }
    is_float = false;
    switch (op) {
        case 0x109: return "uint(bitfieldExtract(int(a), 0, 24) * bitfieldExtract(int(b), 0, 24))";
        case 0x10b: return "(a & 0xffffffu) * (b & 0xffffffu)";
        case 0x10d: return "fa < fb ? a : b";
        case 0x10e: return "fa >= fb ? a : b";
        case 0x111: return "uint(min(int(a), int(b)))";
        case 0x112: return "uint(max(int(a), int(b)))";
        case 0x113: return "min(a, b)";
        case 0x114: return "max(a, b)";
        case 0x115: return "a >> (b & 31u)";
        case 0x116: return "b >> (a & 31u)";
        case 0x117: return "uint(int(a) >> int(b & 31u))";
        case 0x118: return "uint(int(b) >> int(a & 31u))";
        case 0x119: return "a << (b & 31u)";
        case 0x11a: return "b << (a & 31u)";
        case 0x11b: return "a & b";
        case 0x11c: return "a | b";
        case 0x11d: return "a ^ b";
        case 0x11e: return "((1u << (a & 31u)) - 1u) << (b & 31u)";
        case 0x122: return "uint(bitCount(a)) + b";
        case 0x12f: return "f2h_rtz(fa) | (f2h_rtz(fb) << 16)";
        case 0x142: return "uint(bitfieldExtract(int(a), 0, 24) * bitfieldExtract(int(b), 0, 24)) + c";  // v_mad_i32_i24
        case 0x143: return "(a & 0xffffffu) * (b & 0xffffffu) + c";
        case 0x148: return "(c & 31u) == 0u ? 0u : bitfieldExtract(a, int(b & 31u), int(min(c & 31u, 32u - (b & 31u))))";
        case 0x149: return "(c & 31u) == 0u ? 0u : uint(bitfieldExtract(int(a >> (b & 31u)), 0, int(c & 31u)))";
        case 0x14a: return "(a & b) | (~a & c)";
        case 0x153: return "min(min(a, b), c)";
        case 0x156: return "max(max(a, b), c)";
        case 0x169: return "a * b";
        case 0x16b: return "uint(int(a) * int(b))";
        case 0x181: return "a";
        case 0x187: return "isnan(fa) || fa <= 0.0 ? 0u : fa >= 4294967295.0 ? 0xffffffffu : uint(fa)";
        case 0x188: return "isnan(fa) ? 0u : fa <= -2147483648.0 ? 0x80000000u : fa >= 2147483647.0 ? 0x7fffffffu : uint(int(fa))";
        case 0x18a: return "f2h(fa)";
        case 0x18c: return "uint(int(floor(fa + 0.5)))";
        case 0x18d: return "uint(int(floor(fa)))";
        case 0x1b7: return "~a";
        case 0x1b8: return "bitfieldReverse(a)";
        default: return {};
    }
}

bool float_op_float_sources(u32 op) {  // whether abs/neg apply (the float ops)
    bool f;
    (void)alu(op, f);
    return f || op == 0x10d || op == 0x10e || op == 0x12f || op == 0x187 || op == 0x188 || op == 0x18a ||
           op == 0x18c || op == 0x18d;
}

void Writer::vector(const Inst& in) {
    u32 w0 = in.w0, w1 = in.w1;
    u32 op = 0, vd = 0, sd = 106, srcs[3] = {0, 0, 106}, abs = 0, neg = 0, omod = 0;
    bool clamp = false;
    u32 lit = in.lit;
    switch (in.enc) {
        case VOP1:
            op = 0x180 + ((w0 >> 9) & 0xff);
            vd = (w0 >> 17) & 0xff;
            srcs[0] = w0 & 0x1ff;
            break;
        case VOPC:
            op = (w0 >> 17) & 0xff;
            srcs[0] = w0 & 0x1ff;
            srcs[1] = 256 + ((w0 >> 9) & 0xff);
            break;
        case VOP2: {
            u32 o = (w0 >> 25) & 0x3f;
            op = 0x100 + o;
            vd = (w0 >> 17) & 0xff;
            srcs[0] = w0 & 0x1ff;
            srcs[1] = 256 + ((w0 >> 9) & 0xff);
            if (o == 32) {  // v_madmk_f32: src0 * K + vsrc1
                op = 0x141;
                srcs[2] = srcs[1];
                srcs[1] = 255;
            } else if (o == 33) {  // v_madak_f32: src0 * vsrc1 + K
                op = 0x141;
                srcs[2] = 255;
            }
            break;
        }
        default: {  // VOP3
            op = (w0 >> 17) & 0x1ff;
            srcs[0] = w1 & 0x1ff;
            srcs[1] = (w1 >> 9) & 0x1ff;
            srcs[2] = (w1 >> 18) & 0x1ff;
            neg = w1 >> 29;
            omod = (w1 >> 27) & 3;
            vd = w0 & 0xff;
            bool b = (op >= 0x125 && op <= 0x12a) || op == 0x16d || op == 0x16e || op == 0x176 || op == 0x177;
            if (b) {
                sd = (w0 >> 8) & 0x7f;
            } else {
                abs = (w0 >> 8) & 7;
                clamp = (w0 >> 11) & 1;
                sd = vd;
            }
        }
    }
    if (op == 0x180) return;  // v_nop
    if (op == 0x101 || op == 0x102) {  // v_readlane_b32, v_writelane_b32: an SGPR kept in a VGPR's lane
        std::string lane = src(in.enc == VOP2 ? srcs[1] - 256 : srcs[1], lit);
        if (op == 0x102) {
            std::string x = src(srcs[0], lit);
            lane_regs.insert(vd);
            lane_arrays.insert(vd);
            line(std::format("ln{}[{} & 63u] = {};", vd, lane, x));
        } else if (srcs[0] < 256 || !lane_regs.count(srcs[0] - 256)) {
            fail("reading a lane of a vector register");
        } else {
            line(std::format("{} = ln{}[{} & 63u];", sdst(vd), srcs[0] - 256, lane));
        }
        return;
    }
    if (op < 0x100) {  // comparisons, into a lane mask
        u32 group = op >> 4, cond = op & 15;
        bool x = group & 1;
        std::string c;
        if (group <= 1) {  // f32
            std::string a = fsrc(srcs[0], lit, abs & 1, neg & 1), b = fsrc(srcs[1], lit, abs & 2, neg & 2);
            static const char* f[16] = {"false", "{0} < {1}", "{0} == {1}", "{0} <= {1}", "{0} > {1}", "!isnan({0}) && !isnan({1}) && {0} != {1}",
                                        "{0} >= {1}", "!isnan({0}) && !isnan({1})", "isnan({0}) || isnan({1})", "!({0} >= {1})",
                                        "isnan({0}) || isnan({1}) || {0} == {1}", "!({0} > {1})", "!({0} <= {1})", "!({0} == {1})",
                                        "!({0} < {1})", "true"};
            c = std::vformat(f[cond], std::make_format_args(a, b));
        } else if ((group == 8 || group == 9 || group == 12 || group == 13) && cond < 8) {
            std::string a = src(srcs[0], lit), b = src(srcs[1], lit);
            if (group < 12) a = "int(" + a + ")", b = "int(" + b + ")";
            static const char* f[8] = {"false", "{0} < {1}", "{0} == {1}", "{0} <= {1}", "{0} > {1}", "{0} != {1}", "{0} >= {1}", "true"};
            c = std::vformat(f[cond], std::make_format_args(a, b));
        } else {
            fail(std::format("vector compare {:#x}", op));
            return;
        }
        mask_write(sd, c);
        if (x) {
            line(std::format("exec_lo = {}; exec_hi = exec_lo;", sreg(sd)));
            s_written.push_back(126);
        }
        return;
    }
    if (op == 0x100) {  // v_cndmask_b32: src2 is the lane mask
        std::string m = src(srcs[2], lit);
        std::string a = src(srcs[0], lit), b = src(srcs[1], lit);
        if (abs || neg) {
            a = "floatBitsToUint(" + fsrc(srcs[0], lit, abs & 1, neg & 1) + ")";
            b = "floatBitsToUint(" + fsrc(srcs[1], lit, abs & 2, neg & 2) + ")";
        }
        vwrite(vd, std::format("{} != 0u ? {} : {}", m, b, a));
        return;
    }
    if (op >= 0x125 && op <= 0x12a) {  // with a carry, into a lane mask
        std::string a = src(srcs[0], lit), b = src(srcs[1], lit), ci = op >= 0x128 ? "(" + src(srcs[2], lit) + " != 0u ? 1u : 0u)" : "0u";
        static const char* r[] = {"a + b", "a - b", "b - a", "a + b + ci", "a - b - ci", "b - a - ci"};
        static const char* carry[] = {"a + b < a", "b > a", "a > b", "uint64_t(a) + uint64_t(b) + uint64_t(ci) > 0xffffffffUL",
                                      "uint64_t(b) + uint64_t(ci) > uint64_t(a)", "uint64_t(a) + uint64_t(ci) > uint64_t(b)"};
        u32 k = op - 0x125;
        line(std::format("{{ uint a = {}, b = {}, ci = {}; uint r = {}; bool cy = {}; if (exec_lo != 0u) {} = r; uint m = (exec_lo != 0u && cy) ? 0xffffffffu : 0u; {} = m; {} = m; }}",
                         a, b, ci, r[k], carry[k], vdst(vd), sdst(sd), sdst(sd + 1)));
        return;
    }
    bool is_float;
    std::string e = alu(op, is_float);
    if (e.empty()) {
        fail(std::format("vector op {:#x}", op));
        return;
    }
    bool fl = float_op_float_sources(op);
    std::string decl;
    for (int k = 0; k < 3; k++) {
        bool used = e.find(k == 0 ? "a" : k == 1 ? "b" : "c") != std::string::npos;
        if (!used) continue;
        std::string name(1, char('a' + k));
        std::string uexpr = src(srcs[k], lit);
        if (fl && ((abs >> k) & 1 || (neg >> k) & 1))
            uexpr = "floatBitsToUint(" + fsrc(srcs[k], lit, (abs >> k) & 1, (neg >> k) & 1) + ")";
        decl += std::format("uint {0} = {1}; float f{0} = uintBitsToFloat({0}); ", name, uexpr);
    }
    if (e.find('d') != std::string::npos) decl += std::format("uint d = {}; ", src(256 + vd, 0));  // (read, as v_mac's)
    std::string r = is_float ? "(" + e + ")" : e;
    if (is_float) {
        if (omod == 1) r = "(" + r + " * 2.0)";
        if (omod == 2) r = "(" + r + " * 4.0)";
        if (omod == 3) r = "(" + r + " * 0.5)";
        if (clamp) r = "clamp(" + r + ", 0.0, 1.0)";
        r = "floatBitsToUint(" + r + ")";
    }
    line(std::format("{{ {}uint r = {}; if (exec_lo != 0u) {} = r;{} }}", decl, r, vdst(vd), shadow_write(vd)));
}

// The PS input VGPRs: which bit of SPI_PS_INPUT_ADDR each VGPR comes from
int input_bit(u32 addr, u32 vgpr) {
    static const int sizes[16] = {2, 2, 2, 3, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1};
    u32 vg = 0;
    for (int bit = 0; bit < 16; bit++) {
        if (!((addr >> bit) & 1)) continue;
        if (vgpr >= vg && vgpr < vg + u32(sizes[bit])) return bit;
        vg += u32(sizes[bit]);
    }
    return -1;
}

void Writer::interp_op(const Inst& in) {
    if (vertex) {
        fail("v_interp in a vertex shader");
        return;
    }
    u32 w0 = in.w0;
    u32 op = (w0 >> 16) & 3, attr = (w0 >> 10) & 0x3f, chan = (w0 >> 8) & 3, s = w0 & 0xff, dst = (w0 >> 18) & 0xff;
    if (attr >= 32) {
        fail("attribute past 31");
        return;
    }
    std::string q;
    if (op == 2) {  // v_interp_mov_f32: a vertex's value as it is
        if (s != 2) fail("v_interp_mov_f32 of the second or third vertex");
        q = "flat";
    } else {
        u32 addr = st.addr ? st.addr : st.ena;
        int bit = input_bit(addr, s);
        static const char* modes[7] = {"sample", "", "centroid", nullptr, "noperspective sample", "noperspective", "noperspective centroid"};
        if (bit < 0 || bit > 6 || bit == 3) {
            fail("v_interp with barycentrics from an unknown input");
            return;
        }
        q = *modes[bit] ? modes[bit] : "smooth";
        if ((st.input_cntl[attr] >> 10) & 1) q = "flat";
    }
    if (!interp[attr].empty() && interp[attr] != q && !(interp[attr] == "flat" && (st.input_cntl[attr] >> 10) & 1))
        fail(std::format("attribute {} interpolated two ways", attr));
    interp[attr] = q;
    attrs = std::max(attrs, attr + 1);
    static const char xyzw[] = "xyzw";
    if (st.barycentric) {  // the corners' values, as the console interpolates them
        char c = xyzw[chan];
        std::string v;
        if (q == "flat") {
            v = std::format("a{}[0].{}", attr, c);
        } else {
            const char* b = q.rfind("noperspective", 0) == 0 ? "gl_BaryCoordNoPerspEXT" : "gl_BaryCoordEXT";
            v = std::format("(a{0}[0].{1} + {2}.y * (a{0}[1].{1} - a{0}[0].{1}) + {2}.z * (a{0}[2].{1} - a{0}[0].{1}))", attr, c, b);
        }
        vwrite(dst, std::format("floatBitsToUint({})", v));
        return;
    }
    vwrite(dst, std::format("floatBitsToUint(a{}.{})", attr, xyzw[chan]));
}

void Writer::image_op(const Inst& in) {
    u32 w0 = in.w0, w1 = in.w1;
    u32 op = (w0 >> 18) & 0x7f, dmask = (w0 >> 8) & 0xf;
    bool da = (w0 >> 14) & 1;
    (void)da;
    if (vertex) {
        fail("images in a vertex shader");
        return;
    }
    u32 vaddr = w1 & 0xff, vdata = (w1 >> 8) & 0xff;
    if (cs && op == 8) {  // image_store, into kept memory as a buffer store by index: y * pitch + x
        if (store >= cs->stores.size() || !cs->stores[store].width) {
            fail("image stores not found before the dispatch");
            return;
        }
        const CsState::Access& a = cs->stores[store];
        u32 slot = cs->store_slot + 3 * store++;
        std::string c[4] = {"0u", "0u", "0u", "0u"};
        for (u32 k = 0, r = 0; k < 4; k++)
            if ((dmask >> k) & 1) c[k] = src(256 + ((vdata + r++) & 255), 0);
        std::string v = pack(a.dfmt, a.nfmt, c);
        if (v.empty()) return;
        vgprs.insert(vaddr);
        vgprs.insert((vaddr + 1) & 255);
        line(std::format("if (exec_lo != 0u && v{0} < {2}u && v{1} < {3}u) {{ uint p = v{1} * {4}u + v{0} + U[{5}]; "
                         "imageStore(S{6}, ivec2(int(p % U[{7}]), int(p / U[{7}])), {8}); }}",
                         vaddr, (vaddr + 1) & 255, a.width, a.height, a.pitch, slot, store - 1, slot + 1, v));
        return;
    }
    if (image >= st.image_types.size()) {
        fail("image instructions not found before the draw");
        return;
    }
    u32 type = st.image_types[image];
    bool unnorm = st.unnormalized[image];
    std::string t = std::format("t{}", st.image_slot.empty() ? image : st.image_slot[image]);
    bool integer = image < st.integer.size() && st.integer[image];
    u32 compare = image < st.compare.size() ? st.compare[image] : 0;
    image++;
    if (type != 8 && type != 9 && type != 10 && type != 11 && type != 12 && type != 13) {
        fail(std::format("images of type {}", type));
        return;
    }
    if (type == 11 && unnorm) {
        fail("unnormalized cube sampling");
        return;
    }
    auto va = [&](u32 k) {
        vgprs.insert((vaddr + k) & 255);
        return std::format("v{}", (vaddr + k) & 255);
    };
    auto fva = [&](u32 k) { return "uintBitsToFloat(" + va(k) + ")"; };
    std::string result;
    if (op <= 1) {  // image_load(_mip): integer coordinates; the level isn't used (one level)
        std::string c;
        switch (type) {
            case 8: c = std::format("ivec2(int({}), 0)", va(0)); break;
            case 9: c = std::format("ivec2(int({}), int({}))", va(0), va(1)); break;
            case 12: c = std::format("ivec3(int({}), 0, int({}))", va(0), va(1)); break;
            default: c = std::format("ivec3(int({}), int({}), int({}))", va(0), va(1), va(2)); break;
        }
        line(std::format("ivec{0} c{1} = {2}; ivec{0} n{1} = textureSize({3}, 0);", type == 8 || type == 9 ? 2 : 3, image, c, t));
        result = std::format("all(greaterThanEqual(c{0}, ivec{1}(0))) && all(lessThan(c{0}, n{0})) ? texelFetch({2}, c{0}, 0) : {3}(0.0, 0.0, 0.0, 1.0)",
                             image, type == 8 || type == 9 ? 2 : 3, t, integer ? "uvec4" : "vec4");
    } else if (op >= 32 && op < 64) {
        u32 k = (op - 32) & 31, m = k & 7;
        bool cmp = k & 8;
        if (cmp && (integer || type == 10)) {
            fail("depth-compare sampling of integer or 3D textures");
            return;
        }
        if (k & 16) {
            fail("sampling with offsets");
            return;
        }
        u32 at = 0;
        std::string bias;
        if (m == 5 || m == 6) bias = fva(at++);
        std::string ref;
        if (cmp) ref = fva(at++);  // the z-compare value, after the bias
        // given derivatives (_d, _d_cl), after that: each coordinate's along x, then along y
        // (1D: 1 each, 3D: 3, the rest 2: a cube's in its face); the clamp, as _cl's, not used
        bool grad = m == 2 || m == 3;
        u32 dims = type == 8 || type == 12 ? 1 : type == 10 ? 3 : 2;
        std::string g[6];
        if (grad)
            for (u32 k = 0; k < 2 * dims; k++) g[k] = fva(at++);
        u32 n = type == 8 ? 1 : type == 10 || type == 11 || type == 13 ? 3 : 2;
        std::string x = fva(at), y = n > 1 ? fva(at + 1) : "", z = n > 2 ? fva(at + 2) : "";
        std::string lod = m == 4 ? fva(at + n) : "";
        std::string size = std::format("vec3(textureSize({}, 0){})", t, type == 8 || type == 9 ? ", 1" : "");
        if (unnorm) {
            line(std::format("vec3 sz{} = {};", image, size));
            x = std::format("({} / sz{}.x)", x, image);
            if (type == 9 || type == 13 || type == 10) y = std::format("({} / sz{}.y)", y, image);
            if (type == 10) z = std::format("({} / sz{}.z)", z, image);
        }
        std::string dx, dy;
        if (grad) {
            std::string per = unnorm ? std::format(" / sz{}.{}", image, dims == 3 ? "xyz" : "xy") : "";
            if (dims == 1) dx = std::format("vec2({}, 0.0)", g[0]), dy = std::format("vec2({}, 0.0)", g[1]);
            if (dims == 2) dx = std::format("vec2({}, {})", g[0], g[1]), dy = std::format("vec2({}, {})", g[2], g[3]);
            if (dims == 3) dx = std::format("vec3({}, {}, {})", g[0], g[1], g[2]), dy = std::format("vec3({}, {}, {})", g[3], g[4], g[5]);
            if (unnorm && dims == 1) per = std::format(" / vec2(sz{}.x, 1.0)", image);
            dx = "(" + dx + per + ")", dy = "(" + dy + per + ")";
        }
        std::string c;
        switch (type) {
            case 8: c = std::format("vec2({}, 0.5)", x); break;
            case 9: c = std::format("vec2({}, {})", x, y); break;
            case 12: c = std::format("vec3({}, 0.5, {})", x, y); break;
            // a cube, as the CPU reads it: six slices, its face's coordinates coming as 1 to 2
            case 11: c = std::format("vec3({} - 1.0, {} - 1.0, {})", x, y, z); break;
            default: c = std::format("vec3({}, {}, {})", x, y, z); break;
        }
        if (cmp) {
            // depth-compare, as the CPU does it: the 2x2 texels a bilinear read would use
            // (textureGather: (x0,y1), (x1,y1), (x1,y0), (x0,y0)), each compared with the
            // reference, then weighed as bilinear (or, point-sampled, the nearest), level 0
            u32 func = compare & 7;
            std::string r = (compare & 16) ? std::format("clamp({}, 0.0, 1.0)", ref) : ref;
            line(std::format("vec2 f{0} = vec2({1}).xy * vec2(textureSize({2}, 0).xy) - 0.5; vec2 w{0} = {3}; "
                             "vec4 g{0} = textureGather({2}, {1}, 0); float ref{0} = {4};",
                             image, c, t, (compare & 8) ? std::format("fract(f{})", image) : std::format("step(0.5, fract(f{}))", image), r));
            line(std::format("vec4 p{0} = vec4(depth_test({1}u, ref{0}, g{0}.x), depth_test({1}u, ref{0}, g{0}.y), "
                             "depth_test({1}u, ref{0}, g{0}.z), depth_test({1}u, ref{0}, g{0}.w));",
                             image, func));
            result = std::format("vec4(mix(mix(p{0}.w, p{0}.z, w{0}.x), mix(p{0}.x, p{0}.y, w{0}.x), w{0}.y))", image);
        } else if (grad) result = std::format("textureGrad({}, {}, {}, {})", t, c, dx, dy);
        else if (m == 4) result = std::format("textureLod({}, {}, {})", t, c, lod);
        else if (m == 7 || cs) result = std::format("textureLod({}, {}, 0.0)", t, c);  // (a compute shader's: no derivatives)
        else if (!bias.empty()) result = std::format("texture({}, {}, {})", t, c, bias);
        else result = std::format("texture({}, {})", t, c);
        (void)sample_suffix;
    } else {
        fail(std::format("image op {}", op));
        return;
    }
    // an integer texture's texels are as the CPU's interpreter reads them, bits and all
    line(std::format("{} i{} = {};", integer ? "uvec4" : "vec4", image, result));
    u32 r = 0;
    static const char xyzw[] = "xyzw";
    for (u32 c = 0; c < 4; c++)
        if ((dmask >> c) & 1)
            vwrite((vdata + r++) & 255, integer ? std::format("i{}.{}", image, xyzw[c]) : std::format("floatBitsToUint(i{}.{})", image, xyzw[c]));
}

// A format load by index (idxen): element vN of the buffer as the CPU unpacked it
void Writer::buffer_op(const Inst& in) {
    u32 w0 = in.w0, w1 = in.w1;
    bool typed = in.enc == MTBUF;
    u32 op = typed ? (w0 >> 16) & 7 : (w0 >> 18) & 0x7f;
    bool offen = (w0 >> 12) & 1, idxen = (w0 >> 13) & 1, addr64 = (w0 >> 15) & 1;
    u32 vaddr = w1 & 0xff, vdata = (w1 >> 8) & 0xff;
    if (!typed && op >= 4 && op <= 7 && cs) {  // buffer_store_format, by index
        if (!idxen || offen || addr64) {
            fail("buffer stores other than by index");
            return;
        }
        if (store >= cs->stores.size()) {
            fail("buffer stores not found before the dispatch");
            return;
        }
        vgprs.insert(vaddr);
        const CsState::Access& a = cs->stores[store];
        u32 slot = cs->store_slot + 3 * store++;
        std::string c[4] = {"0u", "0u", "0u", "0u"};
        for (u32 k = 0; k <= op - 4; k++) c[k] = src(256 + ((vdata + k) & 255), 0);
        std::string v = pack(a.dfmt, a.nfmt, c);
        if (v.empty()) return;
        line(std::format("if (exec_lo != 0u && v{0} < U[{1}]) {{ uint p = v{0} + U[{2}]; imageStore(S{3}, ivec2(int(p % U[{4}]), int(p / U[{4}])), {5}); }}",
                         vaddr, slot + 2, slot, store - 1, slot + 1, v));
        return;
    }
    if (op > 3) {
        fail(std::format("{} op {}", typed ? "MTBUF" : "MUBUF", op));
        return;
    }
    if (!idxen || offen || addr64 || (!typed && ((w0 >> 16) & 1))) {
        fail("buffer loads other than by index");
        return;
    }
    if (buffer >= 64) {  // (the descriptors' flags are kept for 64)
        fail("more than 64 buffer loads");
        return;
    }
    if ((st.add_tid >> buffer) & 1) {
        fail("buffers indexed by lane");
        return;
    }
    vgprs.insert(vaddr);
    if (cs && buffer < cs->loads.size() && cs->loads[buffer].image) {
        const CsState::Access& a = cs->loads[buffer];
        u32 k = buffer++, slot = cs->load_slot + 3 * k;
        bool integer = a.nfmt == 4 || a.nfmt == 5;
        std::string one = integer ? "1u" : "0x3f800000u";
        std::string raw = unpack(a.dfmt, a.nfmt, std::format("imageLoad(L{}, ivec2(int(p % U[{}]), int(p / U[{}])))", k, slot + 1, slot + 1));
        if (raw.empty()) return;
        // past the buffer's end: 0, 0, 0, 1, as the CPU's interpreter reads it; then dst_sel
        line(std::format("uvec4 r{0} = uvec4(0u, 0u, 0u, {1}); if (v{2} < U[{3}]) {{ uint p = v{2} + U[{4}]; r{0} = {5}; }}", k, one, vaddr,
                         slot + 2, slot, raw));
        auto sel = [&](u32 s) { return s >= 4 ? std::format("r{}.{}", k, "xyzw"[s - 4]) : s == 1 ? one : std::string("0u"); };
        line(std::format("uvec4 b{} = uvec4({}, {}, {}, {});", k, sel(a.sel[0]), sel(a.sel[1]), sel(a.sel[2]), sel(a.sel[3])));
        image_loads.push_back(k);
        static const char xyzw[] = "xyzw";
        for (u32 c = 0; c <= op; c++) vwrite((vdata + c) & 255, std::format("b{}.{}", k, xyzw[c]));
        return;
    }
    if (cs && buffer < cs->loads.size() && cs->loads[buffer].raw) {  // memory as it is: its dwords
        const CsState::Access& a = cs->loads[buffer];
        u32 k = buffer++, slot = cs->load_slot + 3 * k, j = u32(array_loads.size());
        array_loads.push_back(k);
        raw_loads.insert(j);
        u32 n = a.dfmt == 4 ? 1 : a.dfmt == 11 ? 2 : a.dfmt == 13 ? 3 : 4;
        std::string one = a.nfmt == 4 || a.nfmt == 5 ? "1u" : "0x3f800000u";
        std::string c[4] = {"0u", "0u", "0u", one};
        for (u32 i = 0; i < n; i++) c[i] = std::format("R{}[q + {}u]", j, i);
        line(std::format("uvec4 r{0} = uvec4(0u, 0u, 0u, {1}); if (v{2} < U[{3}]) {{ uint q = v{2} * U[{4}] + U[{5}]; r{0} = uvec4({6}, {7}, {8}, {9}); }}",
                         k, one, vaddr, slot + 2, slot + 1, slot, c[0], c[1], c[2], c[3]));
        auto sel = [&](u32 s) { return s >= 4 ? std::format("r{}.{}", k, "xyzw"[s - 4]) : s == 1 ? one : std::string("0u"); };
        line(std::format("uvec4 b{} = uvec4({}, {}, {}, {});", k, sel(a.sel[0]), sel(a.sel[1]), sel(a.sel[2]), sel(a.sel[3])));
        static const char xyzw[] = "xyzw";
        for (u32 cc = 0; cc <= op; cc++) vwrite((vdata + cc) & 255, std::format("b{}.{}", k, xyzw[cc]));
        return;
    }
    u32 k = buffer++, slot = k < st.buffer_slot.size() ? st.buffer_slot[k] : k;
    if (cs) slot = u32(array_loads.size()), array_loads.push_back(k);
    buffers = std::max(buffers, slot + 1);
    line(std::format("uvec4 b{0} = B{2}[min(v{1}, uint(B{2}.length()) - 1u)];", k, vaddr, slot));
    static const char xyzw[] = "xyzw";
    for (u32 c = 0; c <= op; c++) vwrite((vdata + c) & 255, std::format("b{}.{}", k, xyzw[c]));
}

void Writer::export_op(const Inst& in) {
    u32 w0 = in.w0, w1 = in.w1;
    u32 en = w0 & 0xf, target = (w0 >> 4) & 0x3f;
    bool compr = (w0 >> 10) & 1;
    if (vertex) {  // a position (pos0-3: 12-15) or a parameter (param0-31: 32-63)
        if (compr) {
            fail("compressed exports from a vertex shader");
            return;
        }
        if (target >= 13 && target <= 15) return;  // pos1-3 (clip distances...): not used here
        if (target != 12 && (target < 32 || target > 63)) {
            fail(std::format("vertex export to {}", target));
            return;
        }
        std::string c[4];
        for (u32 k = 0; k < 4; k++) {
            if ((en >> k) & 1) {
                u32 r = (w1 >> (8 * k)) & 0xff;
                vgprs.insert(r);
                c[k] = std::format("uintBitsToFloat(v{})", r);
            } else {
                c[k] = k == 3 ? "1.0" : "0.0";
            }
        }
        std::string to = target == 12 ? "pos" : std::format("P{}", target - 32);
        line(std::format("if (exec_lo != 0u) {} = vec4({}, {}, {}, {});", to, c[0], c[1], c[2], c[3]));
        return;
    }
    // the last export (done) with vm: its exec the valid mask, which pixels are kept (in all
    // the targets, those exported to before too); a shader kills a pixel so, by clearing its
    // lane in a mask it keeps for that export, with no s_kill or v_cmpx
    if (((w0 >> 11) & 1) && ((w0 >> 12) & 1)) line("valid = exec_lo != 0u;");
    if (target == 9) {  // null: the pixel is kept, nothing written
        line("if (exec_lo != 0u) exported = true;");
        return;
    }
    if (target == 8) {  // mrtz: the depth (x), if DB_SHADER_CONTROL says so, else ignored
        if (st.db_shader & 0x106) {
            fail("stencil or coverage export");
            return;
        }
        if (!(st.db_shader & 1) || !(en & 1)) {
            line("if (exec_lo != 0u) exported = true;");
            return;
        }
        if (compr) {
            fail("compressed depth export");
            return;
        }
        u32 r = w1 & 0xff;
        vgprs.insert(r);
        depth_out = true;
        line(std::format("if (exec_lo != 0u) {{ gl_FragDepth = uintBitsToFloat(v{}); exported = true; }}", r));
        return;
    }
    if (target > 7) {
        fail(std::format("export to {}", target));
        return;
    }
    u32 cf = (st.col_format >> (4 * target)) & 15;
    if (cf == 0) return;
    auto reg = [&](u32 k) -> std::string {
        if (!((en >> k) & 1)) return "0u";
        u32 r = compr ? (k < 2 ? w1 & 0xff : (w1 >> 8) & 0xff) : (w1 >> (8 * k)) & 0xff;
        vgprs.insert(r);
        return std::format("v{}", r);
    };
    std::string v;
    if (compr) {
        std::string lo = (en & 1) ? reg(0) : reg(1), hi = (en & 4) ? reg(2) : reg(3);
        switch (cf) {
            case 4: v = std::format("vec4(h2f({0} & 0xffffu), h2f({0} >> 16), h2f({1} & 0xffffu), h2f({1} >> 16))", lo, hi); break;
            case 5: v = std::format("vec4(unpackUnorm2x16({}), unpackUnorm2x16({}))", lo, hi); break;
            case 6: v = std::format("max(vec4(unpackSnorm2x16({}), unpackSnorm2x16({})), vec4(-1.0))", lo, hi); break;
            default: fail(std::format("integer exports (format {})", cf)); return;
        }
    } else {
        auto F = [&](u32 k) { return "uintBitsToFloat(" + reg(k) + ")"; };
        switch (cf) {
            case 1: v = std::format("vec4({}, 0.0, 0.0, 1.0)", F(0)); break;
            case 2: v = std::format("vec4({}, {}, 0.0, 1.0)", F(0), F(1)); break;
            case 3: v = std::format("vec4({}, 0.0, 0.0, {})", F(0), F(3)); break;
            default: v = std::format("vec4({}, {}, {}, {})", F(0), F(1), F(2), F(3)); break;
        }
    }
    outputs[target] = true;
    line(std::format("if (exec_lo != 0u) {{ o{} = {}; exported = true; }}", target, v));
}

const char* HELPERS = R"(
// a cube map's face for a direction (+x, -x, +y, -y, +z, -z: 0-5), and its coordinates and
// major axis, as v_cubeid, v_cubesc, v_cubetc and v_cubema give them
int cube_face(float x, float y, float z) {
    float ax = abs(x), ay = abs(y), az = abs(z);
    if (az >= ax && az >= ay) return z < 0.0 ? 5 : 4;
    if (ay >= ax) return y < 0.0 ? 3 : 2;
    return x < 0.0 ? 1 : 0;
}
float cube_sc(float x, float y, float z) {
    const float sx[6] = float[6](0.0, 0.0, 1.0, 1.0, 1.0, -1.0), sz[6] = float[6](-1.0, 1.0, 0.0, 0.0, 0.0, 0.0);
    int k = cube_face(x, y, z);
    return sx[k] * x + sz[k] * z;
}
float cube_tc(float x, float y, float z) {
    int k = cube_face(x, y, z);
    return k == 2 ? z : k == 3 ? -z : -y;
}
float cube_ma(float x, float y, float z) {
    int k = cube_face(x, y, z);
    return k < 2 ? x : k < 4 ? y : z;
}
// a half's bits as a float, and a float to a half (rounded to nearest even, or toward zero), bit
// by bit as the CPU's interpreter does them
float h2f(uint h) {
    uint s = (h & 0x8000u) << 16, e = (h >> 10) & 0x1fu, m = h & 0x3ffu;
    if (e == 0u) { float v = float(m) * (1.0 / 16777216.0); return s != 0u ? -v : v; }
    if (e == 31u) return uintBitsToFloat(s | 0x7f800000u | (m << 13));
    return uintBitsToFloat(s | ((e + 112u) << 23) | (m << 13));
}
uint f2h_mode(float x, bool toward_zero) {
    uint b = floatBitsToUint(x), s = (b >> 16) & 0x8000u, e = (b >> 23) & 0xffu, m = b & 0x7fffffu;
    if (e == 255u) return s | 0x7c00u | (m != 0u ? 0x200u : 0u);
    int he = int(e) - 112;
    if (he >= 31) return s | (toward_zero ? 0x7bffu : 0x7c00u);
    uint q, shift;
    if (he <= 0) {
        if (he < -10) return s;
        m |= 0x800000u;
        shift = uint(14 - he);
    } else {
        shift = 13u;
    }
    q = m >> shift;
    if (!toward_zero) {
        uint rem = m & ((1u << shift) - 1u), halfway = 1u << (shift - 1u);
        if (rem > halfway || (rem == halfway && (q & 1u) != 0u)) q++;
    }
    if (he <= 0) return s | q;
    if (q == 0x400u) { q = 0u; he++; }
    if (he >= 31) return s | (toward_zero ? 0x7bffu : 0x7c00u);
    return s | (uint(he) << 10) | q;
}
// a depth-compare sample's test of one texel: the reference <func> the texel's depth
float depth_test(uint func, float ref, float d) {
    bool pass = func == 1u ? ref < d : func == 2u ? ref == d : func == 3u ? ref <= d : func == 4u ? ref > d :
                func == 5u ? ref != d : func == 6u ? ref >= d : func == 7u;
    return pass ? 1.0 : 0.0;
}
uint f2h(float x) { return f2h_mode(x, false); }
uint f2h_rtz(float x) { return f2h_mode(x, true); }
)";

}  // namespace

namespace {

// The instructions, into w.body; false (and w.why) if one can't be translated
bool translate_body(Writer& w, const Program& p) {
    w.line("uint skip = 0u;  // the label being skipped to, if any");
    w.line("if (skip == 0u) {");
    std::set<u64> reached;
    // the loops, which must nest
    std::map<u64, u64> loops = find_loops(p);
    for (auto& [h1, e1] : loops)
        for (auto& [h2, e2] : loops)
            if (h1 < h2 && h2 <= e1 && e2 > e1) {
                w.fail("loops that overlap");
                return false;
            }
    bool after_branch = false;  // the instruction before was s_branch: nothing falls through to here
    for (const Inst& in : p.code) {
        auto it = w.labels.find(in.at);
        auto head = loops.find(in.at);
        if (it != w.labels.end() || head != loops.end()) w.line("}");
        if (it != w.labels.end()) {
            w.line(std::format("if (skip == {}u) skip = 0u;", it->second));
            reached.insert(in.at);
            Writer::Uniform& there = w.uni_at[in.at];
            if (after_branch) {
                w.uni = there;
            } else {
                std::erase_if(w.uni.vgprs, [&](u32 v) { return !there.vgprs.count(v); });
                w.uni.varying.insert(there.varying.begin(), there.varying.end());
                w.uni.vcc = w.uni.vcc && there.vcc;
            }
        }
        if (head != loops.end()) {
            // a loop's head: what the loop changes isn't uniform here (but for SGPRs that
            // aren't lane masks, which the loop's end checks), and no VGPR is taken as uniform
            Writer::Loop l;
            l.head = head->first;
            l.end = head->second;
            l.id = 0x10000 + u32(w.loop_count++);
            std::vector<u32> written;
            for (const Inst& x : p.code) {
                if (x.at < l.head || x.at > l.end) continue;
                u32 op1 = (x.w0 >> 8) & 0xff, op2 = (x.w0 >> 23) & 0x7f;
                bool masks = (x.enc != SOP2 && x.enc != SOPK && x.enc != SOP1 && x.enc != SOPC && x.enc != SOPP && x.enc != SMRD) ||
                             (x.enc == SOP1 && (op1 == 4 || op1 == 8 || op1 == 10 || (op1 >= 36 && op1 <= 43))) ||
                             (x.enc == SOP2 && ((op2 >= 15 && op2 <= 29 && (op2 & 1)) || op2 == 11));
                if (masks) sgpr_writes(x, written);
            }
            w.uni.varying.insert(written.begin(), written.end());
            w.uni.vgprs.clear();
            w.uni.vcc = false;
            l.varying = w.uni.varying;
            w.open_loops.push_back(l);
            w.line(std::format("for (uint pass{0} = 0u; pass{0} < 65536u; pass{0}++) {{  // a loop (at most 65536 times round)", l.id));
        }
        if (it != w.labels.end() || head != loops.end()) w.line("if (skip == 0u) {");
        after_branch = in.enc == SOPP && ((in.w0 >> 16) & 0x7f) == 2;
        size_t before = w.body.size();
        w.varying_read = w.vccu_set = false;
        w.s_written.clear();
        w.v_written.clear();
        w.v_shadowed.clear();
        switch (in.enc) {
            case SOP2: case SOPK: case SOP1: case SOPC: case SOPP: case SMRD: w.scalar(in); break;
            case VOP1: case VOP2: case VOPC: case VOP3:
                w.vector(in);
                if (!w.varying_read && w.why.empty()) {  // again, as uniform
                    w.body.resize(before);
                    w.s_written.clear();
                    w.v_written.clear();
                    w.shadow = true;
                    w.vector(in);
                    w.shadow = false;
                }
                break;
            case VINTRP: w.interp_op(in); break;
            case MIMG: w.image_op(in); break;
            case MUBUF: case MTBUF: w.buffer_op(in); break;
            case EXP: w.export_op(in); break;
            case DS:  // (the decoder lets no others through)
                if (((in.w0 >> 18) & 0xff) == 53) w.swizzle_op(in);
                else w.lds_op(in);
                break;
            default: w.fail("instruction format"); break;
        }
        if (!w.why.empty()) return false;
        // what is uniform now: the VGPRs written as uniform; the SGPRs a scalar op wrote from
        // uniform sources (a vector op writes lane masks); vcc if a uniform comparison wrote it.
        // When exec changes, lanes that were off may come on, holding other values.
        bool vector_op = in.enc != SOP2 && in.enc != SOPK && in.enc != SOP1 && in.enc != SOPC && in.enc != SOPP && in.enc != SMRD;
        for (u32 v : w.v_written) {
            if (std::find(w.v_shadowed.begin(), w.v_shadowed.end(), v) != w.v_shadowed.end()) w.uni.vgprs.insert(v);
            else w.uni.vgprs.erase(v);
        }
        for (u32 c : w.s_written) {
            if (c == 126 || c == 127) w.uni.vgprs.clear();
            if (c == 106 || c == 107) w.uni.vcc = w.vccu_set;
            if (vector_op || w.varying_read) w.uni.varying.insert(c);
            else w.uni.varying.erase(c);
        }
        // scc, if this set it: from lane masks (64-bit bitwise operations, s_not_b64, s_wqm_b64,
        // s_*_saveexec_b64) or not
        if (w.body.find("scc = ", before) != std::string::npos) {
            u32 op1 = (in.w0 >> 8) & 0xff, op2 = (in.w0 >> 23) & 0x7f;
            w.scc_lanes = (in.enc == SOP1 && (op1 == 8 || op1 == 10 || (op1 >= 36 && op1 <= 43))) ||
                          (in.enc == SOP2 && op2 >= 15 && op2 <= 29 && (op2 & 1));
        }
        // a loop's end: round again if a branch back said so, else out
        while (!w.open_loops.empty() && w.open_loops.back().end == in.at) {
            Writer::Loop l = w.open_loops.back();
            w.open_loops.pop_back();
            w.line("}");
            w.line(std::format("if (skip == {}u) {{ skip = 0u; continue; }}", l.id));
            w.line("break;");
            w.line("}");
            w.line("if (skip == 0u) {");
            // what was taken as uniform at the head must still be, at the end
            for (u32 c : w.uni.varying)
                if (!l.varying.count(c)) {
                    w.fail("a loop that makes an SGPR differ from lane to lane");
                    return false;
                }
            // a loop each lane leaves on its own: the lanes go round different numbers of
            // times, so nothing in it may change what all of them see (SGPRs but lane masks)
            if (l.divergent) {
                std::vector<u32> written;
                for (const Inst& x : p.code)
                    if (x.at >= l.head && x.at <= l.end) sgpr_writes(x, written);
                for (u32 c : written)
                    if (c != 126 && c != 127 && !l.varying.count(c)) {
                        w.fail("a loop each lane leaves on its own, changing scalar values");
                        return false;
                    }
            }
        }
    }
    w.line("}");
    for (auto& [at, end] : loops)
        if (!reached.count(at) && !std::any_of(p.code.begin(), p.code.end(), [&](const Inst& x) { return x.at == at; })) {
            w.fail("a branch back to somewhere other than an instruction");
            return false;
        }
    for (auto& [at, n] : w.labels)
        if (!reached.count(at)) {
            w.fail("a branch to somewhere other than an instruction ahead");
            return false;
        }
    return true;
}

// The registers' declarations: the SGPRs (the user ones from U), then the VGPRs from init
std::string registers(const Writer& w, u32 user_count, const std::string& exec, std::map<u32, std::string>& init,
                      const std::map<u32, std::string>& sinit = {}) {
    std::string s = std::format("    uint exec_lo = {}, exec_hi = exec_lo;\n", exec);
    s += "    uint vcc_lo = 0u, vcc_hi = 0u, m0 = 0u, dummy = 0u;\n    bool scc = false, exported = false, valid = true;\n";
    s += "    bool vccu = false;\n";
    for (u32 k : w.shadows) s += std::format("    uint vu{} = 0u;\n", k);
    for (u32 k : w.lane_arrays) s += std::format("    uint ln{}[64];\n", k);
    for (u32 k = 0; k < 104; k++)
        s += std::format("    uint s{} = {};\n", k,
                         k < user_count && k < 16 ? std::format("U[{}]", k) : sinit.count(k) ? sinit.at(k) : "0u");
    u32 top = w.vgprs.empty() ? 0 : *w.vgprs.rbegin() + 1;
    for (u32 k = 0; k < top; k++) s += std::format("    uint v{} = {};\n", k, init.count(k) ? init[k] : "0u");
    return s;
}

}  // namespace

Glsl vertex_shader(const Program& p, const VsState& vs) {
    Glsl g;
    if (!p.why.empty()) {
        g.why = p.why;
        return g;
    }
    PsState none;
    none.add_tid = vs.add_tid;
    Writer w(none);
    w.vertex = true;
    w.domain = vs.domain;
    if (!translate_body(w, p)) {
        g.why = w.why;
        return g;
    }
    std::string s = "#version 450\n";
    s += "layout(set = 0, binding = 16, std430) readonly buffer Values { uint U[]; };\n";
    for (u32 k = 0; k < w.buffer; k++)
        s += std::format("layout(set = 0, binding = {}, std430) readonly buffer Buffer{} {{ uvec4 B{}[]; }};\n", k < 15 ? 17 + k : 72 + (k - 15),
                         k, k);
    if (vs.domain) {  // the points (BD) and the groups' LDS (BL), after the shader's own buffers
        for (u32 k = w.buffer, i = 0; i < 2; k++, i++)
            s += std::format("layout(set = 0, binding = {}, std430) readonly buffer Buffer{} {{ uvec4 {}[]; }};\n", k < 15 ? 17 + k : 72 + (k - 15),
                             k, i ? "BL" : "BD");
        s += "uint ldsbase;\nuint lds_read(uint a) { uint i = ldsbase + ((a >> 2) & 0x3fffu); return BL[i >> 2][i & 3u]; }\n";
    }
    s += "layout(push_constant) uniform Viewport { vec4 xy; vec2 z; } X;\n";
    for (u32 a = 0; a < vs.attributes; a++) s += std::format("layout(location = {}) out vec4 a{};\n", a, a);
    s += HELPERS;
    s += "\nvoid main() {\n";
    // v0: the vertex's index; v1, v2: the instance's, divided by the step rates; v3: the instance's
    std::map<u32, std::string> init = {{0, "uint(gl_VertexIndex)"},
                                       {1, std::format("uint(gl_InstanceIndex) / {}u", std::max(vs.step_rate[0], 1u))},
                                       {2, std::format("uint(gl_InstanceIndex) / {}u", std::max(vs.step_rate[1], 1u))},
                                       {3, "uint(gl_InstanceIndex)"}};
    if (vs.domain) {
        for (u32 k = 0; k < 4; k++) init[k] = std::format("BD[2 * gl_VertexIndex].{}", "xyzw"[k]);
        s += "    ldsbase = BD[2 * gl_VertexIndex + 1].x;\n";
    }
    s += registers(w, vs.user_count, "0xffffffffu", init);
    s += "    vec4 pos = vec4(0.0, 0.0, 0.0, 1.0);\n";
    for (u32 k = 0; k < 32; k++) s += std::format("    vec4 P{} = vec4(0.0);\n", k);
    s += w.body;
    // the console's viewport, as Vulkan's: x' = X.xy.x * x + X.xy.y * w, and so on (vkdraw)
    s += "    gl_Position = vec4(X.xy.x * pos.x + X.xy.y * pos.w, X.xy.z * pos.y + X.xy.w * pos.w, X.z.x * pos.z + X.z.y * pos.w, pos.w);\n";
    // the pixel shader's attributes, as SPI_PS_INPUT_CNTL picks them from the parameters
    for (u32 a = 0; a < vs.attributes; a++) {
        u32 cntl = vs.input_cntl[a], offset = cntl & 0x3f;
        if (offset & 0x20) {
            u32 dv = (cntl >> 8) & 3;
            float rgb = dv >= 2 ? 1.0f : 0.0f, alpha = dv == 1 || dv == 3 ? 1.0f : 0.0f;
            s += std::format("    a{} = vec4({:.1f}, {:.1f}, {:.1f}, {:.1f});\n", a, rgb, rgb, rgb, alpha);
        } else if (offset < 32) {
            s += std::format("    a{} = P{};\n", a, offset);
        } else {
            s += std::format("    a{} = vec4(0.0);\n", a);
        }
    }
    s += "}\n";
    if (s.find("uint64_t") != std::string::npos)
        s.insert(s.find('\n') + 1, "#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require\n");
    g.text = s;
    g.buffers = w.buffer + (vs.domain ? 2 : 0);
    return g;
}

std::string rect_geometry_shader(u32 attributes) {
    std::string s = "#version 450\nlayout(triangles) in;\nlayout(triangle_strip, max_vertices = 4) out;\n";
    for (u32 a = 0; a < attributes; a++) s += std::format("layout(location = {}) in vec4 i{}[];\nlayout(location = {}) out vec4 a{};\n", a, a, a, a);
    s += "void main() {\n    for (int k = 0; k < 3; k++) {\n        gl_Position = gl_in[k].gl_Position;\n";
    for (u32 a = 0; a < attributes; a++) s += std::format("        a{0} = i{0}[k];\n", a);
    s += "        EmitVertex();\n    }\n";
    s += "    // the fourth corner: b + c - a\n    gl_Position = gl_in[1].gl_Position + gl_in[2].gl_Position - gl_in[0].gl_Position;\n";
    for (u32 a = 0; a < attributes; a++) s += std::format("    a{0} = i{0}[1] + i{0}[2] - i{0}[0];\n", a);
    s += "    EmitVertex();\n}\n";
    return s;
}

// The textures the image instructions read: one each (bindings 1-15, then 40 on)
std::string samplers(const Writer& w, const PsState& st) {
    std::string s;
    std::set<u32> declared;
    for (u32 k = 0; k < w.image; k++) {
        u32 slot = st.image_slot.empty() ? k : st.image_slot[k];
        if (!declared.insert(slot).second) continue;
        u32 type = st.image_types[k];
        const char* sampler = type == 10 ? "sampler3D" : type == 11 || type == 12 || type == 13 ? "sampler2DArray" : "sampler2D";
        bool integer = k < st.integer.size() && st.integer[k];
        s += std::format("layout(set = 0, binding = {}) uniform {}{} t{};\n", slot < 15 ? slot + 1 : 40 + (slot - 15), integer ? "u" : "",
                         sampler, slot);
    }
    return s;
}

Glsl pixel_shader(const Program& p, const PsState& st) {
    Glsl g;
    if (!p.why.empty()) {
        g.why = p.why;
        return g;
    }
    Writer w(st);
    if (!translate_body(w, p)) {
        g.why = w.why;
        return g;
    }
    std::string s = "#version 450\n";
    s += "layout(set = 0, binding = 0, std430) readonly buffer Values { uint U[]; };\n";
    s += samplers(w, st);
    for (u32 k = 0; k < w.buffers; k++)
        s += std::format("layout(set = 0, binding = {}, std430) readonly buffer Buffer{} {{ uvec4 B{}[]; }};\n", 56 + k, k, k);
    for (u32 a = 0; a < w.attrs; a++)
        s += st.barycentric ? std::format("layout(location = {}) pervertexEXT in vec4 a{}[3];\n", a, a)
                            : std::format("layout(location = {}) {} in vec4 a{};\n", a, w.interp[a].empty() ? "smooth" : w.interp[a], a);
    for (u32 k = 0; k < 8; k++)
        if (w.outputs[k])
            s += (st.targets >> k) & 1 ? std::format("layout(location = {}) out vec4 o{};\n", k, k)
                                       : std::format("vec4 o{};  // (no target there)\n", k);
    s += HELPERS;
    s += "\nvoid main() {\n";
    // the input VGPRs, as SPI_PS_INPUT_ADDR lays them out and SPI_PS_INPUT_ENA fills them
    std::map<u32, std::string> init;
    {
        static const int sizes[16] = {2, 2, 2, 3, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1};
        u32 addr = st.addr ? st.addr : st.ena, vg = 0;
        for (int bit = 0; bit < 16; bit++) {
            if (!((addr >> bit) & 1)) continue;
            if ((st.ena >> bit) & 1) {
                switch (bit) {
                    case 8: init[vg] = "floatBitsToUint(gl_FragCoord.x)"; break;
                    case 9: init[vg] = "floatBitsToUint(gl_FragCoord.y)"; break;
                    case 10: init[vg] = "floatBitsToUint(gl_FragCoord.z)"; break;
                    case 11: init[vg] = "floatBitsToUint(gl_FragCoord.w)"; break;
                    case 12: init[vg] = "floatBitsToUint(gl_FrontFacing ? 1.0 : -1.0)"; break;
                    case 14: init[vg] = "1u"; break;
                    case 15: init[vg] = "uint(gl_FragCoord.x) | (uint(gl_FragCoord.y) << 16)"; break;
                    default: break;  // barycentrics: only v_interp reads them, and it is replaced
                }
            }
            vg += u32(sizes[bit]);
        }
    }
    s += registers(w, st.user_count, "gl_HelperInvocation ? 0u : 0xffffffffu", init);
    if (w.depth_out) s += "    gl_FragDepth = gl_FragCoord.z;\n";  // (written on every path)
    s += w.body;
    s += "    if (!exported || !valid) discard;\n}\n";
    if (st.barycentric) s.insert(s.find('\n') + 1, "#extension GL_EXT_fragment_shader_barycentric : require\n");
    if (w.quad) s.insert(s.find('\n') + 1, "#extension GL_KHR_shader_subgroup_quad : require\n");
    if (s.find("uint64_t") != std::string::npos)
        s.insert(s.find('\n') + 1, "#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require\n");
    g.text = s;
    g.attributes = w.attrs;
    g.buffers = w.buffers;
    for (u32 k = 0; k < 8; k++) g.outputs |= u32(w.outputs[k] && ((st.targets >> k) & 1)) << k;
    return g;
}

u32 element_bytes(u32 dfmt, u32 nfmt) {
    bool any = nfmt == 4 || nfmt == 5 || nfmt == 7;
    if (dfmt == 10) return nfmt == 0 ? 4 : 0;
    if (dfmt == 4) return any ? 4 : 0;
    if (dfmt == 11) return any ? 8 : 0;
    if (dfmt == 14) return any ? 16 : 0;
    if (nfmt != 7) return 0;
    return dfmt == 12 ? 8 : dfmt == 5 || dfmt == 6 ? 4 : 0;
}

Glsl compute_shader(const Program& p, const CsState& cs) {
    Glsl g;
    if (!p.why.empty()) {
        g.why = p.why;
        return g;
    }
    Writer w(cs.sampled);
    w.cs = &cs;
    if (!translate_body(w, p)) {
        g.why = w.why;
        return g;
    }
    std::string s = "#version 450\n";
    s += std::format("layout(local_size_x = {}, local_size_y = {}, local_size_z = {}) in;\n", cs.threads[0], cs.threads[1],
                     cs.threads[2]);
    s += "layout(set = 0, binding = 0, std430) readonly buffer Values { uint U[]; };\n";
    s += samplers(w, cs.sampled);
    // each image's view as the element's size: 4 bytes r32ui, 8 rg32ui, 16 rgba32ui
    auto view = [](const CsState::Access& a) {
        u32 b = element_bytes(a.dfmt, a.nfmt);
        return b == 16 ? "rgba32ui" : b == 8 ? "rg32ui" : "r32ui";
    };
    for (u32 k = 0; k < w.store; k++)
        s += std::format("layout(set = 0, binding = {}, {}) uniform writeonly uimage2D S{};\n", 32 + k, view(cs.stores[k]), k);
    for (size_t i = 0; i < w.image_loads.size(); i++)
        s += std::format("layout(set = 0, binding = {}, {}) uniform readonly uimage2D L{};\n", 36 + i, view(cs.loads[w.image_loads[i]]),
                         w.image_loads[i]);
    for (u32 i = 0; i < w.array_loads.size(); i++)
        s += w.raw_loads.count(i) ? std::format("layout(set = 0, binding = {}, std430) readonly buffer Raw{} {{ uint R{}[]; }};\n", 56 + i, i, i)
                                  : std::format("layout(set = 0, binding = {}, std430) readonly buffer Buffer{} {{ uvec4 B{}[]; }};\n", 56 + i, i, i);
    s += HELPERS;
    // a float into 8 unsigned bits, and an unsigned 11- or 10-bit float to and from its bits, as
    // the CPU's interpreter packs and unpacks them (shade.cpp)
    s += "uint unorm8(uint x) { float f = uintBitsToFloat(x); f = isnan(f) ? 0.0 : clamp(f, 0.0, 1.0); return uint(roundEven(f * 255.0)); }\n";
    s += R"(uint sf_unpack(uint raw, int bits) {
    int mbits = bits - 5;
    uint e = raw >> uint(mbits), m = raw & ((1u << uint(mbits)) - 1u);
    if (e == 0u) return floatBitsToUint(ldexp(float(m), -14 - mbits));
    if (e == 31u) return m != 0u ? 0x7fc00000u : 0x7f800000u;
    return floatBitsToUint(ldexp(float(m | (1u << uint(mbits))), int(e) - 15 - mbits));
}
uint sf_pack(float x, int bits) {
    int mbits = bits - 5;
    if (!(x > 0.0)) return 0u;
    if (isinf(x)) return 31u << uint(mbits);
    int e;
    frexp(x, e);
    int be = e - 1 + 15;
    if (be <= 0) return uint(roundEven(ldexp(x, 14 + mbits)));
    uint q = uint(roundEven(ldexp(x, mbits - (e - 1))));
    if ((q >> uint(mbits + 1)) != 0u) { q >>= 1u; be++; }
    if (be >= 31) return (30u << uint(mbits)) | ((1u << uint(mbits)) - 1u);
    return (uint(be) << uint(mbits)) | (q & ((1u << uint(mbits)) - 1u));
}
)";
    s += "\nvoid main() {\n";
    // v0-v2: the thread in its group; after the user SGPRs, the group's number (x, y, z, as
    // enabled), then the wave's in the group
    std::map<u32, std::string> init = {{0, "gl_LocalInvocationID.x"}, {1, "gl_LocalInvocationID.y"}, {2, "gl_LocalInvocationID.z"}};
    std::map<u32, std::string> sinit;
    u32 next = std::min(cs.user_count, 16u);
    static const char xyz[] = "xyz";
    for (int d = 0; d < 3; d++)
        if ((cs.rsrc2 >> (7 + d)) & 1) sinit[next++] = std::format("gl_WorkGroupID.{}", xyz[d]);
    if ((cs.rsrc2 >> 10) & 1) sinit[next++] = "gl_LocalInvocationIndex / 64u";
    for (u32 k = 0; k < 3; k++) w.vgprs.insert(k);
    s += registers(w, cs.user_count, "0xffffffffu", init, sinit);
    s += w.body;
    s += "}\n";
    if (s.find("uint64_t") != std::string::npos)
        s.insert(s.find('\n') + 1, "#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require\n");
    g.text = s;
    g.buffers = w.store;
    return g;
}

std::string pass_vertex_shader(u32 attributes) {
    std::string s = "#version 450\nlayout(location = 0) in vec4 position;\n";
    for (u32 a = 0; a < attributes; a++) s += std::format("layout(location = {}) in vec4 i{};\n", a + 1, a);
    for (u32 a = 0; a < attributes; a++) s += std::format("layout(location = {}) out vec4 a{};\n", a, a);
    s += "void main() {\n    gl_Position = position;\n";
    for (u32 a = 0; a < attributes; a++) s += std::format("    a{} = i{};\n", a, a);
    s += "}\n";
    return s;
}

}  // namespace mensis::translate

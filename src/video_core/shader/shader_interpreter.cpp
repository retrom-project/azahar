// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
#include <numeric>
#include <vector>
#ifdef __wasm_simd128__
#include <wasm_simd128.h>
#endif
#include <nihstro/shader_bytecode.h>
#include "common/assert.h"
#include "common/common_types.h"
#include "common/logging/log.h"
#include "common/microprofile.h"
#include "common/vector_math.h"
#include "video_core/pica/shader_setup.h"
#include "video_core/pica/shader_unit.h"
#include "video_core/pica_types.h"
#include "video_core/shader/shader_interpreter.h"

using nihstro::Instruction;
using nihstro::OpCode;
using nihstro::RegisterType;
using nihstro::SourceRegister;
using nihstro::SwizzlePattern;

namespace Pica::Shader {

static_assert(sizeof(f24) == sizeof(float), "f24 must match float layout");
static_assert(sizeof(Common::Vec4<f24>) == 16, "Vec4<f24> must be 16 bytes");
static_assert(offsetof(ShaderUnit, temporary) ==
                  offsetof(ShaderUnit, input) + 16 * sizeof(Common::Vec4<f24>),
              "ShaderUnit::temporary must immediately follow input");
static_assert(offsetof(ShaderUnit, output) ==
                  offsetof(ShaderUnit, temporary) + 16 * sizeof(Common::Vec4<f24>),
              "ShaderUnit::output must immediately follow temporary");

struct IfStackElement {
    u32 else_address;
    u32 end_address;
};

struct CallStackElement {
    u32 end_address;
    u32 return_address;
};

struct LoopStackElement {
    u32 entry_address;
    u32 end_address;
    u8 loop_downcounter;
    u8 address_increment;
    u8 previous_aL;
};

template <typename T, u32 Capacity>
struct FixedCircularStack {
    static_assert((Capacity & (Capacity - 1)) == 0, "Capacity must be a power of two");
    static constexpr u32 Mask = Capacity - 1;

    std::array<T, Capacity> data{};
    u32 end = 0;
    u32 count = 0;

    bool empty() const noexcept {
        return count == 0;
    }

    u32 size() const noexcept {
        return count;
    }

    T& back() noexcept {
        return data[(end - 1) & Mask];
    }

    const T& back() const noexcept {
        return data[(end - 1) & Mask];
    }

    void push_back(const T& value) noexcept {
        data[end] = value;
        end = (end + 1) & Mask;
        if (count < Capacity) {
            ++count;
        }
    }

    void pop_back() noexcept {
        end = (end - 1) & Mask;
        --count;
    }
};

enum class DecodedOp : u8 {
    ADD,
    MUL,
    FLR,
    MAX,
    MIN,
    DP3,
    DP4,
    DPH,
    RCP,
    RSQ,
    MOVA,
    MOV,
    SGE,
    SLT,
    CMP,
    EX2,
    LG2,
    MAD,
    END,
    JMPC,
    JMPU,
    CALL,
    CALLU,
    CALLC,
    NOP,
    IFU,
    IFC,
    LOOP,
    BREAK,
    BREAKC,
    EMIT,
    SETEMIT,
    UNHANDLED,
};

constexpr u8 IDENTITY_SWIZZLE = 0xE4; // (0 | (1<<2) | (2<<4) | (3<<6))
constexpr u8 REG_ZERO = 128;
constexpr u8 DEST_DUMMY = 32;

struct DecodedInst {
    DecodedOp op{DecodedOp::END};
    u8 dest_idx{DEST_DUMMY}; // 0..15 = temporary, 16..31 = output, 32 = dummy
    u8 dest_mask{0};         // bit i = component i enabled
    u8 flags{0};             // bit0=neg1, bit1=neg2, bit2=neg3; for JMPU bit0=expected
    u8 src1_reg{REG_ZERO};   // 0..15=in, 16..31=tmp, 32..127=uniform[0..95], 128=zero
    u8 src2_reg{REG_ZERO};
    u8 src3_reg{REG_ZERO};
    u8 src1_addr{0};         // 0=none, 1=a0, 2=a1, 3=aL (only nonzero for FloatUniform)
    u8 src2_addr{0};
    u8 src3_addr{0};
    u8 src1_swiz{IDENTITY_SWIZZLE};
    u8 src2_swiz{IDENTITY_SWIZZLE};
    u8 src3_swiz{IDENTITY_SWIZZLE};
    u8 aux0{0};              // cond_op / uniform_id / cmp_op_x / setemit vertex_id
    u8 aux1{0};              // refx / cmp_op_y / setemit prim_emit
    u8 aux2{0};              // refy / setemit winding
    u16 dest_offset{0};
    u16 end_offset{0};
};

struct DecodedShaderProgram {
    std::vector<DecodedInst> insts;
};

namespace {

inline u8 PackSwizzle(SwizzlePattern::Selector s0, SwizzlePattern::Selector s1,
                      SwizzlePattern::Selector s2, SwizzlePattern::Selector s3) noexcept {
    return static_cast<u8>((static_cast<u32>(s0) & 3u) | ((static_cast<u32>(s1) & 3u) << 2) |
                           ((static_cast<u32>(s2) & 3u) << 4) | ((static_cast<u32>(s3) & 3u) << 6));
}

inline u8 EncodeDest(u32 raw_dest) noexcept {
    if (raw_dest < 0x10u) {
        return static_cast<u8>(16u + (raw_dest & 0xFu)); // output
    }
    if (raw_dest < 0x20u) {
        return static_cast<u8>(raw_dest & 0xFu); // temporary
    }
    return DEST_DUMMY;
}

inline void EncodeSource(const SourceRegister& src_reg, u32 addr_reg_index, u8& out_reg,
                         u8& out_addr) noexcept {
    const u32 idx = static_cast<u32>(src_reg.GetIndex());
    switch (src_reg.GetRegisterType()) {
    case RegisterType::Input:
        out_reg = static_cast<u8>(idx & 0xFu);
        out_addr = 0;
        break;
    case RegisterType::Temporary:
        out_reg = static_cast<u8>(16u + (idx & 0xFu));
        out_addr = 0;
        break;
    case RegisterType::FloatUniform:
        out_reg = static_cast<u8>(32u + (idx & 0x7Fu));
        out_addr = static_cast<u8>(addr_reg_index & 0x3u);
        break;
    default:
        out_reg = REG_ZERO;
        out_addr = 0;
        break;
    }
}

inline u8 EncodeDestMask(const SwizzlePattern& sw) noexcept {
    return static_cast<u8>((sw.DestComponentEnabled(0) ? 1u : 0u) |
                           (sw.DestComponentEnabled(1) ? 2u : 0u) |
                           (sw.DestComponentEnabled(2) ? 4u : 0u) |
                           (sw.DestComponentEnabled(3) ? 8u : 0u));
}

DecodedInst DecodeSingleInstruction(u32 raw_hex, const SwizzleData& swizzle_data) {
    DecodedInst out{};
    Instruction instr{};
    instr.hex = raw_hex;

    const auto opcode = instr.opcode.Value();
    const auto info = opcode.GetInfo();

    switch (info.type) {
    case OpCode::Type::Arithmetic: {
        const SwizzlePattern sw{swizzle_data[instr.common.operand_desc_id]};
        const bool is_inverted = (0 != (info.subtype & OpCode::Info::SrcInversed));
        const u32 addr_idx = instr.common.address_register_index.Value();

        EncodeSource(instr.common.GetSrc1(is_inverted), !is_inverted ? addr_idx : 0u, out.src1_reg,
                     out.src1_addr);
        EncodeSource(instr.common.GetSrc2(is_inverted), is_inverted ? addr_idx : 0u, out.src2_reg,
                     out.src2_addr);

        out.src1_swiz = PackSwizzle(sw.src1_selector_0.Value(), sw.src1_selector_1.Value(),
                                    sw.src1_selector_2.Value(), sw.src1_selector_3.Value());
        out.src2_swiz = PackSwizzle(sw.src2_selector_0.Value(), sw.src2_selector_1.Value(),
                                    sw.src2_selector_2.Value(), sw.src2_selector_3.Value());
        out.flags = static_cast<u8>((sw.negate_src1.Value() != 0 ? 1u : 0u) |
                                    (sw.negate_src2.Value() != 0 ? 2u : 0u));
        out.dest_idx = EncodeDest(instr.common.dest.Value());
        out.dest_mask = EncodeDestMask(sw);

        switch (opcode.EffectiveOpCode()) {
        case OpCode::Id::ADD:
            out.op = DecodedOp::ADD;
            break;
        case OpCode::Id::MUL:
            out.op = DecodedOp::MUL;
            break;
        case OpCode::Id::FLR:
            out.op = DecodedOp::FLR;
            break;
        case OpCode::Id::MAX:
            out.op = DecodedOp::MAX;
            break;
        case OpCode::Id::MIN:
            out.op = DecodedOp::MIN;
            break;
        case OpCode::Id::DP3:
            out.op = DecodedOp::DP3;
            break;
        case OpCode::Id::DP4:
            out.op = DecodedOp::DP4;
            break;
        case OpCode::Id::DPH:
        case OpCode::Id::DPHI:
            out.op = DecodedOp::DPH;
            break;
        case OpCode::Id::RCP:
            out.op = DecodedOp::RCP;
            break;
        case OpCode::Id::RSQ:
            out.op = DecodedOp::RSQ;
            break;
        case OpCode::Id::MOVA:
            out.op = DecodedOp::MOVA;
            break;
        case OpCode::Id::MOV:
            out.op = DecodedOp::MOV;
            break;
        case OpCode::Id::SGE:
        case OpCode::Id::SGEI:
            out.op = DecodedOp::SGE;
            break;
        case OpCode::Id::SLT:
        case OpCode::Id::SLTI:
            out.op = DecodedOp::SLT;
            break;
        case OpCode::Id::CMP:
            out.op = DecodedOp::CMP;
            out.aux0 = static_cast<u8>(instr.common.compare_op.x.Value());
            out.aux1 = static_cast<u8>(instr.common.compare_op.y.Value());
            break;
        case OpCode::Id::EX2:
            out.op = DecodedOp::EX2;
            break;
        case OpCode::Id::LG2:
            out.op = DecodedOp::LG2;
            break;
        default:
            out.op = DecodedOp::UNHANDLED;
            break;
        }
        return out;
    }

    case OpCode::Type::MultiplyAdd: {
        const auto eff = opcode.EffectiveOpCode();
        if (eff == OpCode::Id::MAD || eff == OpCode::Id::MADI) {
            const SwizzlePattern sw{swizzle_data[instr.mad.operand_desc_id]};
            const bool is_inverted = (eff == OpCode::Id::MADI);
            const u32 addr_idx = instr.mad.address_register_index.Value();

            EncodeSource(instr.mad.GetSrc1(is_inverted), 0u, out.src1_reg, out.src1_addr);
            EncodeSource(instr.mad.GetSrc2(is_inverted), !is_inverted ? addr_idx : 0u, out.src2_reg,
                         out.src2_addr);
            EncodeSource(instr.mad.GetSrc3(is_inverted), is_inverted ? addr_idx : 0u, out.src3_reg,
                         out.src3_addr);

            out.src1_swiz = PackSwizzle(sw.src1_selector_0.Value(), sw.src1_selector_1.Value(),
                                        sw.src1_selector_2.Value(), sw.src1_selector_3.Value());
            out.src2_swiz = PackSwizzle(sw.src2_selector_0.Value(), sw.src2_selector_1.Value(),
                                        sw.src2_selector_2.Value(), sw.src2_selector_3.Value());
            out.src3_swiz = PackSwizzle(sw.src3_selector_0.Value(), sw.src3_selector_1.Value(),
                                        sw.src3_selector_2.Value(), sw.src3_selector_3.Value());
            out.flags = static_cast<u8>((sw.negate_src1.Value() != 0 ? 1u : 0u) |
                                        (sw.negate_src2.Value() != 0 ? 2u : 0u) |
                                        (sw.negate_src3.Value() != 0 ? 4u : 0u));
            out.dest_idx = EncodeDest(instr.mad.dest.Value());
            out.dest_mask = EncodeDestMask(sw);
            out.op = DecodedOp::MAD;
        } else {
            out.op = DecodedOp::UNHANDLED;
        }
        return out;
    }

    default: {
        out.dest_offset = static_cast<u16>(instr.flow_control.dest_offset.Value());
        out.end_offset = static_cast<u16>(instr.flow_control.dest_offset.Value() +
                                          instr.flow_control.num_instructions.Value());
        out.aux0 = static_cast<u8>(instr.flow_control.op.Value());
        out.aux1 = static_cast<u8>(instr.flow_control.refx.Value());
        out.aux2 = static_cast<u8>(instr.flow_control.refy.Value());

        switch (opcode) {
        case OpCode::Id::END:
            out.op = DecodedOp::END;
            break;
        case OpCode::Id::JMPC:
            out.op = DecodedOp::JMPC;
            break;
        case OpCode::Id::JMPU:
            out.op = DecodedOp::JMPU;
            out.aux0 = static_cast<u8>(instr.flow_control.bool_uniform_id.Value());
            out.flags = static_cast<u8>(!(instr.flow_control.num_instructions.Value() & 1u));
            break;
        case OpCode::Id::CALL:
            out.op = DecodedOp::CALL;
            break;
        case OpCode::Id::CALLU:
            out.op = DecodedOp::CALLU;
            out.aux0 = static_cast<u8>(instr.flow_control.bool_uniform_id.Value());
            break;
        case OpCode::Id::CALLC:
            out.op = DecodedOp::CALLC;
            break;
        case OpCode::Id::NOP:
            out.op = DecodedOp::NOP;
            break;
        case OpCode::Id::IFU:
            out.op = DecodedOp::IFU;
            out.aux0 = static_cast<u8>(instr.flow_control.bool_uniform_id.Value());
            break;
        case OpCode::Id::IFC:
            out.op = DecodedOp::IFC;
            break;
        case OpCode::Id::LOOP:
            out.op = DecodedOp::LOOP;
            out.aux0 = static_cast<u8>(instr.flow_control.int_uniform_id.Value());
            out.end_offset = static_cast<u16>(instr.flow_control.dest_offset.Value() + 1u);
            break;
        case OpCode::Id::BREAK:
            out.op = DecodedOp::BREAK;
            break;
        case OpCode::Id::BREAKC:
            out.op = DecodedOp::BREAKC;
            break;
        case OpCode::Id::EMIT:
            out.op = DecodedOp::EMIT;
            break;
        case OpCode::Id::SETEMIT:
            out.op = DecodedOp::SETEMIT;
            out.aux0 = static_cast<u8>(instr.setemit.vertex_id.Value());
            out.aux1 = static_cast<u8>(instr.setemit.prim_emit.Value() != 0);
            out.aux2 = static_cast<u8>(instr.setemit.winding.Value() != 0);
            break;
        default:
            out.op = DecodedOp::UNHANDLED;
            break;
        }
        return out;
    }
    }
}

std::unique_ptr<DecodedShaderProgram> DecodeProgram(const ShaderSetup& setup, u32 count) {
    auto prog = std::make_unique<DecodedShaderProgram>();
    const u32 capped = std::min<u32>(count, MAX_PROGRAM_CODE_LENGTH - 1);
    prog->insts.resize(capped);
    const auto& code = setup.GetProgramCode();
    const auto& swiz = setup.GetSwizzleData();
    for (u32 i = 0; i < capped; ++i) {
        prog->insts[i] = DecodeSingleInstruction(code[i], swiz);
    }
    return prog;
}

alignas(16) constexpr float DUMMY_VEC4_ZEROS[4] = {0.0f, 0.0f, 0.0f, 0.0f};
alignas(16) constexpr float DUMMY_VEC4_ONES[4] = {1.0f, 1.0f, 1.0f, 1.0f};

#ifdef __wasm_simd128__
constexpr std::array<std::array<u8, 16>, 256> MakeSwizzleByteMasks() {
    std::array<std::array<u8, 16>, 256> table{};
    for (u32 sw = 0; sw < 256; ++sw) {
        for (u32 lane = 0; lane < 4; ++lane) {
            const u8 sel = static_cast<u8>(((sw >> (lane * 2)) & 3u) * 4u);
            table[sw][lane * 4 + 0] = static_cast<u8>(sel + 0u);
            table[sw][lane * 4 + 1] = static_cast<u8>(sel + 1u);
            table[sw][lane * 4 + 2] = static_cast<u8>(sel + 2u);
            table[sw][lane * 4 + 3] = static_cast<u8>(sel + 3u);
        }
    }
    return table;
}

alignas(16) constexpr auto SWIZZLE_BYTE_MASKS = MakeSwizzleByteMasks();

alignas(16) constexpr std::array<std::array<u32, 4>, 16> DEST_WRITE_MASKS = {{
    {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {0xFFFFFFFFu, 0x00000000u, 0x00000000u, 0x00000000u},
    {0x00000000u, 0xFFFFFFFFu, 0x00000000u, 0x00000000u},
    {0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000000u, 0x00000000u},
    {0x00000000u, 0x00000000u, 0xFFFFFFFFu, 0x00000000u},
    {0xFFFFFFFFu, 0x00000000u, 0xFFFFFFFFu, 0x00000000u},
    {0x00000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000000u},
    {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000000u},
    {0x00000000u, 0x00000000u, 0x00000000u, 0xFFFFFFFFu},
    {0xFFFFFFFFu, 0x00000000u, 0x00000000u, 0xFFFFFFFFu},
    {0x00000000u, 0xFFFFFFFFu, 0x00000000u, 0xFFFFFFFFu},
    {0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000000u, 0xFFFFFFFFu},
    {0x00000000u, 0x00000000u, 0xFFFFFFFFu, 0xFFFFFFFFu},
    {0xFFFFFFFFu, 0x00000000u, 0xFFFFFFFFu, 0xFFFFFFFFu},
    {0x00000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu},
    {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu},
}};

static inline v128_t SimdPicaMul(v128_t a, v128_t b) noexcept {
    const v128_t prod = wasm_f32x4_mul(a, b);
    // PICA semantics: 0 * inf = 0 (not NaN); real NaN inputs still propagate NaN.
    const v128_t prod_not_nan = wasm_f32x4_eq(prod, prod);
    const v128_t inputs_not_nan = wasm_v128_and(wasm_f32x4_eq(a, a), wasm_f32x4_eq(b, b));
    const v128_t zero_mask = wasm_v128_andnot(inputs_not_nan, prod_not_nan);
    return wasm_v128_andnot(prod, zero_mask);
}

static inline const float* ResolveSourcePtr(u8 reg, u8 addr_idx, const float* state_in_tmp,
                                            const float* uniform_f,
                                            const s32* addr_regs) noexcept {
    if (reg < 32u) [[likely]] {
        return state_in_tmp + static_cast<std::size_t>(reg) * 4u;
    }
    if (reg < 128u) [[likely]] {
        u32 idx = static_cast<u32>(reg - 32u);
        if (addr_idx != 0u) {
            s32 offset = addr_regs[addr_idx - 1u];
            if (offset < -128 || offset > 127) [[unlikely]] {
                offset = 0;
            }
            idx = static_cast<u32>(static_cast<s32>(idx) + offset) & 0x7Fu;
            if (idx >= 96u) [[unlikely]] {
                return DUMMY_VEC4_ONES;
            }
        }
        return uniform_f + static_cast<std::size_t>(idx) * 4u;
    }
    return DUMMY_VEC4_ZEROS;
}

static inline v128_t LoadSwizzledSource(u8 reg, u8 addr_idx, u8 swiz, bool neg,
                                        const float* state_in_tmp, const float* uniform_f,
                                        const s32* addr_regs) noexcept {
    const float* ptr = ResolveSourcePtr(reg, addr_idx, state_in_tmp, uniform_f, addr_regs);
    v128_t v = wasm_v128_load(ptr);
    if (swiz != IDENTITY_SWIZZLE) {
        v = wasm_i8x16_swizzle(v, wasm_v128_load(SWIZZLE_BYTE_MASKS[swiz].data()));
    }
    if (neg) {
        v = wasm_v128_xor(v, wasm_u32x4_splat(0x80000000u));
    }
    return v;
}

static inline void StoreMaskedDest(u8 dest_idx, u8 dest_mask, v128_t val,
                                   float* state_tmp_out) noexcept {
    if (dest_idx >= 32u || dest_mask == 0u) [[unlikely]] {
        return;
    }
    float* dst = state_tmp_out + static_cast<std::size_t>(dest_idx) * 4u;
    if (dest_mask == 0xFu) [[likely]] {
        wasm_v128_store(dst, val);
    } else {
        const v128_t old = wasm_v128_load(dst);
        const v128_t mask = wasm_v128_load(DEST_WRITE_MASKS[dest_mask].data());
        wasm_v128_store(dst, wasm_v128_bitselect(val, old, mask));
    }
}
#endif

static inline bool EvaluateFlowCondition(const ShaderUnit& state, u8 cond_op, u8 refx,
                                         u8 refy) noexcept {
    using Op = Instruction::FlowControlType::Op;
    const bool result_x = (refx != 0) == state.conditional_code[0];
    const bool result_y = (refy != 0) == state.conditional_code[1];
    switch (static_cast<Op>(cond_op)) {
    case Op::Or:
        return result_x || result_y;
    case Op::And:
        return result_x && result_y;
    case Op::JustX:
        return result_x;
    case Op::JustY:
        return result_y;
    default:
        return false;
    }
}

static inline bool CompareFloat(u8 op, float a, float b) noexcept {
    using Op = Instruction::Common::CompareOpType::Op;
    switch (static_cast<Op>(op)) {
    case Op::Equal:
        return a == b;
    case Op::NotEqual:
        return a != b;
    case Op::LessThan:
        return a < b;
    case Op::LessEqual:
        return a <= b;
    case Op::GreaterThan:
        return a > b;
    case Op::GreaterEqual:
        return a >= b;
    default:
        return false;
    }
}

#ifdef __wasm_simd128__
static void RunDecodedSimdInterpreter(const DecodedShaderProgram& prog, const ShaderSetup& setup,
                                      ShaderUnit& state, u32 entry_point) {
    FixedCircularStack<IfStackElement, 8> if_stack;
    FixedCircularStack<CallStackElement, 4> call_stack;
    FixedCircularStack<LoopStackElement, 4> loop_stack;

    const DecodedInst* const insts = prog.insts.data();
    const u32 inst_count = static_cast<u32>(prog.insts.size());
    const float* const state_in_tmp = reinterpret_cast<const float*>(&state.input[0].x);
    float* const state_tmp_out = reinterpret_cast<float*>(&state.temporary[0].x);
    const float* const uniform_f = reinterpret_cast<const float*>(&setup.uniforms.f[0].x);
    const auto& uniform_b = setup.uniforms.b;
    const auto& uniform_i = setup.uniforms.i;
    const v128_t ones_v = wasm_f32x4_splat(1.0f);

    u32 pc = entry_point;
    bool should_stop = false;

    while (!should_stop) {
        bool is_break = false;
        const u32 old_pc = pc;
        DecodedInst fallback_inst{};
        const DecodedInst* ip;
        if (pc < inst_count) [[likely]] {
            ip = &insts[pc];
        } else if (pc < MAX_PROGRAM_CODE_LENGTH - 1) {
            fallback_inst =
                DecodeSingleInstruction(setup.GetProgramCode()[pc], setup.GetSwizzleData());
            ip = &fallback_inst;
        } else {
            break;
        }
        const DecodedInst& inst = *ip;

        switch (inst.op) {
        case DecodedOp::MAD: {
            const v128_t s1 =
                LoadSwizzledSource(inst.src1_reg, inst.src1_addr, inst.src1_swiz,
                                   (inst.flags & 1u) != 0, state_in_tmp, uniform_f,
                                   state.address_registers);
            const v128_t s2 =
                LoadSwizzledSource(inst.src2_reg, inst.src2_addr, inst.src2_swiz,
                                   (inst.flags & 2u) != 0, state_in_tmp, uniform_f,
                                   state.address_registers);
            const v128_t s3 =
                LoadSwizzledSource(inst.src3_reg, inst.src3_addr, inst.src3_swiz,
                                   (inst.flags & 4u) != 0, state_in_tmp, uniform_f,
                                   state.address_registers);
            StoreMaskedDest(inst.dest_idx, inst.dest_mask, wasm_f32x4_add(SimdPicaMul(s1, s2), s3),
                            state_tmp_out);
            break;
        }

        case DecodedOp::DP4: {
            const v128_t s1 =
                LoadSwizzledSource(inst.src1_reg, inst.src1_addr, inst.src1_swiz,
                                   (inst.flags & 1u) != 0, state_in_tmp, uniform_f,
                                   state.address_registers);
            const v128_t s2 =
                LoadSwizzledSource(inst.src2_reg, inst.src2_addr, inst.src2_swiz,
                                   (inst.flags & 2u) != 0, state_in_tmp, uniform_f,
                                   state.address_registers);
            const v128_t p = SimdPicaMul(s1, s2);
            const float dot = (((0.0f + wasm_f32x4_extract_lane(p, 0)) +
                                wasm_f32x4_extract_lane(p, 1)) +
                               wasm_f32x4_extract_lane(p, 2)) +
                              wasm_f32x4_extract_lane(p, 3);
            StoreMaskedDest(inst.dest_idx, inst.dest_mask, wasm_f32x4_splat(dot), state_tmp_out);
            break;
        }

        case DecodedOp::DP3: {
            const v128_t s1 =
                LoadSwizzledSource(inst.src1_reg, inst.src1_addr, inst.src1_swiz,
                                   (inst.flags & 1u) != 0, state_in_tmp, uniform_f,
                                   state.address_registers);
            const v128_t s2 =
                LoadSwizzledSource(inst.src2_reg, inst.src2_addr, inst.src2_swiz,
                                   (inst.flags & 2u) != 0, state_in_tmp, uniform_f,
                                   state.address_registers);
            const v128_t p = SimdPicaMul(s1, s2);
            const float dot = ((0.0f + wasm_f32x4_extract_lane(p, 0)) +
                               wasm_f32x4_extract_lane(p, 1)) +
                              wasm_f32x4_extract_lane(p, 2);
            StoreMaskedDest(inst.dest_idx, inst.dest_mask, wasm_f32x4_splat(dot), state_tmp_out);
            break;
        }

        case DecodedOp::DPH: {
            v128_t s1 =
                LoadSwizzledSource(inst.src1_reg, inst.src1_addr, inst.src1_swiz,
                                   (inst.flags & 1u) != 0, state_in_tmp, uniform_f,
                                   state.address_registers);
            s1 = wasm_f32x4_replace_lane(s1, 3, 1.0f);
            const v128_t s2 =
                LoadSwizzledSource(inst.src2_reg, inst.src2_addr, inst.src2_swiz,
                                   (inst.flags & 2u) != 0, state_in_tmp, uniform_f,
                                   state.address_registers);
            const v128_t p = SimdPicaMul(s1, s2);
            const float dot = (((0.0f + wasm_f32x4_extract_lane(p, 0)) +
                                wasm_f32x4_extract_lane(p, 1)) +
                               wasm_f32x4_extract_lane(p, 2)) +
                              wasm_f32x4_extract_lane(p, 3);
            StoreMaskedDest(inst.dest_idx, inst.dest_mask, wasm_f32x4_splat(dot), state_tmp_out);
            break;
        }

        case DecodedOp::MUL: {
            const v128_t s1 =
                LoadSwizzledSource(inst.src1_reg, inst.src1_addr, inst.src1_swiz,
                                   (inst.flags & 1u) != 0, state_in_tmp, uniform_f,
                                   state.address_registers);
            const v128_t s2 =
                LoadSwizzledSource(inst.src2_reg, inst.src2_addr, inst.src2_swiz,
                                   (inst.flags & 2u) != 0, state_in_tmp, uniform_f,
                                   state.address_registers);
            StoreMaskedDest(inst.dest_idx, inst.dest_mask, SimdPicaMul(s1, s2), state_tmp_out);
            break;
        }

        case DecodedOp::ADD: {
            const v128_t s1 =
                LoadSwizzledSource(inst.src1_reg, inst.src1_addr, inst.src1_swiz,
                                   (inst.flags & 1u) != 0, state_in_tmp, uniform_f,
                                   state.address_registers);
            const v128_t s2 =
                LoadSwizzledSource(inst.src2_reg, inst.src2_addr, inst.src2_swiz,
                                   (inst.flags & 2u) != 0, state_in_tmp, uniform_f,
                                   state.address_registers);
            StoreMaskedDest(inst.dest_idx, inst.dest_mask, wasm_f32x4_add(s1, s2), state_tmp_out);
            break;
        }

        case DecodedOp::MOV: {
            const v128_t s1 =
                LoadSwizzledSource(inst.src1_reg, inst.src1_addr, inst.src1_swiz,
                                   (inst.flags & 1u) != 0, state_in_tmp, uniform_f,
                                   state.address_registers);
            StoreMaskedDest(inst.dest_idx, inst.dest_mask, s1, state_tmp_out);
            break;
        }

        case DecodedOp::MAX: {
            const v128_t s1 =
                LoadSwizzledSource(inst.src1_reg, inst.src1_addr, inst.src1_swiz,
                                   (inst.flags & 1u) != 0, state_in_tmp, uniform_f,
                                   state.address_registers);
            const v128_t s2 =
                LoadSwizzledSource(inst.src2_reg, inst.src2_addr, inst.src2_swiz,
                                   (inst.flags & 2u) != 0, state_in_tmp, uniform_f,
                                   state.address_registers);
            StoreMaskedDest(inst.dest_idx, inst.dest_mask,
                            wasm_v128_bitselect(s1, s2, wasm_f32x4_gt(s1, s2)), state_tmp_out);
            break;
        }

        case DecodedOp::MIN: {
            const v128_t s1 =
                LoadSwizzledSource(inst.src1_reg, inst.src1_addr, inst.src1_swiz,
                                   (inst.flags & 1u) != 0, state_in_tmp, uniform_f,
                                   state.address_registers);
            const v128_t s2 =
                LoadSwizzledSource(inst.src2_reg, inst.src2_addr, inst.src2_swiz,
                                   (inst.flags & 2u) != 0, state_in_tmp, uniform_f,
                                   state.address_registers);
            StoreMaskedDest(inst.dest_idx, inst.dest_mask,
                            wasm_v128_bitselect(s1, s2, wasm_f32x4_lt(s1, s2)), state_tmp_out);
            break;
        }

        case DecodedOp::FLR: {
            const v128_t s1 =
                LoadSwizzledSource(inst.src1_reg, inst.src1_addr, inst.src1_swiz,
                                   (inst.flags & 1u) != 0, state_in_tmp, uniform_f,
                                   state.address_registers);
            StoreMaskedDest(inst.dest_idx, inst.dest_mask, wasm_f32x4_floor(s1), state_tmp_out);
            break;
        }

        case DecodedOp::RCP: {
            const float* p1 = ResolveSourcePtr(inst.src1_reg, inst.src1_addr, state_in_tmp,
                                               uniform_f, state.address_registers);
            float v0 = p1[inst.src1_swiz & 3u];
            if (inst.flags & 1u) {
                v0 = -v0;
            }
            StoreMaskedDest(inst.dest_idx, inst.dest_mask, wasm_f32x4_splat(1.0f / v0),
                            state_tmp_out);
            break;
        }

        case DecodedOp::RSQ: {
            const float* p1 = ResolveSourcePtr(inst.src1_reg, inst.src1_addr, state_in_tmp,
                                               uniform_f, state.address_registers);
            float v0 = p1[inst.src1_swiz & 3u];
            if (inst.flags & 1u) {
                v0 = -v0;
            }
            StoreMaskedDest(inst.dest_idx, inst.dest_mask, wasm_f32x4_splat(1.0f / std::sqrt(v0)),
                            state_tmp_out);
            break;
        }

        case DecodedOp::EX2: {
            const float* p1 = ResolveSourcePtr(inst.src1_reg, inst.src1_addr, state_in_tmp,
                                               uniform_f, state.address_registers);
            float v0 = p1[inst.src1_swiz & 3u];
            if (inst.flags & 1u) {
                v0 = -v0;
            }
            StoreMaskedDest(inst.dest_idx, inst.dest_mask, wasm_f32x4_splat(std::exp2(v0)),
                            state_tmp_out);
            break;
        }

        case DecodedOp::LG2: {
            const float* p1 = ResolveSourcePtr(inst.src1_reg, inst.src1_addr, state_in_tmp,
                                               uniform_f, state.address_registers);
            float v0 = p1[inst.src1_swiz & 3u];
            if (inst.flags & 1u) {
                v0 = -v0;
            }
            StoreMaskedDest(inst.dest_idx, inst.dest_mask, wasm_f32x4_splat(std::log2(v0)),
                            state_tmp_out);
            break;
        }

        case DecodedOp::MOVA: {
            const float* p1 = ResolveSourcePtr(inst.src1_reg, inst.src1_addr, state_in_tmp,
                                               uniform_f, state.address_registers);
            if (inst.dest_mask & 1u) {
                float v0 = p1[inst.src1_swiz & 3u];
                if (inst.flags & 1u) {
                    v0 = -v0;
                }
                state.address_registers[0] = static_cast<s32>(v0);
            }
            if (inst.dest_mask & 2u) {
                float v1 = p1[(inst.src1_swiz >> 2) & 3u];
                if (inst.flags & 1u) {
                    v1 = -v1;
                }
                state.address_registers[1] = static_cast<s32>(v1);
            }
            break;
        }

        case DecodedOp::SGE: {
            const v128_t s1 =
                LoadSwizzledSource(inst.src1_reg, inst.src1_addr, inst.src1_swiz,
                                   (inst.flags & 1u) != 0, state_in_tmp, uniform_f,
                                   state.address_registers);
            const v128_t s2 =
                LoadSwizzledSource(inst.src2_reg, inst.src2_addr, inst.src2_swiz,
                                   (inst.flags & 2u) != 0, state_in_tmp, uniform_f,
                                   state.address_registers);
            StoreMaskedDest(inst.dest_idx, inst.dest_mask,
                            wasm_v128_and(wasm_f32x4_ge(s1, s2), ones_v), state_tmp_out);
            break;
        }

        case DecodedOp::SLT: {
            const v128_t s1 =
                LoadSwizzledSource(inst.src1_reg, inst.src1_addr, inst.src1_swiz,
                                   (inst.flags & 1u) != 0, state_in_tmp, uniform_f,
                                   state.address_registers);
            const v128_t s2 =
                LoadSwizzledSource(inst.src2_reg, inst.src2_addr, inst.src2_swiz,
                                   (inst.flags & 2u) != 0, state_in_tmp, uniform_f,
                                   state.address_registers);
            StoreMaskedDest(inst.dest_idx, inst.dest_mask,
                            wasm_v128_and(wasm_f32x4_lt(s1, s2), ones_v), state_tmp_out);
            break;
        }

        case DecodedOp::CMP: {
            const float* p1 = ResolveSourcePtr(inst.src1_reg, inst.src1_addr, state_in_tmp,
                                               uniform_f, state.address_registers);
            const float* p2 = ResolveSourcePtr(inst.src2_reg, inst.src2_addr, state_in_tmp,
                                               uniform_f, state.address_registers);
            float a0 = p1[inst.src1_swiz & 3u];
            float a1 = p1[(inst.src1_swiz >> 2) & 3u];
            float b0 = p2[inst.src2_swiz & 3u];
            float b1 = p2[(inst.src2_swiz >> 2) & 3u];
            if (inst.flags & 1u) {
                a0 = -a0;
                a1 = -a1;
            }
            if (inst.flags & 2u) {
                b0 = -b0;
                b1 = -b1;
            }
            state.conditional_code[0] = CompareFloat(inst.aux0, a0, b0);
            state.conditional_code[1] = CompareFloat(inst.aux1, a1, b1);
            break;
        }

        case DecodedOp::END:
            should_stop = true;
            break;

        case DecodedOp::NOP:
            break;

        case DecodedOp::JMPC:
            if (EvaluateFlowCondition(state, inst.aux0, inst.aux1, inst.aux2)) {
                pc = static_cast<u32>(inst.dest_offset) - 1u;
            }
            break;

        case DecodedOp::JMPU:
            if (uniform_b[inst.aux0] == ((inst.flags & 1u) != 0)) {
                pc = static_cast<u32>(inst.dest_offset) - 1u;
            }
            break;

        case DecodedOp::CALL:
            call_stack.push_back({.end_address = inst.end_offset, .return_address = pc + 1u});
            pc = static_cast<u32>(inst.dest_offset) - 1u;
            break;

        case DecodedOp::CALLU:
            if (uniform_b[inst.aux0]) {
                call_stack.push_back({.end_address = inst.end_offset, .return_address = pc + 1u});
                pc = static_cast<u32>(inst.dest_offset) - 1u;
            }
            break;

        case DecodedOp::CALLC:
            if (EvaluateFlowCondition(state, inst.aux0, inst.aux1, inst.aux2)) {
                call_stack.push_back({.end_address = inst.end_offset, .return_address = pc + 1u});
                pc = static_cast<u32>(inst.dest_offset) - 1u;
            }
            break;

        case DecodedOp::IFU:
            if (uniform_b[inst.aux0]) {
                if_stack.push_back(
                    {.else_address = inst.dest_offset, .end_address = inst.end_offset});
            } else {
                pc = static_cast<u32>(inst.dest_offset) - 1u;
            }
            break;

        case DecodedOp::IFC:
            if (EvaluateFlowCondition(state, inst.aux0, inst.aux1, inst.aux2)) {
                if_stack.push_back(
                    {.else_address = inst.dest_offset, .end_address = inst.end_offset});
            } else {
                pc = static_cast<u32>(inst.dest_offset) - 1u;
            }
            break;

        case DecodedOp::LOOP: {
            const Common::Vec4<u8>& loop_param = uniform_i[inst.aux0];
            state.address_registers[2] = loop_param.y;
            const u8 previous_aL = static_cast<u8>(state.address_registers[2]);
            loop_stack.push_back({
                .entry_address = pc + 1u,
                .end_address = inst.end_offset,
                .loop_downcounter = loop_param.x,
                .address_increment = loop_param.z,
                .previous_aL = previous_aL,
            });
            state.address_registers[2] = loop_param.y;
            break;
        }

        case DecodedOp::BREAK:
            is_break = true;
            break;

        case DecodedOp::BREAKC:
            if (EvaluateFlowCondition(state, inst.aux0, inst.aux1, inst.aux2)) {
                is_break = true;
            }
            break;

        case DecodedOp::EMIT: {
            auto* emitter = state.emitter_ptr;
            ASSERT_MSG(emitter, "Execute EMIT on VS");
            emitter->Emit(state.output);
            break;
        }

        case DecodedOp::SETEMIT: {
            auto* emitter = state.emitter_ptr;
            ASSERT_MSG(emitter, "Execute SETEMIT on VS");
            emitter->vertex_id = inst.aux0;
            emitter->prim_emit = inst.aux1 != 0;
            emitter->winding = inst.aux2 != 0;
            break;
        }

        case DecodedOp::UNHANDLED:
            break;
        }

        ++pc;

        if ((call_stack.count | if_stack.count | loop_stack.count) != 0u) [[unlikely]] {
            const u32 old_next = old_pc + 1u;
            u32 next_pc = old_next;
            for (u32 i = 0; i < 4; ++i) {
                if (call_stack.empty() || call_stack.back().end_address != next_pc) {
                    break;
                }
                if (i < 3) {
                    pc = call_stack.back().return_address;
                    next_pc = pc;
                }
                call_stack.pop_back();
            }

            if (!if_stack.empty() && if_stack.back().else_address == old_next) {
                pc = if_stack.back().end_address;
                if_stack.pop_back();
            }

            if (!loop_stack.empty() && (loop_stack.back().end_address == old_next || is_break)) {
                auto& loop = loop_stack.back();
                state.address_registers[2] += loop.address_increment;
                if (!is_break && loop.loop_downcounter--) {
                    pc = loop.entry_address;
                } else {
                    pc = loop.end_address;
                    if (loop_stack.size() > 1) {
                        state.address_registers[2] = loop.previous_aL;
                    }
                    loop_stack.pop_back();
                }
            }
        }
    }
}
#endif

} // namespace

template <bool Debug>
static void RunInterpreter(const ShaderSetup& setup, ShaderUnit& state,
                           DebugData<Debug>& debug_data, unsigned entry_point) {
    FixedCircularStack<IfStackElement, 8> if_stack;
    FixedCircularStack<CallStackElement, 4> call_stack;
    FixedCircularStack<LoopStackElement, 4> loop_stack;
    u32 program_counter = entry_point;

    const auto do_if = [&](Instruction instr, bool condition) {
        if (condition) {
            if_stack.push_back({
                .else_address = instr.flow_control.dest_offset,
                .end_address = instr.flow_control.dest_offset + instr.flow_control.num_instructions,
            });
        } else {
            program_counter = instr.flow_control.dest_offset - 1;
        }
    };

    const auto do_call = [&](Instruction instr) {
        call_stack.push_back({
            .end_address = instr.flow_control.dest_offset + instr.flow_control.num_instructions,
            .return_address = program_counter + 1,
        });
        program_counter = instr.flow_control.dest_offset - 1;
    };

    const auto do_loop = [&](Instruction instr, const Common::Vec4<u8>& loop_param) {
        const u8 previous_aL = static_cast<u8>(state.address_registers[2]);
        loop_stack.push_back({
            .entry_address = program_counter + 1,
            .end_address = instr.flow_control.dest_offset + 1,
            .loop_downcounter = loop_param.x,
            .address_increment = loop_param.z,
            .previous_aL = previous_aL,
        });
        state.address_registers[2] = loop_param.y;
    };

    auto evaluate_condition = [&state](Instruction::FlowControlType flow_control) {
        using Op = Instruction::FlowControlType::Op;

        bool result_x = flow_control.refx.Value() == state.conditional_code[0];
        bool result_y = flow_control.refy.Value() == state.conditional_code[1];

        switch (flow_control.op) {
        case Op::Or:
            return result_x || result_y;
        case Op::And:
            return result_x && result_y;
        case Op::JustX:
            return result_x;
        case Op::JustY:
            return result_y;
        default:
            UNREACHABLE();
            return false;
        }
    };

    const auto& uniforms = setup.uniforms;
    const auto& swizzle_data = setup.GetSwizzleData();
    const auto& program_code = setup.GetProgramCode();

    // Constants for handling invalid inputs
    static f24 dummy_vec4_float24_zeros[4] = {f24::Zero(), f24::Zero(), f24::Zero(), f24::Zero()};
    static f24 dummy_vec4_float24_ones[4] = {f24::One(), f24::One(), f24::One(), f24::One()};

    u32 iteration = 0;
    bool should_stop = false;
    while (!should_stop) {
        bool is_break = false;
        const u32 old_program_counter = program_counter;

        Instruction instr{};
        if (program_counter < MAX_PROGRAM_CODE_LENGTH - 1) {
            instr.hex = program_code[program_counter];
        } else {
            instr.opcode.Assign(OpCode::Id::END);
        }

        const SwizzlePattern swizzle = {swizzle_data[instr.common.operand_desc_id]};

        Record<DebugDataRecord::CUR_INSTR>(debug_data, iteration, program_counter);
        if (iteration > 0)
            Record<DebugDataRecord::NEXT_INSTR>(debug_data, iteration - 1, program_counter);

        debug_data.max_offset = std::max<u32>(debug_data.max_offset, 1 + program_counter);

        auto LookupSourceRegister = [&](const SourceRegister& source_reg,
                                        int address_register_index) -> const f24* {
            int index = source_reg.GetIndex();
            switch (source_reg.GetRegisterType()) {
            case RegisterType::Input:
                return &state.input[index].x;

            case RegisterType::Temporary:
                return &state.temporary[index].x;

            case RegisterType::FloatUniform:
                if (address_register_index != 0) {
                    int offset = state.address_registers[address_register_index - 1];
                    if (offset < std::numeric_limits<s8>::min() ||
                        offset > std::numeric_limits<s8>::max()) [[unlikely]] {
                        offset = 0;
                    }
                    index = (index + offset) & 0x7F;
                    // If the index is above 96, the result is all one.
                    if (index >= 96) [[unlikely]] {
                        return dummy_vec4_float24_ones;
                    }
                }
                return &uniforms.f[index].x;

            default:
                return dummy_vec4_float24_zeros;
            }
        };

        switch (instr.opcode.Value().GetInfo().type) {
        case OpCode::Type::Arithmetic: {
            const bool is_inverted =
                (0 != (instr.opcode.Value().GetInfo().subtype & OpCode::Info::SrcInversed));

            const f24* src1_ =
                LookupSourceRegister(instr.common.GetSrc1(is_inverted),
                                     !is_inverted * instr.common.address_register_index);
            const f24* src2_ =
                LookupSourceRegister(instr.common.GetSrc2(is_inverted),
                                     is_inverted * instr.common.address_register_index);

            const bool negate_src1 = swizzle.negate_src1.Value() != 0;
            const bool negate_src2 = swizzle.negate_src2.Value() != 0;

            f24 src1[4] = {
                src1_[(int)swizzle.src1_selector_0.Value()],
                src1_[(int)swizzle.src1_selector_1.Value()],
                src1_[(int)swizzle.src1_selector_2.Value()],
                src1_[(int)swizzle.src1_selector_3.Value()],
            };
            if (negate_src1) {
                src1[0] = -src1[0];
                src1[1] = -src1[1];
                src1[2] = -src1[2];
                src1[3] = -src1[3];
            }
            f24 src2[4] = {
                src2_[(int)swizzle.src2_selector_0.Value()],
                src2_[(int)swizzle.src2_selector_1.Value()],
                src2_[(int)swizzle.src2_selector_2.Value()],
                src2_[(int)swizzle.src2_selector_3.Value()],
            };
            if (negate_src2) {
                src2[0] = -src2[0];
                src2[1] = -src2[1];
                src2[2] = -src2[2];
                src2[3] = -src2[3];
            }

            f24* dest = (instr.common.dest.Value() < 0x10)
                            ? &state.output[instr.common.dest.Value().GetIndex()][0]
                        : (instr.common.dest.Value() < 0x20)
                            ? &state.temporary[instr.common.dest.Value().GetIndex()][0]
                            : dummy_vec4_float24_zeros;

            debug_data.max_opdesc_id =
                std::max<u32>(debug_data.max_opdesc_id, 1 + instr.common.operand_desc_id);

            switch (instr.opcode.Value().EffectiveOpCode()) {
            case OpCode::Id::ADD: {
                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                Record<DebugDataRecord::SRC2>(debug_data, iteration, src2);
                Record<DebugDataRecord::DEST_IN>(debug_data, iteration, dest);
                for (int i = 0; i < 4; ++i) {
                    if (!swizzle.DestComponentEnabled(i))
                        continue;

                    dest[i] = src1[i] + src2[i];
                }
                Record<DebugDataRecord::DEST_OUT>(debug_data, iteration, dest);
                break;
            }

            case OpCode::Id::MUL: {
                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                Record<DebugDataRecord::SRC2>(debug_data, iteration, src2);
                Record<DebugDataRecord::DEST_IN>(debug_data, iteration, dest);
                for (int i = 0; i < 4; ++i) {
                    if (!swizzle.DestComponentEnabled(i))
                        continue;

                    dest[i] = src1[i] * src2[i];
                }
                Record<DebugDataRecord::DEST_OUT>(debug_data, iteration, dest);
                break;
            }

            case OpCode::Id::FLR:
                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                Record<DebugDataRecord::DEST_IN>(debug_data, iteration, dest);
                for (int i = 0; i < 4; ++i) {
                    if (!swizzle.DestComponentEnabled(i))
                        continue;

                    dest[i] = f24::FromFloat32(std::floor(src1[i].ToFloat32()));
                }
                Record<DebugDataRecord::DEST_OUT>(debug_data, iteration, dest);
                break;

            case OpCode::Id::MAX:
                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                Record<DebugDataRecord::SRC2>(debug_data, iteration, src2);
                Record<DebugDataRecord::DEST_IN>(debug_data, iteration, dest);
                for (int i = 0; i < 4; ++i) {
                    if (!swizzle.DestComponentEnabled(i))
                        continue;

                    dest[i] = (src1[i] > src2[i]) ? src1[i] : src2[i];
                }
                Record<DebugDataRecord::DEST_OUT>(debug_data, iteration, dest);
                break;

            case OpCode::Id::MIN:
                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                Record<DebugDataRecord::SRC2>(debug_data, iteration, src2);
                Record<DebugDataRecord::DEST_IN>(debug_data, iteration, dest);
                for (int i = 0; i < 4; ++i) {
                    if (!swizzle.DestComponentEnabled(i))
                        continue;

                    dest[i] = (src1[i] < src2[i]) ? src1[i] : src2[i];
                }
                Record<DebugDataRecord::DEST_OUT>(debug_data, iteration, dest);
                break;

            case OpCode::Id::DP3:
            case OpCode::Id::DP4:
            case OpCode::Id::DPH:
            case OpCode::Id::DPHI: {
                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                Record<DebugDataRecord::SRC2>(debug_data, iteration, src2);
                Record<DebugDataRecord::DEST_IN>(debug_data, iteration, dest);

                OpCode::Id opcode = instr.opcode.Value().EffectiveOpCode();
                if (opcode == OpCode::Id::DPH || opcode == OpCode::Id::DPHI)
                    src1[3] = f24::One();

                int num_components = (opcode == OpCode::Id::DP3) ? 3 : 4;
                f24 dot = std::inner_product(src1, src1 + num_components, src2, f24::Zero());

                for (int i = 0; i < 4; ++i) {
                    if (!swizzle.DestComponentEnabled(i))
                        continue;

                    dest[i] = dot;
                }
                Record<DebugDataRecord::DEST_OUT>(debug_data, iteration, dest);
                break;
            }

            case OpCode::Id::RCP: {
                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                Record<DebugDataRecord::DEST_IN>(debug_data, iteration, dest);
                f24 rcp_res = f24::FromFloat32(1.0f / src1[0].ToFloat32());
                for (int i = 0; i < 4; ++i) {
                    if (!swizzle.DestComponentEnabled(i))
                        continue;

                    dest[i] = rcp_res;
                }
                Record<DebugDataRecord::DEST_OUT>(debug_data, iteration, dest);
                break;
            }

            case OpCode::Id::RSQ: {
                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                Record<DebugDataRecord::DEST_IN>(debug_data, iteration, dest);
                f24 rsq_res = f24::FromFloat32(1.0f / std::sqrt(src1[0].ToFloat32()));
                for (int i = 0; i < 4; ++i) {
                    if (!swizzle.DestComponentEnabled(i))
                        continue;

                    dest[i] = rsq_res;
                }
                Record<DebugDataRecord::DEST_OUT>(debug_data, iteration, dest);
                break;
            }

            case OpCode::Id::MOVA: {
                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                for (int i = 0; i < 2; ++i) {
                    if (!swizzle.DestComponentEnabled(i))
                        continue;

                    state.address_registers[i] = static_cast<s32>(src1[i].ToFloat32());
                }
                Record<DebugDataRecord::ADDR_REG_OUT>(debug_data, iteration,
                                                      state.address_registers);
                break;
            }

            case OpCode::Id::MOV: {
                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                Record<DebugDataRecord::DEST_IN>(debug_data, iteration, dest);
                for (int i = 0; i < 4; ++i) {
                    if (!swizzle.DestComponentEnabled(i))
                        continue;

                    dest[i] = src1[i];
                }
                Record<DebugDataRecord::DEST_OUT>(debug_data, iteration, dest);
                break;
            }

            case OpCode::Id::SGE:
            case OpCode::Id::SGEI:
                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                Record<DebugDataRecord::SRC2>(debug_data, iteration, src2);
                Record<DebugDataRecord::DEST_IN>(debug_data, iteration, dest);
                for (int i = 0; i < 4; ++i) {
                    if (!swizzle.DestComponentEnabled(i))
                        continue;

                    dest[i] = (src1[i] >= src2[i]) ? f24::One() : f24::Zero();
                }
                Record<DebugDataRecord::DEST_OUT>(debug_data, iteration, dest);
                break;

            case OpCode::Id::SLT:
            case OpCode::Id::SLTI:
                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                Record<DebugDataRecord::SRC2>(debug_data, iteration, src2);
                Record<DebugDataRecord::DEST_IN>(debug_data, iteration, dest);
                for (int i = 0; i < 4; ++i) {
                    if (!swizzle.DestComponentEnabled(i))
                        continue;

                    dest[i] = (src1[i] < src2[i]) ? f24::One() : f24::Zero();
                }
                Record<DebugDataRecord::DEST_OUT>(debug_data, iteration, dest);
                break;

            case OpCode::Id::CMP:
                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                Record<DebugDataRecord::SRC2>(debug_data, iteration, src2);
                for (int i = 0; i < 2; ++i) {
                    auto compare_op = instr.common.compare_op;
                    auto op = (i == 0) ? compare_op.x.Value() : compare_op.y.Value();

                    switch (op) {
                    case Instruction::Common::CompareOpType::Equal:
                        state.conditional_code[i] = (src1[i] == src2[i]);
                        break;

                    case Instruction::Common::CompareOpType::NotEqual:
                        state.conditional_code[i] = (src1[i] != src2[i]);
                        break;

                    case Instruction::Common::CompareOpType::LessThan:
                        state.conditional_code[i] = (src1[i] < src2[i]);
                        break;

                    case Instruction::Common::CompareOpType::LessEqual:
                        state.conditional_code[i] = (src1[i] <= src2[i]);
                        break;

                    case Instruction::Common::CompareOpType::GreaterThan:
                        state.conditional_code[i] = (src1[i] > src2[i]);
                        break;

                    case Instruction::Common::CompareOpType::GreaterEqual:
                        state.conditional_code[i] = (src1[i] >= src2[i]);
                        break;

                    default:
                        LOG_ERROR(HW_GPU, "Unknown compare mode {:x}", static_cast<int>(op));
                        break;
                    }
                }
                Record<DebugDataRecord::CMP_RESULT>(debug_data, iteration, state.conditional_code);
                break;

            case OpCode::Id::EX2: {
                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                Record<DebugDataRecord::DEST_IN>(debug_data, iteration, dest);

                f24 ex2_res = f24::FromFloat32(std::exp2(src1[0].ToFloat32()));
                for (int i = 0; i < 4; ++i) {
                    if (!swizzle.DestComponentEnabled(i))
                        continue;

                    dest[i] = ex2_res;
                }

                Record<DebugDataRecord::DEST_OUT>(debug_data, iteration, dest);
                break;
            }

            case OpCode::Id::LG2: {
                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                Record<DebugDataRecord::DEST_IN>(debug_data, iteration, dest);

                f24 lg2_res = f24::FromFloat32(std::log2(src1[0].ToFloat32()));
                for (int i = 0; i < 4; ++i) {
                    if (!swizzle.DestComponentEnabled(i))
                        continue;

                    dest[i] = lg2_res;
                }

                Record<DebugDataRecord::DEST_OUT>(debug_data, iteration, dest);
                break;
            }

            default:
                LOG_ERROR(HW_GPU, "Unhandled arithmetic instruction: 0x{:02x} ({}): 0x{:08x}",
                          (int)instr.opcode.Value().EffectiveOpCode(),
                          instr.opcode.Value().GetInfo().name, instr.hex);
                DEBUG_ASSERT(false);
                break;
            }

            break;
        }

        case OpCode::Type::MultiplyAdd: {
            if ((instr.opcode.Value().EffectiveOpCode() == OpCode::Id::MAD) ||
                (instr.opcode.Value().EffectiveOpCode() == OpCode::Id::MADI)) {
                const SwizzlePattern& mad_swizzle = *reinterpret_cast<const SwizzlePattern*>(
                    &swizzle_data[instr.mad.operand_desc_id]);

                bool is_inverted = (instr.opcode.Value().EffectiveOpCode() == OpCode::Id::MADI);

                const f24* src1_ = LookupSourceRegister(instr.mad.GetSrc1(is_inverted), 0);
                const f24* src2_ =
                    LookupSourceRegister(instr.mad.GetSrc2(is_inverted),
                                         !is_inverted * instr.mad.address_register_index);
                const f24* src3_ = LookupSourceRegister(
                    instr.mad.GetSrc3(is_inverted), is_inverted * instr.mad.address_register_index);

                const bool negate_src1 = mad_swizzle.negate_src1.Value() != 0;
                const bool negate_src2 = mad_swizzle.negate_src2.Value() != 0;
                const bool negate_src3 = mad_swizzle.negate_src3.Value() != 0;

                f24 src1[4] = {
                    src1_[(int)mad_swizzle.src1_selector_0.Value()],
                    src1_[(int)mad_swizzle.src1_selector_1.Value()],
                    src1_[(int)mad_swizzle.src1_selector_2.Value()],
                    src1_[(int)mad_swizzle.src1_selector_3.Value()],
                };
                if (negate_src1) {
                    src1[0] = -src1[0];
                    src1[1] = -src1[1];
                    src1[2] = -src1[2];
                    src1[3] = -src1[3];
                }
                f24 src2[4] = {
                    src2_[(int)mad_swizzle.src2_selector_0.Value()],
                    src2_[(int)mad_swizzle.src2_selector_1.Value()],
                    src2_[(int)mad_swizzle.src2_selector_2.Value()],
                    src2_[(int)mad_swizzle.src2_selector_3.Value()],
                };
                if (negate_src2) {
                    src2[0] = -src2[0];
                    src2[1] = -src2[1];
                    src2[2] = -src2[2];
                    src2[3] = -src2[3];
                }
                f24 src3[4] = {
                    src3_[(int)mad_swizzle.src3_selector_0.Value()],
                    src3_[(int)mad_swizzle.src3_selector_1.Value()],
                    src3_[(int)mad_swizzle.src3_selector_2.Value()],
                    src3_[(int)mad_swizzle.src3_selector_3.Value()],
                };
                if (negate_src3) {
                    src3[0] = -src3[0];
                    src3[1] = -src3[1];
                    src3[2] = -src3[2];
                    src3[3] = -src3[3];
                }

                f24* dest = (instr.mad.dest.Value() < 0x10)
                                ? &state.output[instr.mad.dest.Value().GetIndex()][0]
                            : (instr.mad.dest.Value() < 0x20)
                                ? &state.temporary[instr.mad.dest.Value().GetIndex()][0]
                                : dummy_vec4_float24_zeros;

                Record<DebugDataRecord::SRC1>(debug_data, iteration, src1);
                Record<DebugDataRecord::SRC2>(debug_data, iteration, src2);
                Record<DebugDataRecord::SRC3>(debug_data, iteration, src3);
                Record<DebugDataRecord::DEST_IN>(debug_data, iteration, dest);
                for (int i = 0; i < 4; ++i) {
                    if (!mad_swizzle.DestComponentEnabled(i))
                        continue;

                    dest[i] = src1[i] * src2[i] + src3[i];
                }
                Record<DebugDataRecord::DEST_OUT>(debug_data, iteration, dest);
            } else {
                LOG_ERROR(HW_GPU, "Unhandled multiply-add instruction: 0x{:02x} ({}): 0x{:08x}",
                          (int)instr.opcode.Value().EffectiveOpCode(),
                          instr.opcode.Value().GetInfo().name, instr.hex);
            }
            break;
        }

        default: {
            switch (instr.opcode.Value()) {
            case OpCode::Id::END:
                should_stop = true;
                break;

            case OpCode::Id::JMPC:
                Record<DebugDataRecord::COND_CMP_IN>(debug_data, iteration, state.conditional_code);
                if (evaluate_condition(instr.flow_control)) {
                    program_counter = instr.flow_control.dest_offset - 1;
                }
                break;

            case OpCode::Id::JMPU:
                Record<DebugDataRecord::COND_BOOL_IN>(
                    debug_data, iteration, uniforms.b[instr.flow_control.bool_uniform_id]);

                if (uniforms.b[instr.flow_control.bool_uniform_id] ==
                    !(instr.flow_control.num_instructions & 1)) {
                    program_counter = instr.flow_control.dest_offset - 1;
                }
                break;

            case OpCode::Id::CALL:
                do_call(instr);
                break;

            case OpCode::Id::CALLU:
                Record<DebugDataRecord::COND_BOOL_IN>(
                    debug_data, iteration, uniforms.b[instr.flow_control.bool_uniform_id]);
                if (uniforms.b[instr.flow_control.bool_uniform_id]) {
                    do_call(instr);
                }
                break;

            case OpCode::Id::CALLC:
                Record<DebugDataRecord::COND_CMP_IN>(debug_data, iteration, state.conditional_code);
                if (evaluate_condition(instr.flow_control)) {
                    do_call(instr);
                }
                break;

            case OpCode::Id::NOP:
                break;

            case OpCode::Id::IFU: {
                Record<DebugDataRecord::COND_BOOL_IN>(
                    debug_data, iteration, uniforms.b[instr.flow_control.bool_uniform_id]);
                const bool cond = uniforms.b[instr.flow_control.bool_uniform_id];
                do_if(instr, cond);
                break;
            }

            case OpCode::Id::IFC: {
                Record<DebugDataRecord::COND_CMP_IN>(debug_data, iteration, state.conditional_code);
                const bool cond = evaluate_condition(instr.flow_control);
                do_if(instr, cond);
                break;
            }

            case OpCode::Id::LOOP: {
                const Common::Vec4<u8>& loop_param = uniforms.i[instr.flow_control.int_uniform_id];
                state.address_registers[2] = loop_param.y;

                Record<DebugDataRecord::LOOP_INT_IN>(debug_data, iteration, loop_param);
                do_loop(instr, loop_param);
                Record<DebugDataRecord::ADDR_REG_OUT>(debug_data, iteration,
                                                      state.address_registers);
                break;
            }

            case OpCode::Id::BREAK: {
                is_break = true;
                Record<DebugDataRecord::ADDR_REG_OUT>(debug_data, iteration,
                                                      state.address_registers);
                break;
            }

            case OpCode::Id::BREAKC: {
                Record<DebugDataRecord::COND_CMP_IN>(debug_data, iteration, state.conditional_code);
                if (evaluate_condition(instr.flow_control)) {
                    is_break = true;
                }
                Record<DebugDataRecord::ADDR_REG_OUT>(debug_data, iteration,
                                                      state.address_registers);
                break;
            }

            case OpCode::Id::EMIT: {
                auto* emitter = state.emitter_ptr;
                ASSERT_MSG(emitter, "Execute EMIT on VS");
                emitter->Emit(state.output);
                break;
            }

            case OpCode::Id::SETEMIT: {
                auto* emitter = state.emitter_ptr;
                ASSERT_MSG(emitter, "Execute SETEMIT on VS");
                emitter->vertex_id = instr.setemit.vertex_id;
                emitter->prim_emit = instr.setemit.prim_emit != 0;
                emitter->winding = instr.setemit.winding != 0;
                break;
            }

            default:
                LOG_ERROR(HW_GPU, "Unhandled instruction: 0x{:02x} ({}): 0x{:08x}",
                          (int)instr.opcode.Value().EffectiveOpCode(),
                          instr.opcode.Value().GetInfo().name, instr.hex);
                break;
            }

            break;
        }
        }

        ++program_counter;
        ++iteration;

        u32 next_program_counter = old_program_counter + 1;
        for (u32 i = 0; i < 4; i++) {
            if (call_stack.empty() || call_stack.back().end_address != next_program_counter)
                break;
            if (i < 3) {
                program_counter = call_stack.back().return_address;
                next_program_counter = program_counter;
            }
            call_stack.pop_back();
        }

        if (!if_stack.empty() && if_stack.back().else_address == old_program_counter + 1) {
            program_counter = if_stack.back().end_address;
            if_stack.pop_back();
        }

        if (!loop_stack.empty() &&
            (loop_stack.back().end_address == old_program_counter + 1 || is_break)) {
            auto& loop = loop_stack.back();
            state.address_registers[2] += loop.address_increment;
            if (!is_break && loop.loop_downcounter--) {
                program_counter = loop.entry_address;
            } else {
                program_counter = loop.end_address;
                if (loop_stack.size() > 1)
                    state.address_registers[2] = loop.previous_aL;
                loop_stack.pop_back();
            }
        }
    }
}

InterpreterEngine::InterpreterEngine() = default;

InterpreterEngine::~InterpreterEngine() = default;

void InterpreterEngine::SetupBatch(ShaderSetup& setup, unsigned int entry_point) {
    ASSERT(entry_point < MAX_PROGRAM_CODE_LENGTH);
    setup.DoProgramCodeFixup();
    setup.entry_point = entry_point;

#ifdef __wasm_simd128__
    if (setup.cached_shader != nullptr) [[likely]] {
        return;
    }
    const u32 prog_size =
        std::min<u32>(MAX_PROGRAM_CODE_LENGTH - 1,
                      std::max<u32>(setup.GetBiggestProgramSize(), entry_point + 1u));
    const ProgramCacheKey key{
        .program_hash = setup.GetProgramCodeHash(),
        .swizzle_hash = setup.GetSwizzleDataHash(),
        .program_size = prog_size,
    };
    auto it = program_cache.find(key);
    if (it == program_cache.end()) {
        auto [inserted, _] = program_cache.emplace(key, DecodeProgram(setup, prog_size));
        it = inserted;
    }
    setup.cached_shader = it->second.get();
#endif
}

MICROPROFILE_DEFINE(GPU_Shader, "GPU", "Shader", MP_RGB(50, 50, 240));

void InterpreterEngine::Run(const ShaderSetup& setup, ShaderUnit& state) const {
    MICROPROFILE_SCOPE(GPU_Shader);

#ifdef __wasm_simd128__
    if (const auto* prog = static_cast<const DecodedShaderProgram*>(setup.cached_shader);
        prog != nullptr) [[likely]] {
        RunDecodedSimdInterpreter(*prog, setup, state, setup.entry_point);
        return;
    }
#endif

    DebugData<false> dummy_debug_data;
    RunInterpreter(setup, state, dummy_debug_data, setup.entry_point);
}

DebugData<true> InterpreterEngine::ProduceDebugInfo(const ShaderSetup& setup,
                                                    const AttributeBuffer& input,
                                                    const ShaderRegs& config) const {
    ShaderUnit state;
    DebugData<true> debug_data;

    // Setup input register table
    state.input.fill(Common::Vec4<f24>::AssignToAll(f24::Zero()));
    state.LoadInput(config, input);
    RunInterpreter(setup, state, debug_data, setup.entry_point);
    return debug_data;
}

} // namespace Pica::Shader

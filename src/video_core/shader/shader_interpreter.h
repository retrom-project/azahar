// Copyright 2014 Citra Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <memory>
#include <unordered_map>
#include "video_core/pica/output_vertex.h"
#include "video_core/shader/debug_data.h"
#include "video_core/shader/shader.h"

namespace Pica {
struct ShaderRegs;
}

namespace Pica::Shader {

struct DecodedShaderProgram;

class InterpreterEngine final : public ShaderEngine {
public:
    InterpreterEngine();
    ~InterpreterEngine() override;

    void SetupBatch(ShaderSetup& setup, u32 entry_point) override;
    void Run(const ShaderSetup& setup, ShaderUnit& state) const override;

    /**
     * Produce debug information based on the given shader and input vertex
     * @param setup  Shader engine state
     * @param input  Input vertex into the shader
     * @param config Configuration object for the shader pipeline
     * @return Debug information for this shader with regards to the given vertex
     */
    DebugData<true> ProduceDebugInfo(const ShaderSetup& setup, const AttributeBuffer& input,
                                     const ShaderRegs& config) const;

private:
    struct ProgramCacheKey {
        u64 program_hash;
        u64 swizzle_hash;
        u32 program_size;

        bool operator==(const ProgramCacheKey& other) const = default;
    };

    struct ProgramCacheKeyHash {
        std::size_t operator()(const ProgramCacheKey& k) const noexcept {
            return static_cast<std::size_t>(k.program_hash ^ (k.swizzle_hash * 0x9e3779b97f4a7c15ULL) ^
                                            (static_cast<u64>(k.program_size) << 32));
        }
    };

    std::unordered_map<ProgramCacheKey, std::unique_ptr<DecodedShaderProgram>, ProgramCacheKeyHash>
        program_cache;
};

} // namespace Pica::Shader

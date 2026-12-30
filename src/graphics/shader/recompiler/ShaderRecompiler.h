#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_SHADERRECOMPILER_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_SHADERRECOMPILER_H_

#include "common/common.h"
#include "common/stringUtils.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/shader.h"

#include <span>
#include <vector>

namespace Libs::Graphics::ShaderRecompiler {

struct CompileOptions {
	ShaderType                  stage           = ShaderType::Compute;
	uint32_t                    wave_size       = 64;
	uint32_t                    user_data_base  = 0;
	uint64_t                    shader_hash     = 0;
	bool                        dump_ir                    = true;
	bool                        early_dump                 = false;
	// VK_KHR_maintenance8 is enabled (dynamic image sample texel offsets are valid SPIR-V). Only the
	// host's SPIR-V validation reads it; the emitted code does not depend on it.
	bool                        maintenance8_enabled       = false;
	const char*                 dump_label                 = nullptr;
	std::span<const uint32_t>   user_data;
	std::span<const uint32_t>   back_code;
	ShaderStageInputInfo        input_info;
	// Also emit CompileResult::spirv_second: of a GET_LOD_STATS-instrumented pixel shader the one
	// without that feedback (KYTY_LOD_STATS_PLAIN_VARIANT), of a vertex shader the one for joined
	// draws (KYTY_JOIN_DRAWS).
	bool                        second_module = false;
};

// A function an S_SWAPPC_B64 call jumps to, as the dispatch's user data gives it: `address` is the
// value of user SGPRs s[user_sgpr:user_sgpr+1]; the callee returns through s[return_sgpr:+1].
struct CallTarget {
	uint64_t address     = 0;
	uint32_t user_sgpr   = 0;
	uint32_t return_sgpr = 0;
};

struct TranslateResult {
	IR::Program program;
	std::string decoded_dump;
	std::string cfg_dump;
	bool        skip_dispatch = false;
	// Only for a program skipped because it calls through S_SWAPPC_B64 (KYTY_SRT_VARIANT_READS).
	std::vector<CallTarget> call_targets;
};

struct CompileResult {
	std::vector<uint32_t>  spirv;
	// The second module of the program, with the same bindings: a pixel shader without its
	// GET_LOD_STATS feedback (Spirv::EmitProgram mip_stats_records=false), a vertex shader for joined
	// draws (Spirv::EmitJoinedProgram). Empty unless requested and the program has one.
	std::vector<uint32_t>  spirv_second;
	std::string            decoded_dump;
	std::string            ir_dump;
	IR::Program            program;
};

[[nodiscard]] TranslateResult TranslateProgram(std::span<const uint32_t> code,
                                               const CompileOptions& options);
[[nodiscard]] CompileResult CompileProgram(TranslateResult translated,
                                           const CompileOptions& options,
                                           const IR::ResourceSpecialization& specialization,
	                                       uint32_t push_data_start_dword = 0);

} // namespace Libs::Graphics::ShaderRecompiler

#endif /* EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_SHADERRECOMPILER_H_ */

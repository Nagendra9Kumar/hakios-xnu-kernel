// Mali-G720 MC8 (MT6899, PAN_ARCH=12, CSF v3.6) Backend adapter for arcturus-engine.
//
// SPDX-License-Identifier: MIT
#include "compile.hpp"

#ifdef ARCTURUS_ENGINE_MESA

#ifdef ARCTURUS_ENGINE_MALI
#include "arcturus-engine/mali_exec.hpp"
#endif

namespace arcturus::engine {

namespace {

class MaliBackend final : public Backend {
public:
    const nir_shader_compiler_options* options(std::string* why) override {
#ifdef ARCTURUS_ENGINE_MALI
        (void)why;
        return nullptr;
#else
        refuse(why, "Mali-G720 compiler is not linked in this build (build with ARCTURUS_ENGINE_MALI=1 and PAN_ARCH=12 Mesa archives)");
        return nullptr;
#endif
    }

    bool compile(Translation&, bool, std::string* why) override {
        return refuse(why, "use mali_pan_compile_air() / mali_pan_compile_air_pair() for Mali-G720 CSF v3.6 pipelines");
    }

    bool fillKernel(Translation&, const KernelHome&, uint32_t, std::string* why) override {
        return refuse(why, "Mali-G720 uses mali_compiled_shader + mali_pan_emit_compute() descriptors");
    }

    bool fillStage(Translation&, const OutputClasses&, Stage&, std::string* why) override {
        return refuse(why, "Mali-G720 uses mali_compiled_shader + mali_pan_emit_gfx() descriptors");
    }

    bool oneBufferTable() const override { return false; }
    bool thrifty(bool) override { return false; }
    bool linked(const Stage&, const Stage&, const Linkage&, std::string*) override { return true; }
};

}  // namespace

Backend* maliBackend() {
    static MaliBackend instance;
    return &instance;
}

}  // namespace arcturus::engine

#endif  // ARCTURUS_ENGINE_MESA

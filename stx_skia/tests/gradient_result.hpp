#pragma once
// The gradient factories return SkGradientShaderResult; shader_of gives its shader, for a test
// that only draws with the shader.

#include "include/effects/SkGradient.h"

#include <utility>

inline sk_sp<SkShader> shader_of(SkGradientShaderResult made) {
    sk_sp<SkShader> shader = std::move(made.shader);
    return shader;
}

#version 450
/* Stage 2B Adreno 510 3D graphics smoke fragment shader.
 * Outputs RGBA = (1.0, 0.5, 0.25, 1.0) -> 0xFF4080FF in R8G8B8A8_UNORM. */
layout(location = 0) out vec4 outColor;
void main() {
    outColor = vec4(1.0, 0.5, 0.25, 1.0);
}

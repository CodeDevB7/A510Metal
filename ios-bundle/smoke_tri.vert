#version 450
/* Stage 2B Adreno 510 3D graphics smoke vertex shader.
 * Draws a large triangle covering the center of the 64x64 target while leaving
 * pixel (0,0) untouched so both clear color and rendered fragment color are verified. */
void main() {
    const vec2 pos[3] = vec2[3](
        vec2( 0.0, -0.75),
        vec2( 0.75, 0.75),
        vec2(-0.75, 0.75)
    );
    gl_Position = vec4(pos[gl_VertexIndex], 0.5, 1.0);
}

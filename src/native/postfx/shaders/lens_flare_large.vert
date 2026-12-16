#version 450
// The large ghosts' image over the whole flare image (lens_flare_large.frag).
layout(location = 0) out vec2 uv;
void main() {
  uv = vec2(gl_VertexIndex & 1, gl_VertexIndex >> 1) * 2;
  gl_Position = vec4(uv * 2 - 1, 0, 1);
}

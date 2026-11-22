#version 450
// A full-target quad for depth_fill.frag. Clip space as Direct3D has it (y up).
layout(location = 0) in vec2 position;
layout(location = 0) out vec2 uv;
void main() {
  uv = vec2(position.x * 0.5 + 0.5, 0.5 - position.y * 0.5);
  gl_Position = vec4(position, 0.0, 1.0);
}

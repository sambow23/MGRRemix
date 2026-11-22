#version 450
// The scene's depth as the game's own depth texture holds it, for the game's
// soft particles, which fade where they meet a surface: they read a value v
// there and take v * decode.y + decode.x for the distance from the camera.
// The depth buffer holds scale + offset / distance (see host_passes.cpp).
layout(set = 0, binding = 0) uniform sampler2D sceneDepth;
layout(push_constant) uniform Parameters {
  float scale;
  float offset;
  vec2 decode;
} parameters;
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;
void main() {
  float d = texture(sceneDepth, uv).r;
  float denominator = d - parameters.scale;
  float distance = abs(denominator) < 1e-9 ? 1e9 : clamp(parameters.offset / denominator, 0.0, 1e9);
  color = vec4((distance - parameters.decode.x) / parameters.decode.y, 0.0, 0.0, 1.0);
}

#version 450
// The scene's depth as the runtime's renderer left it (a copy of the frame's
// depth buffer, in the game's own projection, which the runtime's camera is
// given unchanged), into the depth the game's own draws are tested against.
layout(set = 0, binding = 0) uniform sampler2D sceneDepth;
layout(location = 0) in vec2 uv;
void main() {
  gl_FragDepth = texture(sceneDepth, uv).r;
}

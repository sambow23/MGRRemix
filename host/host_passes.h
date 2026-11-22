// The game's own Direct3D 9 shaders, compiled to SPIR-V and replayed by the
// runtime as host passes: draws onto the finished frame, before the interface
// layer.
#pragma once

#include "../bridge/protocol.h"

#include <windows.h>

namespace host_passes {
  // remix: the loaded runtime, for its named exports. log: printf-style.
  bool initialize(HMODULE remix, void (*log)(const char *format, ...));
  void shader(const mgrr::HostShaderCmd &cmd);
  void texture(const mgrr::HostTextureCmd &cmd);
  void draw(const mgrr::HostDrawCmd &cmd);
  // The frame's projection (Direct3D row-vector layout), for the scene depth the game's draws are tested against.
  void projection(const float matrix[16]);
  // Hands the frame's draws to the runtime; called before each Present.
  // width, height: the frame's size in pixels.
  void submit(uint32_t width, uint32_t height);
} // namespace host_passes

// Game-side end of the bridge: starts the 64-bit host and writes commands into
// the shared ring. One thread (the game's render thread) may use it.
#pragma once

#include "../bridge/protocol.h"

#include <cstddef>

namespace mgrr {

  struct Surface {
    uint64_t material;
    const Vertex *vertices;
    uint32_t vertexCount;
    const uint32_t *indices;
    uint32_t indexCount;
    // Skinning, or bonesPerVertex 0: per vertex, that many weights and bone indices.
    uint32_t bonesPerVertex = 0;
    const float *weights = nullptr;
    const uint32_t *bones = nullptr;
  };

  class Client {
  public:
    enum Status { kStopped, kStarting, kReady };
    // hostPath: mgrr_host.exe; remixPath: remix.dll. window: the game's window
    // (0 gives the host a window of its own). Returns once the host is launched;
    // poll() says when it is ready. Commands before then are dropped.
    // windowMode: transient, child or popup (see host/main.cpp).
    bool start(const wchar_t *hostPath, const wchar_t *remixPath, void *window, const wchar_t *windowMode, char *error,
               size_t errorBytes);
    Status poll(char *error, size_t errorBytes);
    void stop();
    bool running() const;

    void config(const char *key, const char *value);
    void texture(const TextureCmd &info, const void *data);
    void material(const MaterialCmd &info);
    void mesh(uint64_t hash, const Surface *surfaces, uint32_t count);
    void destroyTexture(uint64_t hash) { hashCommand(kCmdDestroyTexture, hash); }
    void destroyMaterial(uint64_t hash) { hashCommand(kCmdDestroyMaterial, hash); }
    void destroyMesh(uint64_t hash) { hashCommand(kCmdDestroyMesh, hash); }
    void screenshot(const char *absolutePath);
    void camera(const CameraCmd &info);
    void light(const LightCmd &info);
    void uiTexture(const UITextureCmd &info, const void *bgra);
    void destroyUITexture(uint64_t id) { hashCommand(kCmdDestroyUITexture, id); }
    void hostShader(uint64_t id, const void *bytecode, uint32_t bytes);
    void hostTexture(const HostTextureCmd &info, const void *bgra);
    void hostDraw(const HostDrawCmd &info, const HostAttribute *attributes, const HostSampler *samplers,
                  const float *vertexConstants, const float *pixelConstants, const void *const vertices[4],
                  const uint32_t *indices);
    void ui(const UICmd &info, const UIVertex *vertices, const uint32_t *indices, const UICommand *commands);
    // bones: info.boneCount 3x4 transforms (rows of the column-vector matrix).
    void draw(const DrawCmd &info, const float *bones = nullptr);
    // Ends the frame. Waits while the host is more than one frame behind.
    void present();

    const SharedHeader *header() const { return m_header; }

  private:
    void *reserve(Command command, size_t payloadBytes);
    void commit();
    void hashCommand(Command command, uint64_t hash);
    bool hostAlive() const;
    bool wait(void *event, unsigned milliseconds);

    SharedHeader *m_header = nullptr;
    uint8_t *m_ring = nullptr;
    void *m_mapping = nullptr;
    void *m_dataEvent = nullptr;
    void *m_spaceEvent = nullptr;
    void *m_process = nullptr;
    uint64_t m_write = 0;      // published position
    uint32_t m_pending = 0;    // bytes of the record being written
    uint64_t m_framesSent = 0;
    bool m_dead = false;
    bool m_ready = false;
  };

} // namespace mgrr

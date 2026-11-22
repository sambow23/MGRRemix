#include "bridge_client.h"

#include <windows.h>

#include <cstdio>
#include <initializer_list>
#include <new>
#include <cstring>

namespace mgrr {

  namespace {
    size_t align8(size_t n) { return (n + 7) & ~size_t(7); }
  } // namespace

  bool Client::start(const wchar_t *hostPath, const wchar_t *remixPath, void *window, const wchar_t *windowMode,
                     char *error, size_t errorBytes) {
    auto fail = [&](const char *what) {
      std::snprintf(error, errorBytes, "%s (error %lu)", what, GetLastError());
      stop();
      return false;
    };
    const DWORD pid = GetCurrentProcessId();
    char name[64];
    std::snprintf(name, sizeof name, kMappingName, unsigned(pid));
    m_mapping = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, kHeaderBytes + kRingBytes, name);
    if (!m_mapping)
      return fail("CreateFileMapping");
    auto *base = static_cast<uint8_t *>(MapViewOfFile(m_mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0));
    if (!base)
      return fail("MapViewOfFile");
    m_header = new (base) SharedHeader();
    m_header->magic = kMagic;
    m_header->version = kVersion;
    m_header->ringBytes = kRingBytes;
    m_ring = base + kHeaderBytes;
    std::snprintf(name, sizeof name, kDataEventName, unsigned(pid));
    m_dataEvent = CreateEventA(nullptr, FALSE, FALSE, name);
    std::snprintf(name, sizeof name, kSpaceEventName, unsigned(pid));
    m_spaceEvent = CreateEventA(nullptr, FALSE, FALSE, name);
    if (!m_dataEvent || !m_spaceEvent)
      return fail("CreateEvent");

    wchar_t command[2048];
    _snwprintf(command, 2048, L"\"%ls\" %lu %llu \"%ls\" %ls", hostPath, pid,
               static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(window)), remixPath, windowMode);
    command[2047] = 0;
    STARTUPINFOW startup = {sizeof startup};
    PROCESS_INFORMATION process = {};
    if (!CreateProcessW(hostPath, command, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process))
      return fail("CreateProcess for the host");
    CloseHandle(process.hThread);
    m_process = process.hProcess;

    m_dead = false;
    m_ready = false;
    return true;
  }

  // The host starts in the background: the game's thread must keep running
  // meanwhile, because the host's window is owned by the game's window and
  // creating it sends that window messages.
  Client::Status Client::poll(char *error, size_t errorBytes) {
    if (!m_header)
      return kStopped;
    if (m_ready)
      return m_dead ? kStopped : kReady;
    const uint32_t state = m_header->hostState.load();
    if (state == kHostReady) {
      m_ready = true;
      return kReady;
    }
    if (state == kHostStarting && hostAlive())
      return kStarting;
    std::snprintf(error, errorBytes, "the host failed to start OpenRemix (code 0x%x); see mgrr_host.log",
                  unsigned(m_header->hostError.load()));
    stop();
    return kStopped;
  }

  // Waits on an event without starving this thread's window: messages other
  // threads send (the host moving its window over ours) are still delivered.
  bool Client::wait(void *event, unsigned milliseconds) {
    HANDLE handle = event;
    const DWORD woke = MsgWaitForMultipleObjects(1, &handle, FALSE, milliseconds, QS_SENDMESSAGE);
    if (woke == WAIT_OBJECT_0 + 1) {
      MSG message;
      PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE);
      return true;
    }
    return woke == WAIT_OBJECT_0;
  }

  void Client::stop() {
    if (m_header && m_process && m_ready && hostAlive()) {
      if (reserve(kCmdShutdown, 0))
        commit();
      SetEvent(m_dataEvent);
      WaitForSingleObject(m_process, 5000);
    }
    if (m_header)
      UnmapViewOfFile(m_header);
    for (void *handle : {m_mapping, m_dataEvent, m_spaceEvent, m_process})
      if (handle)
        CloseHandle(handle);
    m_header = nullptr;
    m_ring = nullptr;
    m_mapping = m_dataEvent = m_spaceEvent = m_process = nullptr;
    m_write = 0;
    m_pending = 0;
    m_framesSent = 0;
    m_dead = true;
    m_ready = false;
  }

  bool Client::running() const { return m_header && m_ready && !m_dead; }

  bool Client::hostAlive() const { return WaitForSingleObject(m_process, 0) == WAIT_TIMEOUT; }

  // Space for one record, contiguous. Returns the payload; null once the host is
  // gone, so callers must check before writing.
  void *Client::reserve(Command command, size_t payloadBytes) {
    if (!running())
      return nullptr;
    const size_t bytes = align8(sizeof(RecordHeader) + payloadBytes);
    if (bytes > kRingBytes / 2) {
      // Larger than the ring can hand out in one piece; drop it.
      return nullptr;
    }
    const uint32_t mask = kRingBytes - 1;
    uint32_t offset = uint32_t(m_write) & mask;
    const uint32_t tail = kRingBytes - offset;
    const size_t needed = bytes > tail ? tail + bytes : bytes;
    while (kRingBytes - (m_write - m_header->readPos.load(std::memory_order_acquire)) < needed) {
      SetEvent(m_dataEvent);
      if (!wait(m_spaceEvent, 5) && !hostAlive()) {
        m_dead = true;
        return nullptr;
      }
    }
    if (bytes > tail) {
      auto *pad = reinterpret_cast<RecordHeader *>(m_ring + offset);
      pad->bytes = tail;
      pad->command = kCmdPad;
      pad->reserved = 0;
      m_write += tail;
      m_header->writePos.store(m_write, std::memory_order_release);
      offset = 0;
    }
    auto *record = reinterpret_cast<RecordHeader *>(m_ring + offset);
    record->bytes = uint32_t(bytes);
    record->command = command;
    record->reserved = 0;
    m_pending = uint32_t(bytes);
    return record + 1;
  }

  void Client::commit() {
    m_write += m_pending;
    m_pending = 0;
    m_header->writePos.store(m_write, std::memory_order_release);
  }

  void Client::hashCommand(Command command, uint64_t hash) {
    if (auto *cmd = static_cast<HashCmd *>(reserve(command, sizeof(HashCmd)))) {
      cmd->hash = hash;
      commit();
    }
  }

  void Client::config(const char *key, const char *value) {
    const uint32_t keyBytes = uint32_t(std::strlen(key) + 1), valueBytes = uint32_t(std::strlen(value) + 1);
    if (auto *cmd = static_cast<ConfigCmd *>(reserve(kCmdConfig, sizeof(ConfigCmd) + keyBytes + valueBytes))) {
      cmd->keyBytes = keyBytes;
      cmd->valueBytes = valueBytes;
      char *text = reinterpret_cast<char *>(cmd + 1);
      std::memcpy(text, key, keyBytes);
      std::memcpy(text + keyBytes, value, valueBytes);
      commit();
    }
  }

  void Client::texture(const TextureCmd &info, const void *data) {
    if (auto *cmd = static_cast<TextureCmd *>(reserve(kCmdTexture, sizeof(TextureCmd) + size_t(info.dataBytes)))) {
      *cmd = info;
      std::memcpy(cmd + 1, data, size_t(info.dataBytes));
      commit();
    }
  }

  void Client::material(const MaterialCmd &info) {
    if (auto *cmd = static_cast<MaterialCmd *>(reserve(kCmdMaterial, sizeof(MaterialCmd)))) {
      *cmd = info;
      commit();
    }
  }

  void Client::mesh(uint64_t hash, const Surface *surfaces, uint32_t count) {
    size_t bytes = sizeof(MeshCmd);
    for (uint32_t i = 0; i < count; ++i)
      bytes += sizeof(SurfaceHeader) + size_t(surfaces[i].vertexCount) * sizeof(Vertex) +
               align8(size_t(surfaces[i].indexCount) * sizeof(uint32_t)) +
               size_t(surfaces[i].vertexCount) * surfaces[i].bonesPerVertex * 8;
    auto *cmd = static_cast<MeshCmd *>(reserve(kCmdMesh, bytes));
    if (!cmd)
      return;
    cmd->hash = hash;
    cmd->surfaceCount = count;
    cmd->reserved = 0;
    auto *out = reinterpret_cast<uint8_t *>(cmd + 1);
    for (uint32_t i = 0; i < count; ++i) {
      const Surface &surface = surfaces[i];
      const SurfaceHeader header = {surface.material, surface.vertexCount, surface.indexCount, surface.bonesPerVertex,
                                    0};
      std::memcpy(out, &header, sizeof header);
      out += sizeof header;
      std::memcpy(out, surface.vertices, size_t(surface.vertexCount) * sizeof(Vertex));
      out += size_t(surface.vertexCount) * sizeof(Vertex);
      const size_t indexBytes = size_t(surface.indexCount) * sizeof(uint32_t);
      std::memcpy(out, surface.indices, indexBytes);
      std::memset(out + indexBytes, 0, align8(indexBytes) - indexBytes);
      out += align8(indexBytes);
      const size_t skinBytes = size_t(surface.vertexCount) * surface.bonesPerVertex * 4;
      if (skinBytes) {
        std::memcpy(out, surface.weights, skinBytes);
        std::memcpy(out + skinBytes, surface.bones, skinBytes);
        out += skinBytes * 2;
      }
    }
    commit();
  }

  void Client::screenshot(const char *absolutePath) {
    const size_t bytes = std::strlen(absolutePath) + 1;
    if (void *text = reserve(kCmdScreenshot, bytes)) {
      std::memcpy(text, absolutePath, bytes);
      commit();
    }
  }

  void Client::camera(const CameraCmd &info) {
    if (auto *cmd = static_cast<CameraCmd *>(reserve(kCmdCamera, sizeof(CameraCmd)))) {
      *cmd = info;
      commit();
    }
  }

  void Client::light(const LightCmd &info) {
    if (auto *cmd = static_cast<LightCmd *>(reserve(kCmdLight, sizeof(LightCmd)))) {
      *cmd = info;
      commit();
    }
  }

  void Client::uiTexture(const UITextureCmd &info, const void *bgra) {
    const size_t bytes = size_t(info.width) * info.height * 4;
    if (auto *cmd = static_cast<UITextureCmd *>(reserve(kCmdUITexture, sizeof(UITextureCmd) + bytes))) {
      *cmd = info;
      std::memcpy(cmd + 1, bgra, bytes);
      commit();
    }
  }

  void Client::ui(const UICmd &info, const UIVertex *vertices, const uint32_t *indices, const UICommand *commands) {
    const size_t vertexBytes = size_t(info.vertexCount) * sizeof(UIVertex),
                 indexBytes = size_t(info.indexCount) * sizeof(uint32_t),
                 commandBytes = size_t(info.commandCount) * sizeof(UICommand);
    auto *cmd = static_cast<UICmd *>(reserve(kCmdUI, sizeof(UICmd) + vertexBytes + indexBytes + commandBytes));
    if (!cmd)
      return;
    *cmd = info;
    auto *out = reinterpret_cast<uint8_t *>(cmd + 1);
    std::memcpy(out, vertices, vertexBytes);
    std::memcpy(out + vertexBytes, indices, indexBytes);
    std::memcpy(out + vertexBytes + indexBytes, commands, commandBytes);
    commit();
  }

  void Client::hostShader(uint64_t id, const void *bytecode, uint32_t bytes) {
    if (auto *cmd = static_cast<HostShaderCmd *>(reserve(kCmdHostShader, sizeof(HostShaderCmd) + bytes))) {
      *cmd = {id, bytes, 0};
      std::memcpy(cmd + 1, bytecode, bytes);
      commit();
    }
  }

  void Client::hostTexture(const HostTextureCmd &info, const void *bgra) {
    const size_t bytes = size_t(info.width) * info.height * 4;
    if (auto *cmd = static_cast<HostTextureCmd *>(reserve(kCmdHostTexture, sizeof(HostTextureCmd) + bytes))) {
      *cmd = info;
      std::memcpy(cmd + 1, bgra, bytes);
      commit();
    }
  }

  void Client::hostDraw(const HostDrawCmd &info, const HostAttribute *attributes, const HostSampler *samplers,
                        const float *vertexConstants, const float *pixelConstants, const void *const vertices[4],
                        const uint32_t *indices) {
    const size_t attributeBytes = size_t(info.attributeCount) * sizeof(HostAttribute),
                 samplerBytes = size_t(info.samplerCount) * sizeof(HostSampler),
                 vertexConstantBytes = size_t(info.vertexConstants) * 16,
                 pixelConstantBytes = size_t(info.pixelConstants) * 16, indexBytes = size_t(info.indexCount) * 4;
    size_t vertexBytes = 0;
    for (uint32_t bytes : info.vertexBytes)
      vertexBytes += align8(bytes);
    auto *cmd = static_cast<HostDrawCmd *>(reserve(kCmdHostDraw, sizeof(HostDrawCmd) + attributeBytes + samplerBytes +
                                                                     vertexConstantBytes + pixelConstantBytes +
                                                                     vertexBytes + indexBytes));
    if (!cmd)
      return;
    *cmd = info;
    auto *out = reinterpret_cast<uint8_t *>(cmd + 1);
    auto put = [&](const void *data, size_t bytes, size_t padded) {
      std::memcpy(out, data, bytes);
      std::memset(out + bytes, 0, padded - bytes);
      out += padded;
    };
    put(attributes, attributeBytes, attributeBytes);
    put(samplers, samplerBytes, samplerBytes);
    put(vertexConstants, vertexConstantBytes, vertexConstantBytes);
    put(pixelConstants, pixelConstantBytes, pixelConstantBytes);
    for (int stream = 0; stream < 4; ++stream)
      put(vertices[stream], info.vertexBytes[stream], align8(info.vertexBytes[stream]));
    put(indices, indexBytes, indexBytes);
    commit();
  }

  void Client::draw(const DrawCmd &info, const float *bones) {
    const size_t boneBytes = bones ? size_t(info.boneCount) * 48 : 0;
    if (auto *cmd = static_cast<DrawCmd *>(reserve(kCmdDraw, sizeof(DrawCmd) + boneBytes))) {
      *cmd = info;
      if (!bones)
        cmd->boneCount = 0;
      std::memcpy(cmd + 1, bones, boneBytes);
      commit();
    }
  }

  void Client::present() {
    if (!reserve(kCmdPresent, 0))
      return;
    commit();
    SetEvent(m_dataEvent);
    ++m_framesSent;
    // Let the host fall one frame behind, no further: the game would otherwise
    // fill the ring with frames the renderer cannot keep up with.
    while (m_header->framesPresented.load(std::memory_order_acquire) + 1 < m_framesSent) {
      if (!wait(m_spaceEvent, 2) && !hostAlive()) {
        m_dead = true;
        return;
      }
    }
  }

} // namespace mgrr

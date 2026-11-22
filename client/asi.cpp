// MGRRemix.asi: loaded into METAL GEAR RISING REVENGEANCE.exe by an ASI loader.
// Hooks the engine's present and model-batch draw functions, and sends what the
// game draws to the OpenRemix host, one frame per game frame.
#include "bridge_client.h"
#include "shader_names.h"

#include <windows.h>

#include <d3d9.h>
#include <intrin.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace mgrr;

namespace {

  // Addresses in the Steam executable (image base 0x400000, link time
  // 0x52e76f3a); the module's real base is added at run time.
  constexpr uint32_t kLinkTime = 0x52e76f3a;
  // The renderer's end of frame: a call to an empty function just before it
  // ends the Direct3D scene.
  constexpr uint32_t kPresentCallSite = 0x65264C;
  constexpr uint32_t kPresentCallee = 0xB98B40;
  constexpr uint32_t kDrawBatches = 0x60D720; // draws a range of a model's batches
  constexpr uint32_t kDevice = 0x1B206D4;     // Hw::GraphicDevice
  constexpr uint32_t kOsWindow = 0x19D504C;   // Hw::OSWindow
  constexpr uint32_t kPixelConstants = 0x1B126D0; // the engine's copy of the pixel shader constants
  constexpr uint32_t kPendingShader = 0x1B20590;  // the shader the next draw will use: +0x18 is its pixel shader
  // The engine's record of the render states it has set.
  constexpr uint32_t kCullMode = 0x14DA63C;        // D3DCULL
  constexpr uint32_t kAlphaTestEnable = 0x14DA650;
  constexpr uint32_t kAlphaReference = 0x14DA654;  // a byte
  constexpr uint32_t kAlphaFunction = 0x14DA658;   // D3DCMPFUNC
  constexpr uint32_t kAlphaBlendEnable = 0x14DA65C;
  constexpr uint32_t kDepthWrite = 0x14DA648;
  constexpr uint32_t kSourceBlend = 0x14DA670;      // D3DBLEND
  constexpr uint32_t kDestinationBlend = 0x14DA674;
  constexpr uint32_t kBlendOperation = 0x14DA678;   // D3DBLENDOP
  // The engine's copy of the vertex shader constants, 16 bytes a register: c0
  // g_View, c4 g_Proj, c16 g_WorldMatrix, c40.. the bone palette.
  constexpr uint32_t kVertexConstants = 0x1B134D0;
  constexpr uint32_t kVertexFormat = 0x1B2059C; // the vertex format the next draw will use: +4 is its declaration
  constexpr uint32_t kTextureStages = 0x1B21B68; // per sampler: bound Hw::cTexture*, sampler flags
  constexpr uint32_t kTextureVtables[] = {0x12EBEB4, 0x12EBF04, 0x12EBFBC}; // cTexture, cTextureInstance, cLockableTexture

  // A model's geometry as the engine keeps it once its WMB file is loaded
  // (the object kDrawBatches is a method of).
  struct VertexGroup {           // 0xB0 bytes
    uint8_t buffers[0x98];       // three vertex buffers and the index buffer
    const uint8_t *vertices;     // stream 0, as in the file
    const uint8_t *vertexExtra;  // stream 1
    uint32_t vertexCount;
    const uint16_t *indices;
    uint32_t indexCount;
    uint32_t unknown;
  };
  static_assert(sizeof(VertexGroup) == 0xB0);
  struct Batch {
    uint32_t group;
    uint32_t vertexStart; // added to every index
    uint32_t indexStart;
    uint32_t vertexCount;
    uint32_t indexCount;
  };
  struct Geometry {
    const VertexGroup *groups;
    int32_t groupCount;
    const Batch *batches;
    int32_t batchCount;
    uint8_t stride;      // stream 0
    uint8_t extraStride; // stream 1
    uint8_t pad[6];
    uint32_t strips; // nonzero: triangle strips
  };
  struct BatchRange {
    int32_t first;
    int32_t count;
    void *materials;
    uint16_t material;
    uint8_t flag;
  };

  uint8_t *base = nullptr;
  wchar_t folder[MAX_PATH]; // <asi folder>\MGRRemix
  FILE *logFile = nullptr;
  Client client;
  enum { kIdle, kStarting, kRunning, kFailed } state = kIdle;
  void (__cdecl *originalPresentCallee)() = nullptr;
  CRITICAL_SECTION captureLock; // the draw and frame hooks may be on different threads
  int (__fastcall *originalDrawBatches)(Geometry *, void *, const BatchRange *, int) = nullptr;
  unsigned frameNumber = 0;
  bool skipGameDraws = false; // the game's own model draws are not issued
  unsigned screenshotInterval = 0; // frames between screenshots of the output; 0: none
  // The caller's draw item (its esi) at the last batch draw: model data, model
  // instance, shader table, batch range, material index.
  const uint32_t *drawItem = nullptr;
  DWORD renderThread = 0;

  void log(const char *format, ...) {
    if (!logFile)
      return;
    va_list args;
    va_start(args, format);
    std::vfprintf(logFile, format, args);
    va_end(args);
    std::fputc('\n', logFile);
    std::fflush(logFile);
  }

  template <typename T> T &at(uint32_t rva) { return *reinterpret_cast<T *>(base + rva); }

  void setting(const wchar_t *key, const wchar_t *fallback, wchar_t *out, DWORD count) {
    wchar_t ini[MAX_PATH];
    _snwprintf(ini, MAX_PATH, L"%ls\\MGRRemix.ini", folder);
    GetPrivateProfileStringW(L"MGRRemix", key, fallback, out, count, ini);
  }

  uint64_t mix(uint64_t h, uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    h *= 0xff51afd7ed558ccdull;
    return h ^ (h >> 33);
  }

  // Whether memory can be read. The engine's structures are followed by
  // pointer several times for every draw, so the regions found readable are
  // remembered for the rest of the frame rather than asked of the system again.
  std::vector<std::pair<uintptr_t, uintptr_t>> readableRegions;
  bool readable(const void *data, size_t bytes) {
    uintptr_t begin = reinterpret_cast<uintptr_t>(data);
    const uintptr_t end = begin + bytes;
    if (!data || end < begin)
      return false;
    while (begin < end) {
      bool known = false;
      for (const auto &region : readableRegions)
        if (begin >= region.first && begin < region.second) {
          begin = region.second;
          known = true;
          break;
        }
      if (known)
        continue;
      MEMORY_BASIC_INFORMATION info;
      if (!VirtualQuery(reinterpret_cast<const void *>(begin), &info, sizeof info) || info.State != MEM_COMMIT ||
          (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        return false;
      const uintptr_t first = reinterpret_cast<uintptr_t>(info.BaseAddress);
      if (readableRegions.size() < 256)
        readableRegions.push_back({first, first + info.RegionSize});
      begin = first + info.RegionSize;
    }
    return true;
  }

  float halfToFloat(uint16_t h) {
    const uint32_t sign = (h >> 15) & 1, exponent = (h >> 10) & 31, mantissa = h & 1023;
    float value;
    if (exponent == 0)
      value = std::ldexp(float(mantissa), -24);
    else if (exponent == 31)
      value = 0; // infinities and NaNs have no place in a mesh
    else
      value = std::ldexp(float(mantissa | 1024), int(exponent) - 25);
    return sign ? -value : value;
  }

  // Where a vertex declaration keeps what we read.
  struct Layout {
    struct Element {
      int stream = -1;
      int offset = 0;
      int type = 0;
    };
    Element position, normal, texcoord, boneIndices, boneWeights, colour;
    std::vector<HostAttribute> elements; // the declaration, as declared (streams 0..3)
  };
  std::unordered_map<IDirect3DVertexDeclaration9 *, Layout> layouts;

  // The vertex declaration of the draw about to happen.
  const Layout *currentLayout() {
    // The engine sets the declaration on the device only as it issues the draw,
    // after our hook: what the device has now is the previous draw's. The one for
    // this draw is the engine's pending vertex format (Hw::cVertexFormat).
    const auto *format = at<const uint32_t *>(kVertexFormat);
    if (!format || !readable(format, 8) || !format[1])
      return nullptr;
    auto *declaration = reinterpret_cast<IDirect3DVertexDeclaration9 *>(uintptr_t(format[1]));
    auto found = layouts.find(declaration);
    if (found != layouts.end())
      return &found->second;
    D3DVERTEXELEMENT9 elements[MAXD3DDECLLENGTH + 1];
    UINT count = 0;
    Layout layout;
    if (SUCCEEDED(declaration->GetDeclaration(elements, &count))) {
      char text[640] = "";
      size_t used = 0;
      for (UINT i = 0; i < count && elements[i].Stream != 0xff; ++i) {
        const auto &e = elements[i];
        if (used < sizeof text - 48)
          used += std::snprintf(text + used, sizeof text - used, " [s%u +%u type %u usage %u.%u]", e.Stream, e.Offset,
                                e.Type, e.Usage, e.UsageIndex);
        const Layout::Element element = {e.Stream, e.Offset, e.Type};
        if (e.Stream < 4)
          layout.elements.push_back(
              {uint8_t(e.Usage), uint8_t(e.UsageIndex), uint8_t(e.Type), uint8_t(e.Stream), e.Offset});
        if (e.Usage == D3DDECLUSAGE_POSITION && e.UsageIndex == 0)
          layout.position = element;
        else if (e.Usage == D3DDECLUSAGE_NORMAL && e.UsageIndex == 0)
          layout.normal = element;
        else if (e.Usage == D3DDECLUSAGE_TEXCOORD && e.UsageIndex == 0)
          layout.texcoord = element;
        else if (e.Usage == D3DDECLUSAGE_COLOR && e.UsageIndex == 0)
          layout.colour = element;
        else if (e.Usage == D3DDECLUSAGE_BLENDINDICES && e.UsageIndex == 0)
          layout.boneIndices = element;
        else if (e.Usage == D3DDECLUSAGE_BLENDWEIGHT && e.UsageIndex == 0)
          layout.boneWeights = element;
      }
      log("vertex declaration %p:%s", static_cast<void *>(declaration), text);
    }
    return &layouts.emplace(declaration, layout).first->second;
  }

  void decodeNormal(const uint8_t *in, int type, float out[3]) {
    switch (type) {
    case D3DDECLTYPE_FLOAT3:
    case D3DDECLTYPE_FLOAT4:
      std::memcpy(out, in, 12);
      break;
    case D3DDECLTYPE_FLOAT16_4:
      for (int k = 0; k < 3; ++k) {
        uint16_t h;
        std::memcpy(&h, in + k * 2, 2);
        out[k] = halfToFloat(h);
      }
      break;
    case D3DDECLTYPE_UBYTE4N:
      for (int k = 0; k < 3; ++k)
        out[k] = in[k] / 127.5f - 1;
      break;
    case D3DDECLTYPE_D3DCOLOR: // stored b g r a, read as r g b a
      for (int k = 0; k < 3; ++k)
        out[k] = in[2 - k] / 127.5f - 1;
      break;
    case D3DDECLTYPE_SHORT4N:
      for (int k = 0; k < 3; ++k) {
        int16_t s;
        std::memcpy(&s, in + k * 2, 2);
        out[k] = s / 32767.f;
      }
      break;
    case D3DDECLTYPE_DEC3N: {
      uint32_t packed;
      std::memcpy(&packed, in, 4);
      for (int k = 0; k < 3; ++k) {
        int32_t v = int32_t(packed >> (k * 10)) & 1023;
        if (v & 512)
          v -= 1024;
        out[k] = v / 511.f;
      }
      break;
    }
    default:
      out[0] = out[1] = out[2] = 0; // the runtime derives face normals
    }
  }

  void decodeTexcoord(const uint8_t *in, int type, float out[2]) {
    if (type == D3DDECLTYPE_FLOAT2 || type == D3DDECLTYPE_FLOAT3 || type == D3DDECLTYPE_FLOAT4) {
      std::memcpy(out, in, 8);
    } else if (type == D3DDECLTYPE_FLOAT16_2 || type == D3DDECLTYPE_FLOAT16_4) {
      uint16_t h[2];
      std::memcpy(h, in, 4);
      out[0] = halfToFloat(h[0]);
      out[1] = halfToFloat(h[1]);
    } else {
      out[0] = out[1] = 0;
    }
  }

  // One uploaded batch.
  struct MeshRecord {
    uint64_t hash = 0; // zero: could not be read, never drawn
    bool tried = false;
    unsigned lastFrame = 0;
    float radius = 0; // the farthest vertex from the model's origin
  };
  std::unordered_map<uint64_t, MeshRecord> meshes; // by fingerprint
  std::unordered_set<uint64_t> materials;
  // Instance -> its draw in frameDraws and that draw's material quality: a
  // later pass that shows more of the material replaces an earlier one.
  std::unordered_map<uint64_t, std::pair<size_t, int>> drawnThisFrame;
  // Per object identity: the hash of its world matrix and the frame it was last drawn.
  std::unordered_map<uint64_t, std::pair<uint64_t, unsigned>> placements;
  std::vector<DrawCmd> frameDraws;
  std::vector<size_t> frameDrawBones; // per draw: where its bones start in frameBones
  std::vector<float> frameBones;
  std::vector<uint64_t> frameDrawCameras; // per draw: the camera it was drawn with
  // The view and projection a draw was made with, read from the vertex shader
  // constants g_View (c0) and g_Proj (c4). The frame's camera is the perspective
  // one most draws used; other cameras are shadow and reflection passes.
  struct FrameCamera {
    float registers[32]; // c0..c7: columns of the Direct3D row-vector matrices
    unsigned draws = 0;
    // Lights the draws with this camera were shaded with, in view space.
    bool sun = false;
    float sunDirection[3] = {}, sunColour[3] = {};
    struct Point {
      float position[3], colour[3];
    };
    std::vector<Point> points;
  };
  std::unordered_map<uint64_t, FrameCamera> frameCameras;
  std::map<uint32_t, unsigned> callers; // return address -> calls this frame, for the log
  unsigned skippedBatches = 0;
  unsigned batchHookCalls = 0, batchHookOtherThread = 0; // diagnostics

  // Textures the game has bound, sent once each.
  struct TextureRecord {
    uint64_t hash = 0; // zero: not a texture we can send
    bool alpha = false; // its format has an alpha channel
    bool held = false;  // we hold a reference to it
    unsigned lastFrame = 0;
  };
  std::map<std::pair<IDirect3DBaseTexture9 *, bool>, TextureRecord> textures; // by texture and colour space
  uint64_t textureSerial = 0;
  unsigned texturesSent = 0, texturesRefused = 0;

  // DXT3 (explicit 4-bit alpha) has no block format in the runtime: to BGRA.
  void decodeDxt3(const uint8_t *blocks, int pitch, uint32_t width, uint32_t height, std::vector<uint8_t> &out) {
    out.assign(size_t(width) * height * 4, 255);
    for (uint32_t by = 0; by < (height + 3) / 4; ++by)
      for (uint32_t bx = 0; bx < (width + 3) / 4; ++bx) {
        const uint8_t *block = blocks + size_t(by) * pitch + size_t(bx) * 16;
        uint16_t c0, c1;
        uint32_t bits;
        std::memcpy(&c0, block + 8, 2);
        std::memcpy(&c1, block + 10, 2);
        std::memcpy(&bits, block + 12, 4);
        uint8_t palette[4][3];
        const uint16_t ends[2] = {c0, c1};
        for (int e = 0; e < 2; ++e) {
          palette[e][2] = uint8_t(((ends[e] >> 11) & 31) * 255 / 31);
          palette[e][1] = uint8_t(((ends[e] >> 5) & 63) * 255 / 63);
          palette[e][0] = uint8_t((ends[e] & 31) * 255 / 31);
        }
        for (int k = 0; k < 3; ++k) {
          palette[2][k] = uint8_t((2 * palette[0][k] + palette[1][k]) / 3);
          palette[3][k] = uint8_t((palette[0][k] + 2 * palette[1][k]) / 3);
        }
        for (uint32_t y = 0; y < 4 && by * 4 + y < height; ++y)
          for (uint32_t x = 0; x < 4 && bx * 4 + x < width; ++x) {
            uint8_t *pixel = &out[(size_t(by * 4 + y) * width + bx * 4 + x) * 4];
            const uint8_t *colour = palette[(bits >> ((y * 4 + x) * 2)) & 3];
            pixel[0] = colour[0], pixel[1] = colour[1], pixel[2] = colour[2];
            pixel[3] = uint8_t(((block[y * 2 + x / 2] >> ((x & 1) * 4)) & 15) * 17);
          }
      }
  }

  // An engine texture object (Hw::cTexture and its file-backed subclasses), or null.
  IDirect3DBaseTexture9 *engineTexture(const void *object) {
    if (!object || !readable(object, 8))
      return nullptr;
    uint32_t words[2];
    std::memcpy(words, object, 8);
    const uint32_t vtable = words[0] - uint32_t(reinterpret_cast<uintptr_t>(base));
    for (uint32_t known : kTextureVtables)
      if (vtable == known)
        return reinterpret_cast<IDirect3DBaseTexture9 *>(uintptr_t(words[1]));
    return nullptr;
  }

  // The colour texture of the material being drawn, from the engine's draw
  // item: item[2] is the mesh being drawn, whose +0x35c lists its material's
  // textures; item[3][0] is the material's shader, whose +0x78 is the place of
  // the colour map in that list (-1: none) and +0x600 the list's length. The
  // words after +0x78 place the material's other maps the same way.
  unsigned engineMaterials = 0, fallbackMaterials = 0;
  IDirect3DBaseTexture9 *materialTexture() {
    const uint32_t *item = drawItem;
    if (!item || !readable(item, 0x38))
      return nullptr;
    const auto *mesh = reinterpret_cast<const uint8_t *>(uintptr_t(item[2]));
    const auto *shaders = reinterpret_cast<const uint32_t *>(uintptr_t(item[3]));
    if (!readable(mesh, 0x370) || !readable(shaders, 4))
      return nullptr;
    const auto *shader = reinterpret_cast<const uint8_t *>(uintptr_t(shaders[0]));
    if (!readable(shader, 0x604))
      return nullptr;
    uint32_t count, texturesAddress;
    int32_t index;
    std::memcpy(&count, shader + 0x600, 4);
    std::memcpy(&index, shader + 0x78, 4);
    std::memcpy(&texturesAddress, mesh + 0x35c, 4);
    const auto *list = reinterpret_cast<const uint32_t *>(uintptr_t(texturesAddress));
    if (count > 16 || index < 0 || uint32_t(index) >= count || !readable(list, count * 4))
      return nullptr;
    return engineTexture(reinterpret_cast<const void *>(uintptr_t(list[index])));
  }

  // The material's colour texture as a texture hash the host knows (zero: none).
  uint64_t sendTexture(IDirect3DBaseTexture9 *bound, bool srgb, bool &alpha);
  uint64_t boundTexture(bool &alpha) {
    alpha = false;
    IDirect3DBaseTexture9 *bound = materialTexture();
    if (bound)
      ++engineMaterials;
    else
      ++fallbackMaterials; // no colour map: the material is drawn plain
    return bound ? sendTexture(bound, true, alpha) : 0;
  }

  // A texture as a hash the host knows (zero: not one we can send), sent the
  // first time it is asked for. srgb: colour data; otherwise linear (normals).
  uint64_t sendTexture(IDirect3DBaseTexture9 *bound, bool srgb, bool &alpha) {
    alpha = false;
    TextureRecord &record = textures[{bound, srgb}];
    // A texture we could not send is looked at again now and then: the object
    // at that address may by then be another texture.
    if (record.lastFrame && (record.hash || record.lastFrame + 300 > frameNumber + 1)) {
      record.lastFrame = frameNumber + 1;
      alpha = record.alpha;
      return record.hash;
    }
    record.lastFrame = frameNumber + 1;
    if (bound->GetType() != D3DRTYPE_TEXTURE)
      return 0;
    auto *texture = static_cast<IDirect3DTexture9 *>(bound);
    D3DSURFACE_DESC desc;
    if (FAILED(texture->GetLevelDesc(0, &desc)) || (desc.Usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)))
      return 0;
    uint32_t format = 0, blockBytes = 0;
    switch (uint32_t(desc.Format)) {
    case D3DFMT_DXT1:
      format = srgb ? 134 : 131, blockBytes = 8; // BC1, with its one-bit alpha for colour
      break;
    case D3DFMT_DXT5:
      format = srgb ? 136 : 135, blockBytes = 16; // BC3
      break;
    case D3DFMT_DXT3:
    case D3DFMT_A8R8G8B8:
    case D3DFMT_X8R8G8B8:
      format = srgb ? 50 : 44; // B8G8R8A8
      break;
    default:
      if (texturesRefused++ < 20)
        log("texture format %08x (%ux%u) is not handled", unsigned(desc.Format), desc.Width, desc.Height);
      return 0;
    }
    // Uncompressed data is sent as its top level only.
    const DWORD levels = blockBytes ? texture->GetLevelCount() : 1;
    std::vector<uint8_t> data, decoded;
    uint32_t sent = 0;
    for (DWORD level = 0; level < levels; ++level) {
      const uint32_t width = std::max(1u, desc.Width >> level), height = std::max(1u, desc.Height >> level);
      D3DLOCKED_RECT locked;
      if (FAILED(texture->LockRect(level, &locked, nullptr, D3DLOCK_READONLY)))
        break;
      if (blockBytes) {
        const size_t rowBytes = size_t((width + 3) / 4) * blockBytes, rows = (height + 3) / 4;
        for (size_t row = 0; row < rows; ++row) {
          const auto *in = static_cast<const uint8_t *>(locked.pBits) + row * locked.Pitch;
          data.insert(data.end(), in, in + rowBytes);
        }
      } else if (desc.Format == D3DFMT_DXT3) {
        decodeDxt3(static_cast<const uint8_t *>(locked.pBits), locked.Pitch, width, height, data);
      } else {
        for (uint32_t row = 0; row < height; ++row) {
          const auto *in = static_cast<const uint8_t *>(locked.pBits) + size_t(row) * locked.Pitch;
          data.insert(data.end(), in, in + size_t(width) * 4);
        }
        if (desc.Format == D3DFMT_X8R8G8B8)
          for (size_t i = 3; i < data.size(); i += 4)
            data[i] = 255;
      }
      texture->UnlockRect(level);
      ++sent;
    }
    if (!sent || data.size() > 28u << 20) {
      if (texturesRefused++ < 20)
        log("texture %ux%u format %08x could not be read (%u levels, %u bytes)", desc.Width, desc.Height,
            unsigned(desc.Format), sent, unsigned(data.size()));
      return 0;
    }
    TextureCmd cmd = {};
    cmd.hash = mix(mix(0x746578, ++textureSerial), reinterpret_cast<uintptr_t>(bound)) | 1;
    cmd.width = desc.Width;
    cmd.height = desc.Height;
    cmd.mipLevels = sent;
    cmd.format = format;
    cmd.dataBytes = data.size();
    client.texture(cmd, data.data());
    ++texturesSent;
    record.hash = cmd.hash;
    record.alpha = alpha = desc.Format != D3DFMT_X8R8G8B8;
    // Keep the texture alive while it is in this table: once the game frees
    // it, Direct3D may hand its address to a new texture, which would then be
    // taken for this one (a wall wearing another surface's texture).
    bound->AddRef();
    record.held = true;
    return record.hash;
  }

  // Sky domes: geometry the engine draws around the camera as the backdrop. A
  // batch far larger than anything in a level, with the camera inside it, is
  // one; its geometry is remembered so that its material is made as a sky's.
  constexpr float kSkyRadius = 1500;
  std::unordered_set<const void *> skyGeometry;
  float skyEmission = 1, skyAlbedo = 1;
  unsigned skyDraws = 0;
  float largestBatch = 0, largestAroundCamera = 0; // radii, since the last report

  // What a pixel shader's constant table says about it: which sampler is the
  // normal map and which registers hold the lights. -1: it has none.
  struct ShaderInfo {
    int normalSampler = -1;
    int specular = -1;      // specularParam: z is the Blinn-Phong power
    int sunDirection = -1;  // lightpos: towards the sun, in view space
    int sunColour = -1;     // light_Color
    int pointColour = -1;   // point_light1
    int pointPosition = -1; // point_lightpos1, in view space
    // g_otherParam, where the shader discards pixels: it cuts away what has
    // less alpha than that constant's y (clip(colour.a - g_otherParam.y)).
    int clipParam = -1;
    // Otherwise, a threshold written into the shader (clip(colour.a - 0.8)), of 255; zero: none.
    uint32_t clipFixed = 0;
    bool kills = false;
    const char *name = "?";
  };
  std::unordered_map<const void *, ShaderInfo> shaders;

  // The pixel shader the next draw will use.
  const ShaderInfo *currentShader() {
    const auto *pending = at<const uint32_t *>(kPendingShader);
    if (!pending || !readable(pending, 0x1c) || !pending[6])
      return nullptr;
    auto *shader = reinterpret_cast<IDirect3DPixelShader9 *>(uintptr_t(pending[6]));
    const auto found = shaders.find(shader);
    if (found != shaders.end())
      return &found->second;
    ShaderInfo info;
    UINT bytes = 0;
    std::vector<uint32_t> code;
    if (SUCCEEDED(shader->GetFunction(nullptr, &bytes)) && bytes >= 8 && bytes < (1u << 20)) {
      code.resize((bytes + 3) / 4);
      if (FAILED(shader->GetFunction(code.data(), &bytes)))
        code.clear();
    }
    // The constant table is a comment at the start of the bytecode.
    for (size_t i = 1; i + 1 < code.size() && (code[i] & 0xffff) == 0xfffe;) {
      const size_t words = code[i] >> 16;
      if (i + 1 + words > code.size())
        break;
      if (words >= 8 && code[i + 1] == 0x42415443) { // "CTAB"
        const auto *table = reinterpret_cast<const uint8_t *>(&code[i + 2]);
        const size_t size = (words - 1) * 4;
        uint32_t count, offset;
        std::memcpy(&count, table + 12, 4);
        std::memcpy(&offset, table + 16, 4);
        for (uint32_t c = 0; c < count && offset + (c + 1) * 20 <= size; ++c) {
          const uint8_t *entry = table + offset + c * 20;
          uint32_t name;
          uint16_t set, index;
          std::memcpy(&name, entry, 4);
          std::memcpy(&set, entry + 4, 2);
          std::memcpy(&index, entry + 6, 2);
          if (name >= size)
            continue;
          const char *text = reinterpret_cast<const char *>(table + name);
          const size_t room = size - name;
          auto is = [&](const char *wanted) {
            return std::strlen(wanted) < room && !std::strcmp(text, wanted);
          };
          if (set == 3 && is("normalmap_sampler")) // D3DXRS_SAMPLER
            info.normalSampler = index;
          else if (set == 2 && is("specularParam")) // D3DXRS_FLOAT4
            info.specular = index;
          else if (set == 2 && is("lightpos"))
            info.sunDirection = index;
          else if (set == 2 && is("light_Color"))
            info.sunColour = index;
          else if (set == 2 && is("point_light1"))
            info.pointColour = index;
          else if (set == 2 && is("point_lightpos1"))
            info.pointPosition = index;
          else if (set == 2 && is("g_otherParam"))
            info.clipParam = index;
        }
        break;
      }
      i += 1 + words;
    }
    // Only a shader with a texkill instruction cuts anything away.
    bool kills = false;
    float lowest = 0; // the stronger of the alpha thresholds the shader defines
    for (size_t i = 1; i < code.size();) {
      const uint32_t token = code[i], opcode = token & 0xffff;
      if (opcode == 0xffff)
        break; // end
      kills |= opcode == 0x41;
      if (opcode == 0x51 && i + 5 < code.size()) // def: a register and four floats
        for (int k = 0; k < 4; ++k) {
          float value;
          std::memcpy(&value, &code[i + 2 + k], 4);
          // (the two the game's model shaders use: clip(alpha - 0.8), clip(alpha - 0.01))
          if (std::fabs(value + .8f) < 1e-4f || std::fabs(value + .01f) < 1e-5f)
            lowest = std::min(lowest, value);
        }
      i += 1 + (opcode == 0xfffe ? token >> 16 & 0x7fff : token >> 24 & 0xf);
    }
    info.kills = kills;
    if (!kills)
      info.clipParam = -1;
    else if (info.clipParam < 0 && lowest < 0)
      info.clipFixed = std::max(1u, uint32_t(std::lround(-lowest * 255)));
    if (!code.empty()) {
      uint64_t hash = bytes;
      for (uint32_t word : code)
        hash = mix(hash, word);
      hash |= 1;
      const auto *named = std::lower_bound(std::begin(kShaderNames), std::end(kShaderNames), hash,
                                           [](const ShaderName &entry, uint64_t id) { return entry.id < id; });
      if (named != std::end(kShaderNames) && named->id == hash)
        info.name = named->name;
    }
    return &shaders.emplace(shader, info).first->second;
  }

  // The material for the draw about to happen: its colour texture, the normal
  // map on the sampler its shader names, and the alpha test the engine has set
  // for this pass. `quality` ranks this pass's view of the material: passes
  // differ (a depth pass tests alpha but has no maps), and the best one seen in
  // a frame is kept.
  uint64_t currentMaterial(const ShaderInfo *shader, int &quality, bool &doubleSided, bool sky, uint32_t &blend,
                           bool allowBlend) {
    // Blended over the scene (decals, glass, the effect system's models), as
    // the engine has the blend set; "one, zero" is no blending at all.
    // Only where the draw leaves the depth buffer alone: the engine also has
    // blending on for solid things that write depth (foliage, which is cut out
    // by its alpha test; the sword's blade), whose alpha is not an opacity.
    // Such a draw is often a second pass over a cut-out one (hair, leaves):
    // the soft fringe the cut-out pass left, with an alpha test of its own.
    blend = 0;
    // What the pixel shader itself cuts away (see ShaderInfo::clipParam).
    uint32_t clipReference = 0;
    if (shader && shader->clipParam >= 0 && shader->clipParam < 224) {
      const float threshold = at<float[224 * 4]>(kPixelConstants)[shader->clipParam * 4 + 1];
      if (std::isfinite(threshold) && threshold > 0 && threshold <= 1)
        clipReference = std::max(1u, uint32_t(std::lround(threshold * 255)));
    } else if (shader) {
      clipReference = shader->clipFixed;
    }
    {
      // Diagnostics: each pixel shader a model with an alpha-carrying colour map is drawn with, once per state.
      static std::unordered_set<uint64_t> seen;
      IDirect3DBaseTexture9 *map = materialTexture();
      D3DSURFACE_DESC desc = {};
      if (map && map->GetType() == D3DRTYPE_TEXTURE)
        static_cast<IDirect3DTexture9 *>(map)->GetLevelDesc(0, &desc);
      const uint32_t state[4] = {at<uint32_t>(kAlphaBlendEnable), at<uint32_t>(kDepthWrite), at<uint32_t>(kAlphaTestEnable),
                                 clipReference};
      uint64_t key = reinterpret_cast<uintptr_t>(shader);
      for (uint32_t value : state)
        key = mix(key, value);
      if (shader && (desc.Format == D3DFMT_DXT5 || desc.Format == D3DFMT_DXT3 || desc.Format == D3DFMT_A8R8G8B8) &&
          seen.size() < 120 && seen.insert(key).second)
        log("alpha model draw: ps %s (%s), blend %u (%u %u), depth write %u, alpha test %u func %u ref %u, shader cut %u (%s), map %ux%u",
            shader->name, allowBlend ? "rigid" : "skinned", state[0], unsigned(at<uint32_t>(kSourceBlend)),
            unsigned(at<uint32_t>(kDestinationBlend)), state[1], state[2], unsigned(at<uint32_t>(kAlphaFunction)),
            unsigned(at<uint8_t>(kAlphaReference)), clipReference,
            !shader->kills ? "no discard" : shader->clipParam >= 0 ? "g_otherParam" : "fixed", desc.Width, desc.Height);
    }
    if (at<uint32_t>(kAlphaBlendEnable)) {
      // Diagnostics: each distinct blended state a model is drawn with, once.
      static std::unordered_set<uint64_t> seen;
      IDirect3DBaseTexture9 *map = materialTexture();
      D3DSURFACE_DESC desc = {};
      if (map && map->GetType() == D3DRTYPE_TEXTURE)
        static_cast<IDirect3DTexture9 *>(map)->GetLevelDesc(0, &desc);
      const uint32_t state[8] = {at<uint32_t>(kSourceBlend), at<uint32_t>(kDestinationBlend), at<uint32_t>(kBlendOperation),
                                 at<uint32_t>(kDepthWrite), at<uint32_t>(kAlphaTestEnable), at<uint32_t>(kAlphaFunction),
                                 at<uint8_t>(kAlphaReference), uint32_t(desc.Format)};
      uint64_t key = allowBlend;
      for (uint32_t value : state)
        key = mix(key, value);
      if (seen.size() < 60 && seen.insert(key).second)
        log("blended model draw (%s): blend %u %u op %u, depth write %u, alpha test %u func %u ref %u, colour map %ux%u format %08x",
            allowBlend ? "rigid" : "skinned", state[0], state[1], state[2], state[3], state[4], state[5], state[6],
            desc.Width, desc.Height, state[7]);
    }
    if (clipReference) {
      static std::unordered_set<uint32_t> thresholds;
      if (thresholds.size() < 20 && thresholds.insert(clipReference << 1 | (at<uint32_t>(kAlphaBlendEnable) != 0)).second)
        log("a model's shader cuts away alpha below %u of 255 (blending %s, depth write %u)", clipReference,
            at<uint32_t>(kAlphaBlendEnable) ? "on" : "off", unsigned(at<uint32_t>(kDepthWrite)));
    }
    (void)allowBlend; // (only says which kind of mesh, for the log)
    if (!sky && at<uint32_t>(kAlphaBlendEnable) && !at<uint32_t>(kDepthWrite)) {
      const uint32_t source = at<uint32_t>(kSourceBlend), destination = at<uint32_t>(kDestinationBlend),
                     operation = at<uint32_t>(kBlendOperation);
      if (source >= 1 && source <= 11 && destination >= 1 && destination <= 11 &&
          !(source == D3DBLEND_ONE && destination == D3DBLEND_ZERO))
        blend = kBlendEnabled | source << 8 | destination << 12 | (operation >= 1 && operation <= 5 ? operation : 1) << 16;
      const uint32_t test = at<uint32_t>(kAlphaFunction);
      if (blend && at<uint32_t>(kAlphaTestEnable) && test >= D3DCMP_NEVER && test < D3DCMP_ALWAYS)
        blend |= test << 20 | uint32_t(at<uint8_t>(kAlphaReference)) << 24;
      else if (blend && clipReference)
        blend |= uint32_t(D3DCMP_GREATEREQUAL) << 20 | clipReference << 24;
    }
    bool alpha = false, unused = false;
    const uint64_t albedo = boundTexture(alpha);
    uint64_t normal = 0;
    if (shader && shader->normalSampler >= 0 && shader->normalSampler < 16)
      if (IDirect3DBaseTexture9 *map = engineTexture(at<void *[32]>(kTextureStages)[shader->normalSampler * 2]))
        normal = sendTexture(map, false, unused);
    // Roughness from the Blinn-Phong power, in sixteenths so that materials
    // differing only by a hair share one.
    uint32_t roughness = 11; // of 16, where the shader has no specular term
    if (shader && shader->specular >= 0 && shader->specular < 224) {
      const float power = at<float[224 * 4]>(kPixelConstants)[shader->specular * 4 + 2];
      if (std::isfinite(power) && power > 0)
        roughness = uint32_t(std::lround(16 * std::sqrt(2 / (power + 2))));
      roughness = std::min(16u, std::max(1u, roughness));
    }
    uint32_t function = D3DCMP_ALWAYS, reference = 0;
    if (blend) {
      // (its alpha test goes with the draw)
    } else if (alpha && at<uint32_t>(kAlphaTestEnable)) {
      function = at<uint32_t>(kAlphaFunction);
      reference = at<uint8_t>(kAlphaReference);
      if (function < D3DCMP_NEVER || function > D3DCMP_ALWAYS)
        function = D3DCMP_ALWAYS;
    } else if (alpha && clipReference) {
      function = D3DCMP_GREATEREQUAL;
      reference = clipReference;
    } else if (alpha && !blend && at<uint32_t>(kAlphaBlendEnable)) {
      // Blended, but written to the depth buffer: cut away what is nearly transparent.
      function = D3DCMP_GREATEREQUAL;
      reference = 24;
    }
    quality = (albedo ? 8 : 0) + (normal ? 4 : 0) + (shader && shader->specular >= 0 ? 2 : 0) +
              (function != D3DCMP_ALWAYS ? 1 : 0);
    doubleSided = at<uint32_t>(kCullMode) == D3DCULL_NONE;
    uint64_t hash = 0x6d6174;
    for (uint64_t part : {albedo, normal, uint64_t(roughness), uint64_t(function), uint64_t(reference), uint64_t(sky),
                          uint64_t(blend)})
      hash = mix(hash, part);
    hash |= 1;
    if (materials.insert(hash).second) {
      MaterialCmd material = {};
      material.hash = hash;
      material.albedoTexture = albedo;
      material.normalTexture = normal;
      material.albedo[0] = material.albedo[1] = material.albedo[2] = albedo ? 1.f : .5f;
      material.opacity = 1;
      material.roughness = roughness / 16.f;
      material.alphaTestType = function - 1;
      material.alphaReference = reference;
      material.blended = blend != 0;
      if (sky) {
        // The sky dome shows its texture as it is: nothing lights it.
        material.emissiveTexture = albedo;
        material.emissive[0] = material.emissive[1] = material.emissive[2] = 1;
        material.emissiveIntensity = skyEmission;
        // (Its colour map stays as well: the raster view shows only that.)
        material.albedo[0] = material.albedo[1] = material.albedo[2] = skyAlbedo;
        material.normalTexture = 0;
        material.roughness = 1;
      }
      client.material(material);
    }
    return hash;
  }

  // The bone palette of a skinned material: the model's materials object
  // (model data +0xac) has an array of 0xa8-byte materials at +0x84; a
  // material's first two words are its palettes (this frame's and the last's,
  // +0x8e says which is which) and the byte at +0xc is the number of bones. A
  // palette is 3x4 matrices taking the mesh's vertices to the world.
  const float *bonePalette(const BatchRange &range, uint32_t &count) {
    count = 0;
    const auto *set = static_cast<const uint8_t *>(range.materials);
    if (!set || !readable(set, 0x98))
      return nullptr;
    uint32_t materialsAddress;
    uint16_t materialCount;
    std::memcpy(&materialsAddress, set + 0x84, 4);
    std::memcpy(&materialCount, set + 0x88, 2);
    if (range.material >= materialCount)
      return nullptr;
    const auto *material = reinterpret_cast<const uint8_t *>(uintptr_t(materialsAddress)) + range.material * 0xa8;
    if (!readable(material, 0xa8))
      return nullptr;
    uint32_t palettes[2];
    std::memcpy(palettes, material, 8);
    const uint32_t bones = material[0xc];
    const auto *palette = reinterpret_cast<const float *>(uintptr_t(palettes[set[0x8e] & 1]));
    if (!bones || !palette || !readable(palette, bones * 48))
      return nullptr;
    count = bones;
    return palette;
  }

  // Reads a batch's vertices out of the model's file data and sends it as a mesh.
  uint64_t uploadBatch(const Geometry &geometry, int32_t index, const Layout &layout, uint64_t material,
                       uint64_t fingerprint, uint32_t boneCount, float &radius) {
    radius = 0;
    const Batch &batch = geometry.batches[index];
    const bool halfPosition = layout.position.type == D3DDECLTYPE_FLOAT16_4;
    if (batch.group >= uint32_t(geometry.groupCount) || layout.position.stream != 0 ||
        (layout.position.type != D3DDECLTYPE_FLOAT3 && !halfPosition) || !batch.vertexCount || batch.indexCount < 3)
      return 0;
    const VertexGroup &group = geometry.groups[batch.group];
    const uint32_t stride = geometry.stride, extraStride = geometry.extraStride;
    if (!stride || !group.vertices || !group.indices || batch.vertexStart + batch.vertexCount > group.vertexCount ||
        batch.indexStart + batch.indexCount > group.indexCount || layout.position.offset + (halfPosition ? 8u : 12u) > stride ||
        !readable(group.vertices + size_t(batch.vertexStart) * stride, size_t(batch.vertexCount) * stride) ||
        !readable(group.indices + batch.indexStart, size_t(batch.indexCount) * 2))
      return 0;
    const bool extra = extraStride && group.vertexExtra &&
                       readable(group.vertexExtra + size_t(batch.vertexStart) * extraStride,
                                size_t(batch.vertexCount) * extraStride);
    auto source = [&](const Layout::Element &element, uint32_t vertex, uint32_t bytes) -> const uint8_t * {
      if (element.stream == 0 && element.offset + bytes <= stride)
        return group.vertices + size_t(vertex) * stride + element.offset;
      if (element.stream == 1 && extra && element.offset + bytes <= extraStride)
        return group.vertexExtra + size_t(vertex) * extraStride + element.offset;
      return nullptr;
    };

    // A skinned mesh: four bone indices and byte weights per vertex.
    const bool skinned = boneCount && layout.boneIndices.stream == 0 && layout.boneWeights.stream == 0 &&
                         layout.boneIndices.offset + 4u <= stride && layout.boneWeights.offset + 4u <= stride;
    std::vector<float> weights(skinned ? size_t(batch.vertexCount) * 4 : 0);
    std::vector<uint32_t> bones(weights.size());
    uint32_t highestBone = 0;
    std::vector<Vertex> vertices(batch.vertexCount);
    for (uint32_t i = 0; i < batch.vertexCount; ++i) {
      Vertex &v = vertices[i];
      v = {};
      const uint32_t vertex = batch.vertexStart + i;
      if (skinned) {
        const uint8_t *record = group.vertices + size_t(vertex) * stride;
        float total = 0;
        for (int k = 0; k < 4; ++k) {
          bones[i * 4 + k] = record[layout.boneIndices.offset + k];
          weights[i * 4 + k] = record[layout.boneWeights.offset + k] / 255.f;
          total += weights[i * 4 + k];
          if (weights[i * 4 + k] > 0)
            highestBone = std::max(highestBone, bones[i * 4 + k]);
        }
        for (int k = 0; k < 4; ++k) {
          weights[i * 4 + k] = total > 1e-4f ? weights[i * 4 + k] / total : (k == 0 ? 1.f : 0.f);
          if (weights[i * 4 + k] <= 0)
            bones[i * 4 + k] = 0;
        }
      }
      const uint8_t *position = group.vertices + size_t(vertex) * stride + layout.position.offset;
      if (halfPosition) {
        uint16_t h[3];
        std::memcpy(h, position, 6);
        for (int k = 0; k < 3; ++k)
          v.position[k] = halfToFloat(h[k]);
      } else {
        std::memcpy(v.position, position, 12);
      }
      if (!std::isfinite(v.position[0]) || !std::isfinite(v.position[1]) || !std::isfinite(v.position[2]))
        return 0;
      radius = std::max(radius, std::sqrt(v.position[0] * v.position[0] + v.position[1] * v.position[1] +
                                          v.position[2] * v.position[2]));
      if (layout.normal.stream == 2 && stride >= 0x14) {
        // The engine expands this stream from the file's packed normal at
        // +0x10 of the vertex: 11, 11 and 10 signed bits.
        uint32_t packed;
        std::memcpy(&packed, group.vertices + size_t(vertex) * stride + 0x10, 4);
        int32_t x = int32_t(packed & 0x7ff), y = int32_t((packed >> 11) & 0x7ff), z = int32_t(packed >> 22);
        if (x & 0x400)
          x -= 0x800;
        if (y & 0x400)
          y -= 0x800;
        if (z & 0x200)
          z -= 0x400;
        v.normal[0] = x / 1023.f, v.normal[1] = y / 1023.f, v.normal[2] = z / 511.f;
        const float length =
            std::sqrt(v.normal[0] * v.normal[0] + v.normal[1] * v.normal[1] + v.normal[2] * v.normal[2]);
        for (float &n : v.normal)
          n = length > 1e-4f ? n / length : 0;
      } else if (const uint8_t *in = source(layout.normal, vertex, 4)) {
        decodeNormal(in, layout.normal.type, v.normal);
        const float length =
            std::sqrt(v.normal[0] * v.normal[0] + v.normal[1] * v.normal[1] + v.normal[2] * v.normal[2]);
        for (float &n : v.normal)
          n = length > 1e-4f ? n / length : 0;
      }
      if (const uint8_t *in = source(layout.texcoord, vertex, 4))
        decodeTexcoord(in, layout.texcoord.type, v.texcoord);
      if (!std::isfinite(v.texcoord[0]) || !std::isfinite(v.texcoord[1]))
        v.texcoord[0] = v.texcoord[1] = 0;
      for (float &n : v.normal)
        if (!std::isfinite(n))
          v.normal[0] = v.normal[1] = v.normal[2] = 0;
      v.color = 0xffffffff;
    }
    const uint16_t *in = group.indices + batch.indexStart;
    std::vector<uint32_t> indices;
    if (geometry.strips) {
      for (uint32_t i = 0; i + 2 < batch.indexCount; ++i) {
        const uint32_t a = in[i], b = in[i + 1], c = in[i + 2];
        if (a == b || b == c || a == c)
          continue;
        if (i & 1)
          indices.insert(indices.end(), {b, a, c});
        else
          indices.insert(indices.end(), {a, b, c});
      }
    } else {
      indices.assign(in, in + batch.indexCount - batch.indexCount % 3);
    }
    if (indices.empty())
      return 0;
    for (uint32_t i : indices)
      if (i >= batch.vertexCount)
        return 0;
    const uint64_t hash = mix(fingerprint, 0x6d657368) | 1;
    Surface surface = {material, vertices.data(), uint32_t(vertices.size()), indices.data(),
                       uint32_t(indices.size())};
    if (skinned) {
      static unsigned logged = 0;
      if (logged++ < 12)
        log("skinned batch: %u vertices, %u bones in the palette, highest bone index used %u", batch.vertexCount,
            boneCount, highestBone);
      // Indices past the palette would be register offsets (three a bone).
      if (highestBone >= boneCount && highestBone / 3 < boneCount)
        for (uint32_t &bone : bones)
          bone /= 3;
      for (uint32_t &bone : bones)
        bone = std::min(bone, boneCount - 1);
      surface.bonesPerVertex = 4;
      surface.weights = weights.data();
      surface.bones = bones.data();
    }
    client.mesh(hash, &surface, 1);
    return hash;
  }

  // Diagnostics: what the engine's structures hold at a draw, for the first
  // draws of each material and pass.
  std::unordered_set<uint64_t> dumped;
  void hexLine(const char *label, const void *data, size_t bytes) {
    if (!data || !readable(data, bytes)) {
      log("    %s %p unreadable", label, data);
      return;
    }
    char text[1024];
    size_t used = 0;
    const auto *words = static_cast<const uint32_t *>(data);
    for (size_t i = 0; i < bytes / 4 && used < sizeof text - 12; ++i)
      used += std::snprintf(text + used, sizeof text - used, "%08x ", unsigned(words[i]));
    log("    %s %p: %s", label, data, text);
  }
  void describeTexture(const char *label, unsigned slot, const void *object) {
    IDirect3DBaseTexture9 *bound = engineTexture(object);
    if (!bound)
      return;
    D3DSURFACE_DESC desc = {};
    if (bound->GetType() == D3DRTYPE_TEXTURE)
      static_cast<IDirect3DTexture9 *>(bound)->GetLevelDesc(0, &desc);
    uint32_t words[12] = {};
    if (readable(object, sizeof words))
      std::memcpy(words, object, sizeof words);
    char sources[160] = "";
    size_t used = 0;
    for (int i = 2; i < 12; ++i) // any field pointing at the file's DDS data?
      if (words[i] > 0x10000 && readable(reinterpret_cast<const void *>(uintptr_t(words[i])), 4)) {
        uint32_t magic;
        std::memcpy(&magic, reinterpret_cast<const void *>(uintptr_t(words[i])), 4);
        used += std::snprintf(sources + used, sizeof sources - used, " +%x->%08x", i * 4, unsigned(magic));
      }
    log("    %s %u: texture %p type %d format %08x %ux%u usage %lx pool %d fields%s", label, slot, object,
        int(bound->GetType()), unsigned(desc.Format), desc.Width, desc.Height, desc.Usage, int(desc.Pool), sources);
  }
  void dumpDraw(uint32_t caller) {
    const uint32_t *item = drawItem;
    if (!item || !readable(item, 0x38))
      return;
    const uint64_t key = mix(item[2], item[3]);
    const size_t budget = frameNumber < 2500 ? 30 : 110;
    if (dumped.size() >= budget || !dumped.insert(key).second)
      return;
    const auto *mesh = reinterpret_cast<const uint8_t *>(uintptr_t(item[2]));
    const auto *shaders = reinterpret_cast<const uint32_t *>(uintptr_t(item[3]));
    if (!readable(mesh, 0x370) || !readable(shaders, 4))
      return;
    const auto *shader = reinterpret_cast<const uint8_t *>(uintptr_t(shaders[0]));
    if (!readable(shader, 0x604))
      return;
    uint32_t count, texturesAddress;
    std::memcpy(&count, shader + 0x600, 4);
    std::memcpy(&texturesAddress, mesh + 0x35c, 4);
    log("  draw from %08x frame %u: material %u, %u textures at %08x", caller, frameNumber, item[8] & 0xffff, count,
        texturesAddress);
    hexLine("sampler slots +78", shader + 0x78, 0x30);
    const auto *list = reinterpret_cast<const uint32_t *>(uintptr_t(texturesAddress));
    if (count <= 16 && readable(list, count * 4))
      for (unsigned i = 0; i < count; ++i)
        describeTexture("material texture", i, reinterpret_cast<const void *>(uintptr_t(list[i])));
    hexLine("mesh +10", mesh + 0x10, 0x40);
    IDirect3DDevice9 *device = at<IDirect3DDevice9 *>(kDevice);
    float world[16];
    if (device && SUCCEEDED(device->GetVertexShaderConstantF(16, world, 4)))
      log("    world c16 %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f", world[0], world[1], world[2],
          world[3], world[4], world[5], world[6], world[7], world[8], world[9], world[10], world[11]);
  }

  // The lights a draw's pixel shader was given: the sun, and the one point
  // light the engine picked for this object.
  void collectLights(const ShaderInfo *shader, FrameCamera &camera) {
    if (!shader)
      return;
    const float *constants = at<float[224 * 4]>(kPixelConstants);
    auto valid = [&](int index) { return index >= 0 && index < 224; };
    if (!camera.sun && valid(shader->sunDirection) && valid(shader->sunColour)) {
      const float *d = constants + shader->sunDirection * 4, *c = constants + shader->sunColour * 4;
      const float length = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
      if (std::isfinite(length) && length > .5f && length < 2 && std::isfinite(c[0] + c[1] + c[2]) &&
          c[0] + c[1] + c[2] > 0) {
        camera.sun = true;
        for (int k = 0; k < 3; ++k) {
          camera.sunDirection[k] = d[k] / length;
          camera.sunColour[k] = std::max(0.f, c[k]);
        }
      }
    }
    if (valid(shader->pointPosition) && valid(shader->pointColour) && camera.points.size() < 64) {
      const float *p = constants + shader->pointPosition * 4, *c = constants + shader->pointColour * 4;
      if (!std::isfinite(p[0] + p[1] + p[2] + c[0] + c[1] + c[2]) || c[0] + c[1] + c[2] <= 1e-3f)
        return;
      for (const auto &known : camera.points)
        if (std::fabs(known.position[0] - p[0]) + std::fabs(known.position[1] - p[1]) +
                std::fabs(known.position[2] - p[2]) < .05f)
          return;
      camera.points.push_back({{p[0], p[1], p[2]}, {c[0], c[1], c[2]}});
    }
  }

  // Sends the frame's lights: view space to world with the camera's view
  // matrix (register k is row k of the column-vector matrix [R | t]).
  float sunScale = 4, pointScale = 20, skyRadiance[3] = {.35f, .45f, .6f};
  unsigned lightsSent = 0;
  void sendLights(const FrameCamera &camera) {
    const float *r = camera.registers;
    auto direction = [&](const float *v, float *out) {
      for (int k = 0; k < 3; ++k)
        out[k] = r[k] * v[0] + r[4 + k] * v[1] + r[8 + k] * v[2];
    };
    lightsSent = 0;
    if (camera.sun) {
      LightCmd sun = {};
      sun.hash = 0x73756e;
      sun.type = kLightDistant;
      float toSun[3];
      direction(camera.sunDirection, toSun);
      for (int k = 0; k < 3; ++k) {
        // Rounded, so that the light is not rebuilt for float noise.
        sun.vector[k] = -std::round(toSun[k] * 4096) / 4096;
        sun.radiance[k] = camera.sunColour[k] * sunScale;
      }
      sun.size = .6f;
      client.light(sun);
      ++lightsSent;
    }
    for (const auto &point : camera.points) {
      const float local[3] = {point.position[0] - r[3], point.position[1] - r[7], point.position[2] - r[11]};
      LightCmd light = {};
      light.type = kLightSphere;
      direction(local, light.vector);
      light.hash = 0x706f696e74;
      for (int k = 0; k < 3; ++k) {
        light.vector[k] = std::round(light.vector[k] * 16) / 16;
        light.radiance[k] = std::max(0.f, point.colour[k]) * pointScale;
        light.hash = mix(light.hash, uint64_t(int64_t(light.vector[k] * 16)));
      }
      light.hash |= 1;
      light.size = .1f;
      client.light(light);
      ++lightsSent;
    }
  }

  // The engine is about to draw these batches of a model.
  void captureBatches(const Geometry &geometry, const BatchRange &range, uint32_t caller) {
    ++callers[caller];
    if (range.first < 0 || range.count <= 0 || range.first + range.count > geometry.batchCount || !geometry.batches)
      return;
    const Layout *layout = currentLayout();
    if (!layout)
      return;
    // The engine's copy of the constants it gave the vertex shader: registers
    // are the rows of the column-vector matrices.
    const float *constants = at<float[256 * 4]>(kVertexConstants);
    const float *cameraRegisters = constants; // c0..c7: view and projection
    uint64_t cameraHash = 1;
    for (int k = 0; k < 32; ++k) {
      if (!std::isfinite(cameraRegisters[k]))
        return;
      uint32_t bits;
      std::memcpy(&bits, &cameraRegisters[k], 4);
      cameraHash = mix(cameraHash, bits);
    }
    FrameCamera &frameCamera = frameCameras[cameraHash];
    if (!frameCamera.draws)
      std::memcpy(frameCamera.registers, cameraRegisters, sizeof frameCamera.registers);
    // A skinned mesh is placed by its bones; anything else by g_WorldMatrix (c16).
    const uint32_t *item = drawItem;
    bool skinnedMesh = false;
    if (item && readable(item, 0x38)) {
      const auto *mesh = reinterpret_cast<const uint8_t *>(uintptr_t(item[2]));
      skinnedMesh = readable(mesh, 0x370) && (mesh[0x36c] & 1);
    }
    uint32_t boneCount = 0;
    const float *palette = skinnedMesh ? bonePalette(range, boneCount) : nullptr;
    if (skinnedMesh && (!palette || layout->boneIndices.stream < 0))
      return; // a pass that draws it without its skinning data
    float world[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    uint64_t worldHash = 0;
    if (palette) {
      worldHash = mix(worldHash, reinterpret_cast<uintptr_t>(palette));
      for (uint32_t k = 0; k < boneCount * 12; ++k)
        if (!std::isfinite(palette[k]))
          return;
    } else {
      std::memcpy(world, constants + 16 * 4, sizeof world);
      for (int k = 0; k < 12; ++k) {
        if (!std::isfinite(world[k]))
          return;
        uint32_t bits;
        std::memcpy(&bits, &world[k], 4);
        worldHash = mix(worldHash, bits);
      }
    }
    int quality = 0;
    bool doubleSided = false;
    const ShaderInfo *shader = currentShader();
    const bool sky = skyGeometry.count(&geometry) != 0;
    uint32_t blend = 0;
    const uint64_t material = currentMaterial(shader, quality, doubleSided, sky, blend, !skinnedMesh);
    const bool depthWrite = at<uint32_t>(kDepthWrite) != 0;
    const bool textured = quality >= 8;
    collectLights(shader, frameCamera);
    // Depth-style passes draw a textured material with a position-only vertex
    // format: wait for the pass that has the texture coordinates.
    if (textured && layout->texcoord.stream < 0)
      return;
    dumpDraw(caller);
    for (int32_t index = range.first; index < range.first + range.count; ++index) {
      // The same batch at the same place again is another pass of the frame.
      const uint64_t instance =
          mix(mix(mix(mix(reinterpret_cast<uintptr_t>(&geometry), uint64_t(index)), worldHash), cameraHash),
              uint64_t(blend != 0)) | 1; // (a blended pass over a solid one is a draw of its own)
      const auto earlier = drawnThisFrame.find(instance);
      if (earlier != drawnThisFrame.end() && earlier->second.second >= quality)
        continue;
      const Batch &batch = geometry.batches[index];
      uint64_t fingerprint = mix(reinterpret_cast<uintptr_t>(&geometry), uint64_t(index));
      if (batch.group < uint32_t(geometry.groupCount)) {
        const VertexGroup &group = geometry.groups[batch.group];
        for (uint64_t part : {uint64_t(reinterpret_cast<uintptr_t>(group.vertices)), uint64_t(batch.vertexStart),
                              uint64_t(batch.indexStart), uint64_t(batch.vertexCount), uint64_t(batch.indexCount),
                              material, uint64_t(boneCount)})
          fingerprint = mix(fingerprint, part);
        // And some of the vertex data itself: memory freed with one model is
        // reused by the next, at the same addresses.
        const uint32_t stride = geometry.stride;
        if (stride >= 12 && batch.vertexCount && batch.vertexStart + batch.vertexCount <= group.vertexCount) {
          const uint8_t *first = group.vertices + size_t(batch.vertexStart) * stride;
          const uint8_t *last = first + size_t(batch.vertexCount - 1) * stride;
          const uint8_t *middle = first + size_t(batch.vertexCount / 2) * stride;
          for (const uint8_t *sample : {first, middle, last})
            if (readable(sample, 12)) {
              uint32_t words[3];
              std::memcpy(words, sample, 12);
              for (uint32_t word : words)
                fingerprint = mix(fingerprint, word);
            }
        }
      }
      MeshRecord &record = meshes[fingerprint];
      if (!record.tried) {
        record.tried = true;
        record.hash = uploadBatch(geometry, index, *layout, material, fingerprint, boneCount, record.radius);
        if (!record.hash)
          ++skippedBatches;
      }
      record.lastFrame = frameNumber;
      if (!record.hash)
        continue;
      // The same object keeps its identity from frame to frame: the engine's
      // mesh object for this draw, and the batch within it. It counts as static
      // while its placement is what it was the frame before.
      const uint64_t identity = item ? mix(mix(item[2], uint64_t(index)), blend ? 0x626c : 0x6964) | 1 : instance;
      const uint64_t placement = worldHash;
      auto &last = placements[identity];
      const bool still = !palette && last.first == placement && last.second + 1 >= frameNumber;
      last = {placement, frameNumber};
      DrawCmd draw = {};
      draw.mesh = record.hash;
      draw.instanceId = identity;
      std::memcpy(draw.transform, world, sizeof draw.transform);
      draw.boneCount = boneCount;
      draw.classification = still ? 0 : 1; // static or dynamic
      // A sky dome: huge, and around the camera (whose position is -R^T t of
      // the view matrix in the registers).
      if (!palette) {
        largestBatch = std::max(largestBatch, record.radius);
        const float *r = cameraRegisters;
        float offset[3];
        for (int k = 0; k < 3; ++k)
          offset[k] = -(r[k] * r[3] + r[4 + k] * r[7] + r[8 + k] * r[11]) - world[k * 4 + 3];
        if (std::sqrt(offset[0] * offset[0] + offset[1] * offset[1] + offset[2] * offset[2]) < record.radius * .25f)
          largestAroundCamera = std::max(largestAroundCamera, record.radius);
      }
      if (!palette && record.radius > kSkyRadius) {
        const float *r = cameraRegisters;
        float offset[3];
        for (int k = 0; k < 3; ++k)
          offset[k] = -(r[k] * r[3] + r[4 + k] * r[7] + r[8 + k] * r[11]) - world[k * 4 + 3];
        const float distance = std::sqrt(offset[0] * offset[0] + offset[1] * offset[1] + offset[2] * offset[2]);
        if (distance < record.radius)
          skyGeometry.insert(&geometry);
      }
      draw.blend = blend;
      if (blend && !depthWrite)
        draw.flags |= kDrawNoDepthWrite;
      if (sky) {
        draw.flags |= kDrawCameraOnly;
        ++skyDraws;
      }
      // Every mesh is drawn double-sided for now: the engine's projection is
      // right-handed, so its winding would need flipping to cull.
      (void)doubleSided;
      draw.flags |= kDrawDoubleSided;
      const size_t bonesAt = frameBones.size();
      if (palette)
        frameBones.insert(frameBones.end(), palette, palette + size_t(boneCount) * 12);
      if (earlier != drawnThisFrame.end()) {
        frameDraws[earlier->second.first] = draw;
        frameDrawBones[earlier->second.first] = bonesAt;
        earlier->second.second = quality;
        continue;
      }
      drawnThisFrame[instance] = {frameDraws.size(), quality};
      frameDrawBones.push_back(bonesAt);
      frameDraws.push_back(draw);
      frameDrawCameras.push_back(cameraHash);
      ++frameCamera.draws;
    }
  }

  int __fastcall drawBatchesHook(Geometry *geometry, void *edx, const BatchRange *range, int argument) {
    ++batchHookCalls;
    if (GetCurrentThreadId() != renderThread)
      ++batchHookOtherThread;
    if (state == kRunning && geometry && range) {
      EnterCriticalSection(&captureLock);
      captureBatches(*geometry, *range, uint32_t(reinterpret_cast<uintptr_t>(_ReturnAddress())));
      LeaveCriticalSection(&captureLock);
    }
    // Nobody sees what the game itself draws under the output window: with
    // SkipGameDraws its model draws stop here, once captured.
    if (skipGameDraws && state == kRunning)
      return 1;
    return originalDrawBatches(geometry, edx, range, argument);
  }

  // Diagnostics: who reaches the engine's indexed-draw wrapper, and on which
  // thread. Keyed by thread and the first return addresses found on the stack.
  constexpr uint32_t kDrawIndexed = 0xB98720;
  int (__cdecl *originalDrawIndexed)(void *, void *) = nullptr;
  CRITICAL_SECTION chainLock;
  struct Chain {
    uint32_t thread;
    uint32_t address[5];
    bool operator<(const Chain &o) const { return std::memcmp(this, &o, sizeof *this) < 0; }
  };
  std::map<Chain, unsigned> chains;

  // A value on the stack that points just after a call instruction in the game.
  bool returnAddress(uint32_t value) {
    const uint32_t begin = uint32_t(reinterpret_cast<uintptr_t>(base)) + 0x1000, end = begin + 0x11fb000;
    if (value < begin + 8 || value >= end)
      return false;
    const uint8_t *code = reinterpret_cast<const uint8_t *>(uintptr_t(value));
    return code[-5] == 0xE8 || code[-2] == 0xFF || code[-3] == 0xFF || code[-6] == 0xFF;
  }

  // Diagnostics: the engine's two primitive draws, which everything that is
  // not a model goes through (HUD, menus, effects, post-processing). They draw
  // from the vertex and index buffers the engine has current.
  constexpr uint32_t kDrawPrimitives = 0xB9F6D0;      // (type, primitive count)
  constexpr uint32_t kDrawPrimitivesAll = 0xB9F750;   // (type): every index of the buffer
  constexpr uint32_t kCurrentIndices = 0x1B20594;     // index buffer object: +0x10 first index, +0x18 count
  constexpr uint32_t kCurrentStreams = 0x1B205A0;     // vertex buffer objects: +0 buffer, +0x14 offset, +0x18 stride, +0x1c count
  int (__cdecl *originalDrawPrimitives)(int, int) = nullptr;
  int (__cdecl *originalDrawPrimitivesAll)(int) = nullptr;

  // ---- The interface (HUD, menus, text) ----
  //
  // The game's interface shaders (uibaseshader, fontshader and their kin) take
  // quads in a canvas space and place them with g_WorldMatrix and
  // g_ViewProjMatrix; the colour is g_Color times the vertex colour, the
  // texture is on sampler 13, and g_param reshapes the texel (text keeps its
  // coverage in the red channel, for one). Such a draw is recognised by its
  // pixel shader sampling s13, and is redone here on the CPU: vertices to
  // output pixels, texture decoded with g_param applied, and sent to the
  // runtime's interface layer, which draws it over the finished frame.

  // Where an interface vertex shader keeps its constants (-1: it has none).
  struct InterfaceShader {
    bool known = false;
    bool text = false; // the font family: g_addPos, and coverage from red
    int viewProjection = -1, world = -1, colour = -1, uvOffset = -1, textureRate = -1, addRate = -1, parameter = -1,
        addPosition = -1;
  };
  std::unordered_map<const void *, InterfaceShader> interfaceShaders;
  std::unordered_map<const void *, int> interfaceSamplers; // pixel shader -> the register of g_Sampler0

  // Calls visit(name, register set, first register, register count) for a shader's constants.
  template <typename Shader, typename Visit> void forEachConstant(Shader *shader, Visit visit) {
    UINT bytes = 0;
    if (!shader || FAILED(shader->GetFunction(nullptr, &bytes)) || bytes < 8 || bytes > (1u << 20))
      return;
    std::vector<uint32_t> code((bytes + 3) / 4);
    if (FAILED(shader->GetFunction(code.data(), &bytes)))
      return;
    for (size_t i = 1; i + 1 < code.size() && (code[i] & 0xffff) == 0xfffe;) {
      const size_t words = code[i] >> 16;
      if (i + 1 + words > code.size())
        return;
      if (words >= 8 && code[i + 1] == 0x42415443) { // "CTAB"
        const auto *table = reinterpret_cast<const uint8_t *>(&code[i + 2]);
        const size_t size = (words - 1) * 4;
        uint32_t count, offset;
        std::memcpy(&count, table + 12, 4);
        std::memcpy(&offset, table + 16, 4);
        for (uint32_t c = 0; c < count && offset + (c + 1) * 20 <= size; ++c) {
          uint32_t name;
          uint16_t set, index;
          std::memcpy(&name, table + offset + c * 20, 4);
          std::memcpy(&set, table + offset + c * 20 + 4, 2);
          std::memcpy(&index, table + offset + c * 20 + 6, 2);
          if (name < size && std::memchr(table + name, 0, size - name)) {
            uint16_t registers;
            std::memcpy(&registers, table + offset + c * 20 + 8, 2);
            visit(reinterpret_cast<const char *>(table + name), int(set), int(index), int(registers));
          }
        }
        return;
      }
      i += 1 + words;
    }
  }

  // BC1 and BC3 blocks to BGRA8 (interface textures have to be plain pixels).
  void decodeColourBlock(const uint8_t *block, bool punchThrough, uint8_t out[16][4]) {
    uint16_t c0, c1;
    uint32_t bits;
    std::memcpy(&c0, block, 2);
    std::memcpy(&c1, block + 2, 2);
    std::memcpy(&bits, block + 4, 4);
    uint8_t palette[4][4];
    const uint16_t ends[2] = {c0, c1};
    for (int e = 0; e < 2; ++e) {
      palette[e][2] = uint8_t(((ends[e] >> 11) & 31) * 255 / 31);
      palette[e][1] = uint8_t(((ends[e] >> 5) & 63) * 255 / 63);
      palette[e][0] = uint8_t((ends[e] & 31) * 255 / 31);
      palette[e][3] = 255;
    }
    const bool three = punchThrough && c0 <= c1;
    for (int k = 0; k < 3; ++k) {
      palette[2][k] = uint8_t(three ? (palette[0][k] + palette[1][k]) / 2 : (2 * palette[0][k] + palette[1][k]) / 3);
      palette[3][k] = uint8_t(three ? 0 : (palette[0][k] + 2 * palette[1][k]) / 3);
    }
    palette[2][3] = 255;
    palette[3][3] = three ? 0 : 255;
    for (int i = 0; i < 16; ++i)
      std::memcpy(out[i], palette[(bits >> (i * 2)) & 3], 4);
  }
  bool decodeToBgra(IDirect3DTexture9 *texture, const D3DSURFACE_DESC &desc, std::vector<uint8_t> &out) {
    const uint32_t width = desc.Width, height = desc.Height;
    if (!width || !height || width > 4096 || height > 4096)
      return false;
    D3DLOCKED_RECT locked;
    if (FAILED(texture->LockRect(0, &locked, nullptr, D3DLOCK_READONLY)))
      return false;
    const auto *bits = static_cast<const uint8_t *>(locked.pBits);
    out.assign(size_t(width) * height * 4, 255);
    bool handled = true;
    switch (uint32_t(desc.Format)) {
    case D3DFMT_A8R8G8B8:
    case D3DFMT_X8R8G8B8:
      for (uint32_t y = 0; y < height; ++y) {
        std::memcpy(&out[size_t(y) * width * 4], bits + size_t(y) * locked.Pitch, size_t(width) * 4);
        if (desc.Format == D3DFMT_X8R8G8B8)
          for (uint32_t x = 0; x < width; ++x)
            out[(size_t(y) * width + x) * 4 + 3] = 255;
      }
      break;
    case D3DFMT_A8:
    case D3DFMT_L8:
      for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x) {
          uint8_t *pixel = &out[(size_t(y) * width + x) * 4];
          const uint8_t value = bits[size_t(y) * locked.Pitch + x];
          if (desc.Format == D3DFMT_A8)
            pixel[3] = value;
          else
            pixel[0] = pixel[1] = pixel[2] = value;
        }
      break;
    case D3DFMT_DXT3:
      decodeDxt3(bits, locked.Pitch, width, height, out);
      break;
    case D3DFMT_DXT1:
    case D3DFMT_DXT5: {
      const bool bc3 = desc.Format == D3DFMT_DXT5;
      for (uint32_t by = 0; by < (height + 3) / 4; ++by)
        for (uint32_t bx = 0; bx < (width + 3) / 4; ++bx) {
          const uint8_t *block = bits + size_t(by) * locked.Pitch + size_t(bx) * (bc3 ? 16 : 8);
          uint8_t pixels[16][4];
          decodeColourBlock(bc3 ? block + 8 : block, !bc3, pixels);
          if (bc3) {
            uint8_t alpha[8] = {block[0], block[1]};
            for (int k = 1; k < 7; ++k)
              alpha[k + 1] = alpha[0] > alpha[1] ? uint8_t(((7 - k) * alpha[0] + k * alpha[1]) / 7)
                                                 : k < 5 ? uint8_t(((5 - k) * alpha[0] + k * alpha[1]) / 5)
                                                         : uint8_t(k == 5 ? 0 : 255);
            uint64_t codes = 0;
            std::memcpy(&codes, block + 2, 6);
            for (int i = 0; i < 16; ++i)
              pixels[i][3] = alpha[(codes >> (i * 3)) & 7];
          }
          for (uint32_t y = 0; y < 4 && by * 4 + y < height; ++y)
            for (uint32_t x = 0; x < 4 && bx * 4 + x < width; ++x)
              std::memcpy(&out[(size_t(by * 4 + y) * width + bx * 4 + x) * 4], pixels[y * 4 + x], 4);
        }
      break;
    }
    default:
      handled = false;
    }
    texture->UnlockRect(0);
    return handled;
  }

  // Interface textures sent, by texture, shader family and g_param.
  struct InterfaceTexture {
    uint64_t id = 0; // zero: could not be sent
    unsigned lastFrame = 0;
    bool depth = false; // a scene depth target
    bool held = false;  // we hold a reference to it
  };
  std::unordered_map<uint64_t, InterfaceTexture> interfaceTextures;
  uint64_t interfaceSerial = 0;
  unsigned interfaceRefused = 0;

  // The texture on the interface sampler with g_param baked in:
  //   colour = rgb * p.x + p.y + p.z
  //   alpha  = a * p.x + (text: r; otherwise: the mean of rgb) * p.y + a * p.z
  uint64_t interfaceTexture(const void *object, const float parameter[3], bool text) {
    IDirect3DBaseTexture9 *bound = engineTexture(object);
    if (!bound)
      return 0;
    uint64_t key = mix(reinterpret_cast<uintptr_t>(bound), text);
    for (int k = 0; k < 3; ++k)
      key = mix(key, uint64_t(int64_t(std::lround(parameter[k] * 64))));
    InterfaceTexture &record = interfaceTextures[key];
    if (record.lastFrame) {
      record.lastFrame = frameNumber + 1;
      return record.id;
    }
    record.lastFrame = frameNumber + 1;
    D3DSURFACE_DESC desc;
    std::vector<uint8_t> pixels;
    if (bound->GetType() != D3DRTYPE_TEXTURE ||
        FAILED(static_cast<IDirect3DTexture9 *>(bound)->GetLevelDesc(0, &desc)) ||
        (desc.Usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)) ||
        !decodeToBgra(static_cast<IDirect3DTexture9 *>(bound), desc, pixels)) {
      if (interfaceRefused++ < 20)
        log("interface texture %p could not be read (format %08x, usage %lx)", static_cast<void *>(bound),
            bound->GetType() == D3DRTYPE_TEXTURE ? unsigned(desc.Format) : 0u,
            bound->GetType() == D3DRTYPE_TEXTURE ? desc.Usage : 0ul);
      return 0;
    }
    const float x = parameter[0], y = parameter[1], z = parameter[2];
    if (std::fabs(x - 1) > 1e-3f || std::fabs(y) > 1e-3f || std::fabs(z) > 1e-3f)
      for (size_t i = 0; i < pixels.size(); i += 4) {
        const float b = pixels[i] / 255.f, g = pixels[i + 1] / 255.f, r = pixels[i + 2] / 255.f,
                    a = pixels[i + 3] / 255.f;
        const float alpha = a * x + (text ? r : (r + g + b) / 3) * y + a * z;
        const float colour[3] = {b * x + y + z, g * x + y + z, r * x + y + z};
        for (int k = 0; k < 3; ++k)
          pixels[i + k] = uint8_t(std::lround(255 * std::min(1.f, std::max(0.f, colour[k]))));
        pixels[i + 3] = uint8_t(std::lround(255 * std::min(1.f, std::max(0.f, alpha))));
      }
    UITextureCmd cmd = {};
    cmd.id = mix(0x7569, ++interfaceSerial) | 1;
    cmd.width = desc.Width;
    cmd.height = desc.Height;
    client.uiTexture(cmd, pixels.data());
    record.id = cmd.id;
    return record.id;
  }

  // The frame's interface, in draw order.
  std::vector<UIVertex> interfaceVertices;
  std::vector<uint32_t> interfaceIndices;
  std::vector<UICommand> interfaceCommands;
  unsigned interfaceDraws = 0, interfaceSkipped = 0;
  std::unordered_set<uint64_t> interfaceLogged;

  // ---- Interface draws replayed with the game's own shaders (host passes) ----

  // A game shader as the host knows it: its id (a hash of its bytecode), how
  // many constant registers it reads, and its samplers.
  struct ReplayShader {
    uint64_t id = 0; // zero: its bytecode could not be read
    const char *name = "?"; // as the game's shader archives call it
    bool unwanted = false;  // a raster lighting trick the path tracer has no use for
    bool refracts = false;  // samples the scene behind it on purpose
    int cameraParam = -1;   // a pixel shader's g_CameraParam register: how it decodes the scene depth texture
    uint32_t constants = 0;
    std::vector<int> samplers;
  };
  std::unordered_map<const void *, ReplayShader> replayShaders;
  std::unordered_set<uint64_t> replayShadersSent;
  template <typename Shader> const ReplayShader &replayShader(Shader *shader) {
    auto found = replayShaders.find(shader);
    if (found != replayShaders.end())
      return found->second;
    ReplayShader info;
    UINT bytes = 0;
    std::vector<uint32_t> code;
    if (SUCCEEDED(shader->GetFunction(nullptr, &bytes)) && bytes >= 8 && bytes < (1u << 20)) {
      code.resize((bytes + 3) / 4);
      if (SUCCEEDED(shader->GetFunction(code.data(), &bytes))) {
        uint64_t hash = bytes;
        for (uint32_t word : code)
          hash = mix(hash, word);
        info.id = hash | 1;
        const auto *named = std::lower_bound(std::begin(kShaderNames), std::end(kShaderNames), info.id,
                                             [](const ShaderName &entry, uint64_t id) { return entry.id < id; });
        if (named != std::end(kShaderNames) && named->id == info.id)
          info.name = named->name;
        // Effects that stand in for lighting on a rasterized picture: glows
        // drawn over the scene where a light would fall. The path tracer
        // lights the scene itself.
        char lower[64] = "";
        for (size_t i = 0; i + 1 < sizeof lower && info.name[i]; ++i)
          lower[i] = char(std::tolower(static_cast<unsigned char>(info.name[i])));
        for (const char *prefix : {"espshaderpointlight", "espshaderlaplacianrangelight"})
          info.unwanted |= std::strncmp(lower, prefix, std::strlen(prefix)) == 0;
        // And whole-screen passes of the game's own post-processing that the
        // effect system issues: a screen blur, a numbered filter, film grain, and the passes that
        // lay part of the scene back over itself displaced (heat shimmer), which
        // need the game's own scene copy and displacement buffer to come out right.
        // (Pixel shaders only: their vertex shaders are shared with ordinary particles.)
        const bool pixel = (code[0] >> 16) == 0xffff;
        for (const char *prefix : {"espshaderscreenblur", "filter0", "filter1", "filtershadergather",
                                   "filtershadercopytex"})
          info.unwanted |= pixel && std::strncmp(lower, prefix, std::strlen(prefix)) == 0;
        // Heat shimmer: the scene read back at the pixel's own place on screen,
        // nudged by a distortion texture. The frame is the right stand-in.
        info.refracts = pixel && std::strstr(lower, "shimmer") != nullptr;
        forEachConstant(shader, [&](const char *name, int set, int index, int count) {
          if (set == 2 && !std::strcmp(name, "g_CameraParam"))
            info.cameraParam = index;
          if (set == 2) // float registers
            info.constants = std::max(info.constants, uint32_t(index + std::max(count, 1)));
          else if (set == 3)
            for (int n = index; n < index + std::max(count, 1) && n < 16; ++n)
              info.samplers.push_back(n);
        });
        if (replayShadersSent.insert(info.id).second)
          client.hostShader(info.id, code.data(), bytes);
      }
    }
    return replayShaders.emplace(shader, std::move(info)).first->second;
  }

  // Where the game is drawing. Effects are also drawn into smaller off-screen
  // targets (low-resolution particles, the sources of distortion and glow),
  // which a later draw puts on screen: such a target becomes a target of the
  // host's, the draws into it go there, and the draw that samples it samples
  // the host's copy.
  struct Offscreen {
    uint64_t handle = 0;
    uint32_t width = 0, height = 0;
    unsigned lastDrawn = 0; // frame + 1
  };
  std::unordered_map<const void *, Offscreen> offscreenTargets; // by the game's texture
  struct DrawTarget {
    bool known = false; // false: neither the full-size picture nor a texture we can stand in for
    uint64_t handle = 0; // zero: the frame
    uint32_t width = 0, height = 0;
  };
  uint32_t backBufferSize[2] = {};
  unsigned backBufferFrame = ~0u;
  // pictureIsBackBuffer: the caller draws its final picture to the back buffer
  // (the interface does), so a full-size texture is a buffer of its own.
  DrawTarget currentTarget(bool markDrawn, bool pictureIsBackBuffer = false) {
    DrawTarget result;
    IDirect3DDevice9 *device = at<IDirect3DDevice9 *>(kDevice);
    if (!device)
      return result;
    if (backBufferFrame != frameNumber) { // once a frame: the size of the game's back buffer
      backBufferFrame = frameNumber;
      IDirect3DSurface9 *back = nullptr;
      D3DSURFACE_DESC desc = {};
      if (SUCCEEDED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &back)) && back) {
        if (SUCCEEDED(back->GetDesc(&desc)))
          backBufferSize[0] = desc.Width, backBufferSize[1] = desc.Height;
        back->Release();
      }
    }
    IDirect3DSurface9 *surface = nullptr;
    D3DSURFACE_DESC desc = {};
    if (FAILED(device->GetRenderTarget(0, &surface)) || !surface)
      return result;
    if (SUCCEEDED(surface->GetDesc(&desc))) {
      result.width = desc.Width, result.height = desc.Height;
      // IID_IDirect3DTexture9, spelled out (no d3d9 import library is linked)
      static const GUID textureInterface = {0x85c31227, 0x3de5, 0x4f00, {0x9b, 0x3a, 0xf1, 0x1a, 0xc3, 0x8c, 0x18, 0xb5}};
      IDirect3DTexture9 *texture = nullptr;
      const bool fullSize = !backBufferSize[0] || (desc.Width == backBufferSize[0] && desc.Height == backBufferSize[1]);
      const bool isTexture =
          SUCCEEDED(surface->GetContainer(textureInterface, reinterpret_cast<void **>(&texture))) && texture;
      if (fullSize && !(pictureIsBackBuffer && isTexture)) {
        result.known = true; // the picture itself (or, for the scene's effects, the scene's target): the frame
        if (texture)
          texture->Release();
      } else {
        if (isTexture) {
          Offscreen &offscreen = offscreenTargets[texture];
          if (!offscreen.handle || offscreen.width != desc.Width || offscreen.height != desc.Height) {
            offscreen.handle = (mix(0x6f6666, reinterpret_cast<uintptr_t>(texture)) & 0x7fffffffffffull) | 4;
            offscreen.width = desc.Width, offscreen.height = desc.Height;
          }
          if (markDrawn)
            offscreen.lastDrawn = frameNumber + 1;
          result.known = true;
          result.handle = offscreen.handle;
          texture->Release();
        }
      }
    }
    surface->Release();
    return result;
  }
  // The host's copy of an off-screen target drawn into this frame, or zero.
  uint64_t offscreenCopy(IDirect3DBaseTexture9 *texture) {
    const auto found = offscreenTargets.find(texture);
    return found != offscreenTargets.end() && found->second.lastDrawn == frameNumber + 1 ? found->second.handle : 0;
  }

  // A one-pixel white texture: read as depth, the far plane.
  uint64_t farDepthTexture() {
    static unsigned sent = 0;
    constexpr uint64_t handle = 0x6661720000000002ull;
    if (!sent || sent + 300 < frameNumber + 1) {
      const uint8_t white[4] = {255, 255, 255, 255};
      client.hostTexture({handle, 1, 1}, white);
      sent = frameNumber + 1;
    }
    return handle;
  }

  // Textures those shaders sample, as host targets: plain decoded pixels.
  std::unordered_map<IDirect3DBaseTexture9 *, InterfaceTexture> replayTextures;
  // 0: nothing bound or unreadable; 1: a render target (the frame stands in).
  uint64_t replayTexture(const void *object, bool &target, bool &depth) {
    target = depth = false;
    IDirect3DBaseTexture9 *bound = engineTexture(object);
    if (!bound)
      return 0;
    InterfaceTexture &record = replayTextures[bound];
    // The runtime drops a host target nothing has used for 600 frames: one
    // coming back into use after a while is sent again, under its handle.
    // Only a texture we hold a reference to is known to still be the same one.
    const bool known = record.lastFrame != 0 && record.held,
               lapsed = known && record.lastFrame + 400 < frameNumber + 1;
    record.lastFrame = frameNumber + 1;
    if (known && !lapsed)
      return record.id;
    D3DSURFACE_DESC desc;
    std::vector<uint8_t> pixels;
    if (bound->GetType() != D3DRTYPE_TEXTURE ||
        FAILED(static_cast<IDirect3DTexture9 *>(bound)->GetLevelDesc(0, &desc)))
      return 0;
    if (const uint64_t copy = offscreenCopy(bound))
      return copy; // an off-screen target we drew into this frame
    if (desc.Usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)) {
      // The game's scene depth (a float target, sampled by soft particles to
      // fade where they meet a surface) has no stand-in yet: "far everywhere".
      record.id = desc.Format == D3DFMT_R32F || desc.Format == D3DFMT_R16F ? 0 : 1;
      record.depth = record.id == 0;
      target = record.id == 1;
      depth = record.depth;
      return record.depth ? farDepthTexture() : record.id;
    }
    if (!decodeToBgra(static_cast<IDirect3DTexture9 *>(bound), desc, pixels)) {
      if (interfaceRefused++ < 20)
        log("interface texture %p could not be read (format %08x)", static_cast<void *>(bound), unsigned(desc.Format));
      record.id = 0;
      return 0;
    }
    HostTextureCmd cmd = {};
    cmd.handle = known && record.id > 1 ? record.id : (mix(0x686f7374, ++interfaceSerial) & 0x7fffffffffffull) | 2;
    cmd.width = desc.Width;
    cmd.height = desc.Height;
    client.hostTexture(cmd, pixels.data());
    record.id = cmd.handle;
    if (!record.held) {
      bound->AddRef(); // see sendTexture; never a render target, which a device reset must be able to free
      record.held = true;
    }
    return record.id;
  }

  bool replayInterfaceDraws = true; // replay interface draws with the game's shaders; otherwise redo them on the CPU
  unsigned replayed = 0, replayedTargets = 0;

  unsigned unwantedDraws = 0;
  bool effectBisect = false, replayIsEffect = false;
  constexpr unsigned kBisectFrames = 180;
  std::vector<std::pair<uint64_t, const char *>> bisectShaders;
  uint32_t replayCaller = 0; // the engine code issuing the draw being replayed
  std::unordered_set<uint64_t> replayKinds;

  // One primitive draw, sent whole: shaders, constants, samplers and the
  // vertices its indices use, from the engine's current buffers.
  // indexCount: indices drawn, starting at the index buffer object's first.
  // type: D3DPT_TRIANGLELIST, _TRIANGLESTRIP or _TRIANGLEFAN. indexed: count
  // indices from the index buffer object's first; otherwise count vertices in
  // order from the vertex buffers' start.
  bool replayPrimitives(const Layout &layout, int type, uint32_t count, uint32_t flags = 0, bool scissored = false,
                        bool indexed = true, const DrawTarget *target = nullptr) {
    const auto *pending = at<const uint32_t *>(kPendingShader);
    if (!pending || !readable(pending, 0x1c) || !pending[2] || !pending[6] || layout.elements.empty() || count < 3 ||
        count > 200000 || (type != D3DPT_TRIANGLELIST && type != D3DPT_TRIANGLESTRIP && type != D3DPT_TRIANGLEFAN))
      return false;
    const ReplayShader &vs = replayShader(reinterpret_cast<IDirect3DVertexShader9 *>(uintptr_t(pending[2])));
    const ReplayShader &ps = replayShader(reinterpret_cast<IDirect3DPixelShader9 *>(uintptr_t(pending[6])));
    if (!vs.id || !ps.id)
      return false;
    if (vs.unwanted || ps.unwanted) {
      ++unwantedDraws;
      return true; // dealt with: left out on purpose
    }
    if (effectBisect && replayIsEffect) {
      // Diagnostics: one effect pixel shader at a time, in turn (see frameEnd).
      size_t slot = 0;
      while (slot < bisectShaders.size() && bisectShaders[slot].first != ps.id)
        ++slot;
      if (slot == bisectShaders.size()) {
        bisectShaders.push_back({ps.id, ps.name});
        log("effect bisect: slot %u is ps %s (first seen with vs %s)", unsigned(slot), ps.name, vs.name);
      }
      if (slot != (frameNumber / kBisectFrames) % bisectShaders.size())
        return true;
    }
    IDirect3DIndexBuffer9 *indexBuffer = nullptr;
    void *indexData = nullptr;
    uint32_t indexBytes = 0;
    if (indexed) {
      const auto *indexObject = at<const uint32_t *>(kCurrentIndices);
      D3DINDEXBUFFER_DESC description;
      if (!indexObject || !readable(indexObject, 0x20))
        return false;
      indexBuffer = reinterpret_cast<IDirect3DIndexBuffer9 *>(uintptr_t(indexObject[0]));
      if (!indexBuffer || FAILED(indexBuffer->GetDesc(&description)))
        return false;
      indexBytes = description.Format == D3DFMT_INDEX32 ? 4 : 2;
      if (FAILED(indexBuffer->Lock(indexObject[4] * indexBytes, count * indexBytes, &indexData, D3DLOCK_READONLY)))
        return false;
    }
    // Only the vertices the draw uses, as a triangle list from zero.
    auto index = [&](uint32_t i) {
      return !indexed ? i
             : indexBytes == 4 ? static_cast<const uint32_t *>(indexData)[i]
                               : uint32_t(static_cast<const uint16_t *>(indexData)[i]);
    };
    uint32_t lowest = ~0u, highest = 0;
    for (uint32_t i = 0; i < count; ++i) {
      lowest = std::min(lowest, index(i));
      highest = std::max(highest, index(i));
    }
    std::vector<uint32_t> indices;
    indices.reserve(count * (type == D3DPT_TRIANGLELIST ? 1 : 3));
    if (type == D3DPT_TRIANGLELIST) {
      for (uint32_t i = 0; i + 2 < count; i += 3)
        for (int k = 0; k < 3; ++k)
          indices.push_back(index(i + k) - lowest);
    } else {
      for (uint32_t i = 0; i + 2 < count; ++i) {
        // A fan turns about its first vertex; a strip about its last two.
        const uint32_t a = type == D3DPT_TRIANGLEFAN ? index(0) : index(i), b = index(i + 1), c = index(i + 2);
        if (a != b && b != c && a != c)
          indices.insert(indices.end(), {a - lowest, b - lowest, c - lowest});
      }
    }
    if (indexBuffer)
      indexBuffer->Unlock();
    if (indices.empty())
      return false;

    // The vertex streams the declaration reads.
    HostDrawCmd draw = {};
    IDirect3DVertexBuffer9 *locked[4] = {};
    const void *vertices[4] = {};
    bool complete = true;
    const auto &streams = at<const uint32_t *[16]>(kCurrentStreams);
    for (const HostAttribute &element : layout.elements) {
      const int stream = element.stream;
      if (locked[stream] || !complete)
        continue;
      const uint32_t *object = streams[stream];
      if (!object || !readable(object, 0x20)) {
        complete = false;
        break;
      }
      auto *buffer = reinterpret_cast<IDirect3DVertexBuffer9 *>(uintptr_t(object[0]));
      const uint32_t offset = object[5], stride = object[6], count = object[7];
      void *data = nullptr;
      if (!buffer || !stride || stride > 128 || highest >= count ||
          FAILED(buffer->Lock(offset + lowest * stride, (highest - lowest + 1) * stride, &data, D3DLOCK_READONLY))) {
        complete = false;
        break;
      }
      locked[stream] = buffer;
      vertices[stream] = data;
      draw.vertexStride[stream] = stride;
      draw.vertexBytes[stream] = (highest - lowest + 1) * stride;
    }
    if (complete) {
      HostSampler samplers[32];
      uint32_t samplerCount = 0;
      bool samplesTarget = false;
      const auto &stages = at<void *[32]>(kTextureStages);
      for (int n : ps.samplers) {
        bool target = false, depth = false;
        const uint64_t handle = replayTexture(stages[n * 2], target, depth);
        if (!handle)
          continue; // the host tells the shader the sampler is empty
        HostSampler sampler = {};
        sampler.sampler = uint32_t(n);
        sampler.target = target ? 0 : handle;
        sampler.flags = kHostSamplerLinear | kHostSamplerClampU | kHostSamplerClampV | (target ? kHostSamplerFrame : 0);
        if (depth && ps.cameraParam >= 0 && ps.cameraParam < 224) {
          // The game's scene depth: the host has the scene's own to give.
          const float *decode = &at<float[224 * 4]>(kPixelConstants)[ps.cameraParam * 4];
          if (decode[1] != 0) {
            sampler.flags = kHostSamplerSceneDepth | kHostSamplerClampU | kHostSamplerClampV;
            draw.depthDecode[0] = decode[0], draw.depthDecode[1] = decode[1];
          }
        }
        samplers[samplerCount++] = sampler;
        samplesTarget |= target;
      }
      // The interface's blur over a picture that is not one we drew: a glow or
      // haze laid over the whole scene from the game's own copy of it. With the
      // frame standing in for that copy it comes out as offset ghosts of the
      // scene; like the game's other post-processing, it is left out.
      // The same goes for an effect draw whose texture is one of the game's
      // render targets (a copy of the scene laid back over it: afterimages,
      // feedback blur): with the frame standing in, a shifted ghost of the picture.
      if (samplesTarget && ((replayIsEffect && !ps.refracts) || !std::strncmp(ps.name, "uigauss", 7))) {
        static std::unordered_set<uint64_t> reported;
        if (replayIsEffect && reported.insert(mix(vs.id, ps.id)).second)
          log("effect draw left out, it samples a render target: caller %08x vs %s ps %s, %u indices, blend %u (%u %u)",
              replayCaller - uint32_t(reinterpret_cast<uintptr_t>(base)) + 0x400000, vs.name, ps.name,
              unsigned(indices.size()), unsigned(at<uint32_t>(kAlphaBlendEnable)), unsigned(at<uint32_t>(kSourceBlend)),
              unsigned(at<uint32_t>(kDestinationBlend)));
        ++unwantedDraws;
        for (IDirect3DVertexBuffer9 *buffer : locked)
          if (buffer)
            buffer->Unlock();
        return true;
      }
      draw.vertexShader = vs.id;
      draw.pixelShader = ps.id;
      draw.indexCount = uint32_t(indices.size());
      draw.attributeCount = uint32_t(layout.elements.size());
      draw.samplerCount = samplerCount;
      draw.vertexConstants = std::min(vs.constants, 256u);
      draw.pixelConstants = std::min(ps.constants, 224u);
      draw.blendEnable = at<uint32_t>(kAlphaBlendEnable) != 0;
      draw.sourceBlend = at<uint32_t>(kSourceBlend);
      draw.destinationBlend = at<uint32_t>(kDestinationBlend);
      draw.blendOperation = at<uint32_t>(kBlendOperation);
      draw.alphaFunction = at<uint32_t>(kAlphaTestEnable) ? at<uint32_t>(kAlphaFunction) : 0;
      draw.alphaReference = at<uint8_t>(kAlphaReference);
      draw.flags = flags;
      draw.colorWriteMask = 0xf;
      if (target && target->handle) {
        draw.target = target->handle;
        draw.targetWidth = target->width;
        draw.targetHeight = target->height;
        draw.flags &= ~uint32_t(kHostDrawDepthTest); // the scene's depth is the frame's only
      }
      if (scissored) {
        // What the game clips this draw to (its minimap, to the map's frame),
        // and which channels it writes: from the device, which has them as set.
        IDirect3DDevice9 *device = at<IDirect3DDevice9 *>(kDevice);
        DWORD enabled = 0, channels = 0xf;
        RECT rect = {};
        D3DVIEWPORT9 viewport = {};
        if (device && SUCCEEDED(device->GetRenderState(D3DRS_COLORWRITEENABLE, &channels)))
          draw.colorWriteMask = channels & 0xf;
        if (device && SUCCEEDED(device->GetRenderState(D3DRS_SCISSORTESTENABLE, &enabled)) && enabled &&
            SUCCEEDED(device->GetScissorRect(&rect)) && SUCCEEDED(device->GetViewport(&viewport)) &&
            rect.right > rect.left && rect.bottom > rect.top && viewport.Width && viewport.Height) {
          draw.scissor[0] = rect.left, draw.scissor[1] = rect.top;
          draw.scissor[2] = rect.right - rect.left, draw.scissor[3] = rect.bottom - rect.top;
          if (!draw.target) { // (an off-screen target's size is already given)
            draw.targetWidth = viewport.X + viewport.Width;
            draw.targetHeight = viewport.Y + viewport.Height;
          }
        }
      }
      // Diagnostics: each distinct kind of replayed draw, once, by shader and
      // target; the shader ids are hashes of the bytecode, which the game's
      // shader archives name.
      {
        const uint64_t kind = mix(mix(mix(vs.id, ps.id), draw.target), replayCaller >> 12);
        if (replayKinds.size() < 300 && replayKinds.insert(kind).second) {
          char text[400] = "";
          size_t used = 0;
          for (uint32_t i = 0; i < samplerCount && used < sizeof text - 60; ++i) {
            IDirect3DBaseTexture9 *bound = engineTexture(stages[samplers[i].sampler * 2]);
            D3DSURFACE_DESC desc = {};
            if (bound && bound->GetType() == D3DRTYPE_TEXTURE)
              static_cast<IDirect3DTexture9 *>(bound)->GetLevelDesc(0, &desc);
            used += std::snprintf(text + used, sizeof text - used, " s%u:%s%ux%u/%x", samplers[i].sampler,
                                  samplers[i].flags & kHostSamplerFrame ? "frame-for-" : desc.Usage ? "copy-of-" : "",
                                  desc.Width, desc.Height, unsigned(desc.Format));
          }
          log("replayed draw kind: caller %08x vs %s ps %s, %u indices, target %ux%u%s, blend %u (%u %u), flags %x;%s",
              replayCaller - uint32_t(reinterpret_cast<uintptr_t>(base)) + 0x400000, vs.name, ps.name, draw.indexCount,
              draw.targetWidth, draw.targetHeight, draw.target ? " (off-screen)" : "", draw.blendEnable, draw.sourceBlend,
              draw.destinationBlend, draw.flags, text);
        }
      }
      client.hostDraw(draw, layout.elements.data(), samplers, at<float[256 * 4]>(kVertexConstants),
                      at<float[224 * 4]>(kPixelConstants), vertices, indices.data());
      ++replayed;
      replayedTargets += samplesTarget;
    }
    for (IDirect3DVertexBuffer9 *buffer : locked)
      if (buffer)
        buffer->Unlock();
    return complete;
  }

  // The engine is about to draw primitives: if they are interface quads, take them.
  void captureInterface(int type, int count) {
    const auto *pending = at<const uint32_t *>(kPendingShader);
    if (!pending || !readable(pending, 0x1c) || !pending[2] || !pending[6])
      return;
    auto *pixelShader = reinterpret_cast<IDirect3DPixelShader9 *>(uintptr_t(pending[6]));
    auto sampler = interfaceSamplers.find(pixelShader);
    if (sampler == interfaceSamplers.end()) {
      int found = -1;
      forEachConstant(pixelShader, [&](const char *name, int set, int index, int) {
        if (set == 3 && !std::strcmp(name, "g_Sampler0"))
          found = index;
      });
      sampler = interfaceSamplers.emplace(pixelShader, found).first;
    }
    if (sampler->second != 13)
      return; // not an interface shader
    auto *vertexShader = reinterpret_cast<IDirect3DVertexShader9 *>(uintptr_t(pending[2]));
    InterfaceShader &shader = interfaceShaders[vertexShader];
    if (!shader.known) {
      shader.known = true;
      forEachConstant(vertexShader, [&](const char *name, int set, int index, int) {
        if (set != 2)
          return;
        if (!std::strcmp(name, "g_ViewProjMatrix"))
          shader.viewProjection = index;
        else if (!std::strcmp(name, "g_WorldMatrix"))
          shader.world = index;
        else if (!std::strcmp(name, "g_Color"))
          shader.colour = index;
        else if (!std::strcmp(name, "g_UVOffset"))
          shader.uvOffset = index;
        else if (!std::strcmp(name, "g_TexValidRate"))
          shader.textureRate = index;
        else if (!std::strcmp(name, "g_ColorAddRate"))
          shader.addRate = index;
        else if (!std::strcmp(name, "g_param"))
          shader.parameter = index;
        else if (!std::strcmp(name, "g_addPos"))
          shader.addPosition = index, shader.text = true;
      });
    }
    // (Replayed with its own shaders, a draw needs none of this understood.)
    if (!replayInterfaceDraws &&
        (shader.viewProjection < 0 || shader.world < 0 || shader.viewProjection > 252 || shader.world > 253)) {
      ++interfaceSkipped;
      return;
    }
    const Layout *layout = currentLayout();
    const auto *indexObject = at<const uint32_t *>(kCurrentIndices);
    const auto *vertexObject = at<const uint32_t *>(kCurrentStreams);
    if (!layout || layout->position.stream != 0 || (!replayInterfaceDraws && layout->texcoord.stream != 0) ||
        !indexObject || !vertexObject ||
        !readable(indexObject, 0x20) || !readable(vertexObject, 0x20))
      return;
    // The primitives as a triangle list.
    uint32_t indexCount;
    if (type == D3DPT_TRIANGLELIST)
      indexCount = count >= 0 ? uint32_t(count) * 3 : indexObject[6];
    else if (type == D3DPT_TRIANGLESTRIP)
      indexCount = count >= 0 ? uint32_t(count) + 2 : indexObject[6];
    else
      return;
    const uint32_t firstIndex = indexObject[4], vertexOffset = vertexObject[5], stride = vertexObject[6],
                   vertexCount = vertexObject[7];
    auto *indexBuffer = reinterpret_cast<IDirect3DIndexBuffer9 *>(uintptr_t(indexObject[0]));
    auto *vertexBuffer = reinterpret_cast<IDirect3DVertexBuffer9 *>(uintptr_t(vertexObject[0]));
    if (!indexBuffer || !vertexBuffer || indexCount < 3 || indexCount > 60000 || !vertexCount || vertexCount > 40000 ||
        stride < 12 || stride > 64)
      return;

    if (replayInterfaceDraws) {
      // The interface, too, draws into off-screen targets (a glow is the
      // elements drawn small, blurred, and laid back over them).
      const DrawTarget target = currentTarget(true, true);
      if (target.known && replayPrimitives(*layout, type, indexCount, 0, true, true, &target))
        ++interfaceDraws;
      else
        ++interfaceSkipped;
      return;
    }

    const float *constants = at<float[256 * 4]>(kVertexConstants);
    auto constant = [&](int index) -> const float * {
      static const float zero[4] = {};
      return index >= 0 && index < 256 ? constants + index * 4 : zero;
    };
    static const float one[4] = {1, 1, 1, 1};
    const float *colour = shader.colour >= 0 ? constant(shader.colour) : one;
    const float *textureRate = shader.textureRate >= 0 ? constant(shader.textureRate) : one;
    const float *addRate = constant(shader.addRate);
    static const float plain[3] = {1, 0, 0};
    const float *parameter = shader.parameter >= 0 ? constant(shader.parameter) : plain;
    // g_TexValidRate zero: the quad is a plain colour (g_ColorAddRate).
    const bool untextured = shader.textureRate >= 0 && std::fabs(textureRate[0]) + std::fabs(textureRate[1]) +
                                                               std::fabs(textureRate[2]) + std::fabs(textureRate[3]) < 1e-4f;
    const float *rate = untextured ? addRate : textureRate;
    uint64_t texture = 0;
    if (!untextured) {
      texture = interfaceTexture(at<void *[32]>(kTextureStages)[13 * 2], parameter, shader.text);
      if (!texture) {
        ++interfaceSkipped; // a render target (a blurred or captured screen) or unreadable
        return;
      }
    }

    D3DINDEXBUFFER_DESC indexDesc;
    void *indexData = nullptr, *vertexData = nullptr;
    if (FAILED(indexBuffer->GetDesc(&indexDesc)))
      return;
    const uint32_t indexBytes = indexDesc.Format == D3DFMT_INDEX32 ? 4 : 2;
    if (FAILED(indexBuffer->Lock(firstIndex * indexBytes, indexCount * indexBytes, &indexData, D3DLOCK_READONLY)))
      return;
    if (FAILED(vertexBuffer->Lock(vertexOffset, vertexCount * stride, &vertexData, D3DLOCK_READONLY))) {
      indexBuffer->Unlock();
      return;
    }
    const SharedHeader *shared = client.header();
    const float width = float(std::max(1u, shared->drawableWidth.load())),
                height = float(std::max(1u, shared->drawableHeight.load()));
    const float *firstWorld = constant(shader.world), *viewProjection = constant(shader.viewProjection);
    const float *uvOffset = constant(shader.uvOffset), *addPosition = constant(shader.addPosition);
    const bool floatColour = layout->colour.type == D3DDECLTYPE_FLOAT4;
    const size_t firstVertex = interfaceVertices.size();
    bool valid = layout->position.offset + 12u <= stride && layout->texcoord.offset + 8u <= stride &&
                 (layout->colour.stream != 0 || layout->colour.offset + (floatColour ? 16u : 4u) <= stride);
    for (uint32_t i = 0; valid && i < vertexCount; ++i) {
      const uint8_t *record = static_cast<const uint8_t *>(vertexData) + size_t(i) * stride;
      float position[3], uv[2];
      std::memcpy(position, record + layout->position.offset, 12);
      // The quad shaders keep several world matrices and a vertex's w says
      // which (three registers each); text has one, and w is a plain 1.
      const float *world = firstWorld;
      if (!shader.text && layout->position.type == D3DDECLTYPE_FLOAT4 && layout->position.offset + 16u <= stride) {
        float w;
        std::memcpy(&w, record + layout->position.offset + 12, 4);
        const int matrix = std::isfinite(w) && w >= 0 && w < 60 ? int(w) : 0;
        world = constant(shader.world + matrix * 3);
      }
      std::memcpy(uv, record + layout->texcoord.offset, 8);
      // Registers are the rows of the column-vector matrices.
      float placed[4] = {0, 0, 0, 1};
      for (int r = 0; r < 3; ++r)
        placed[r] = world[r * 4] * position[0] + world[r * 4 + 1] * position[1] + world[r * 4 + 2] * position[2] +
                    world[r * 4 + 3];
      float clip[4];
      for (int r = 0; r < 4; ++r)
        clip[r] = viewProjection[r * 4] * placed[0] + viewProjection[r * 4 + 1] * placed[1] +
                  viewProjection[r * 4 + 2] * placed[2] + viewProjection[r * 4 + 3] * placed[3];
      const float w = std::fabs(clip[3]) > 1e-6f ? clip[3] : 1;
      UIVertex out = {};
      out.x = ((clip[0] + addPosition[0]) / w * .5f + .5f) * width;
      out.y = (.5f - (clip[1] + addPosition[1]) / w * .5f) * height;
      out.u = uv[0] + uvOffset[0];
      out.v = uv[1] + uvOffset[1];
      float tint[4] = {1, 1, 1, 1};
      if (layout->colour.stream == 0) {
        if (floatColour) {
          std::memcpy(tint, record + layout->colour.offset, 16);
        } else {
          const uint8_t *c = record + layout->colour.offset; // D3DCOLOR: b g r a
          tint[0] = c[2] / 255.f, tint[1] = c[1] / 255.f, tint[2] = c[0] / 255.f, tint[3] = c[3] / 255.f;
        }
      }
      uint32_t packed = 0;
      for (int k = 0; k < 4; ++k) {
        const float value = tint[k] * colour[k] * rate[k];
        packed |= uint32_t(std::lround(255 * std::min(1.f, std::max(0.f, std::isfinite(value) ? value : 0.f))))
                  << (k * 8);
      }
      out.color = packed;
      valid = std::isfinite(out.x) && std::isfinite(out.y) && std::isfinite(out.u) && std::isfinite(out.v);
      interfaceVertices.push_back(out);
    }
    const size_t firstOut = interfaceIndices.size();
    auto index = [&](uint32_t i) {
      return indexBytes == 4 ? static_cast<const uint32_t *>(indexData)[i]
                             : uint32_t(static_cast<const uint16_t *>(indexData)[i]);
    };
    if (valid && type == D3DPT_TRIANGLELIST) {
      for (uint32_t i = 0; i + 2 < indexCount; i += 3)
        for (int k = 0; k < 3; ++k)
          interfaceIndices.push_back(index(i + k));
    } else if (valid) {
      for (uint32_t i = 0; i + 2 < indexCount; ++i) {
        const uint32_t a = index(i), b = index(i + 1), c = index(i + 2);
        if (a != b && b != c && a != c)
          interfaceIndices.insert(interfaceIndices.end(), {a, b, c});
      }
    }
    vertexBuffer->Unlock();
    indexBuffer->Unlock();
    for (size_t i = firstOut; valid && i < interfaceIndices.size(); ++i)
      valid = interfaceIndices[i] < vertexCount;
    if (!valid || interfaceIndices.size() == firstOut) {
      interfaceVertices.resize(firstVertex);
      interfaceIndices.resize(firstOut);
      ++interfaceSkipped;
      return;
    }
    // The engine's blend factors, as Vulkan's.
    auto factor = [](uint32_t d3d) -> uint32_t {
      switch (d3d) {
      case D3DBLEND_ZERO: return 0;
      case D3DBLEND_ONE: return 1;
      case D3DBLEND_SRCCOLOR: return 2;
      case D3DBLEND_INVSRCCOLOR: return 3;
      case D3DBLEND_DESTCOLOR: return 4;
      case D3DBLEND_INVDESTCOLOR: return 5;
      case D3DBLEND_SRCALPHA: return 6;
      case D3DBLEND_INVSRCALPHA: return 7;
      case D3DBLEND_DESTALPHA: return 8;
      case D3DBLEND_INVDESTALPHA: return 9;
      default: return 1;
      }
    };
    const bool blend = at<uint32_t>(kAlphaBlendEnable) != 0;
    const uint32_t source = blend ? factor(at<uint32_t>(kSourceBlend)) : 1,
                   destination = blend ? factor(at<uint32_t>(kDestinationBlend)) : 0;
    UICommand command = {};
    command.texture = texture;
    command.indexCount = uint32_t(interfaceIndices.size() - firstOut);
    command.indexOffset = uint32_t(firstOut);
    command.vertexOffset = int32_t(firstVertex);
    command.flags = 0x8 | 0x10 | (source << 8) | (destination << 12); // linear, custom blend
    interfaceCommands.push_back(command);
    ++interfaceDraws;

    const uint64_t kind = mix(mix(reinterpret_cast<uintptr_t>(vertexShader), reinterpret_cast<uintptr_t>(pixelShader)),
                              uint64_t(int64_t(parameter[0] * 8) * 64 + int64_t(parameter[1] * 8) * 8 +
                                       int64_t(parameter[2] * 8)) ^ (source << 20) ^ (destination << 24));
    if (interfaceLogged.size() < 60 && interfaceLogged.insert(kind).second) {
      const UIVertex &v = interfaceVertices[firstVertex];
      log("interface draw: %s shader, g_param %.2f %.2f %.2f, colour %.2f %.2f %.2f %.2f, texture rate %.2f %.2f %.2f"
          " %.2f, add rate %.2f %.2f %.2f %.2f, blend %u (%u, %u), %u vertices, first at %.1f %.1f of %.0fx%.0f",
          shader.text ? "text" : "quad", parameter[0], parameter[1], parameter[2], colour[0], colour[1], colour[2],
          colour[3], textureRate[0], textureRate[1], textureRate[2], textureRate[3], addRate[0], addRate[1], addRate[2],
          addRate[3], unsigned(blend), at<uint32_t>(kSourceBlend), at<uint32_t>(kDestinationBlend), vertexCount, v.x, v.y,
          width, height);
    }
  }

  // Effects (particles, trails, slashes): the engine's effect renderer draws
  // them from three places. They are replayed with their own shaders over the
  // frame, tested against the scene's depth where the runtime has one (a
  // path-traced frame); in raster they also show through what should hide them.
  bool replayEffects = true;
  unsigned effectDraws = 0, effectSkipped = 0;
  unsigned offscreenEffects = 0, compositeDraws = 0;

  bool effectCaller(uint32_t caller) {
    // The effect system's code: its draw classes (strips, chains, shells) and its renderer.
    const uint32_t address = caller - uint32_t(reinterpret_cast<uintptr_t>(base)) + 0x400000;
    return (address >= 0xEA0000 && address < 0xEF0000) || (address >= 0xF40000 && address < 0xF60000);
  }
  void captureEffect(int type, int count) {
    const Layout *layout = currentLayout();
    const auto *indexObject = at<const uint32_t *>(kCurrentIndices);
    if (!layout || !indexObject || !readable(indexObject, 0x20) ||
        (type != D3DPT_TRIANGLELIST && type != D3DPT_TRIANGLESTRIP))
      return;
    const DrawTarget target = currentTarget(true);
    if (!target.known) {
      ++effectSkipped;
      return;
    }
    offscreenEffects += target.handle != 0;
    const uint32_t indexCount =
        type == D3DPT_TRIANGLELIST ? (count >= 0 ? uint32_t(count) * 3 : indexObject[6])
                                   : (count >= 0 ? uint32_t(count) + 2 : indexObject[6]);
    replayIsEffect = true;
    replayPrimitives(*layout, type, indexCount, kHostDrawDepthTest, false, true, &target) ? ++effectDraws
                                                                                          : ++effectSkipped;
    replayIsEffect = false;
  }

  // A draw from outside the effect system that puts an off-screen target the
  // effects were drawn into this frame onto the picture (low-resolution particles laid over the
  // scene): replayed too, sampling the host's copy.
  std::unordered_map<const void *, std::vector<int>> shaderSamplers;
  bool compositeDraw(int type, uint32_t count, bool indexed) {
    const auto *pending = at<const uint32_t *>(kPendingShader);
    if (offscreenTargets.empty() || !replayEffects || !pending || !readable(pending, 0x1c) || !pending[6])
      return false;
    auto *pixelShader = reinterpret_cast<IDirect3DPixelShader9 *>(uintptr_t(pending[6]));
    auto found = shaderSamplers.find(pixelShader);
    if (found == shaderSamplers.end()) {
      std::vector<int> list;
      forEachConstant(pixelShader, [&](const char *, int set, int index, int registers) {
        for (int n = index; set == 3 && n < index + std::max(registers, 1) && n < 16; ++n)
          list.push_back(n);
      });
      found = shaderSamplers.emplace(pixelShader, std::move(list)).first;
    }
    bool samples = false;
    const auto &stages = at<void *[32]>(kTextureStages);
    for (int n : found->second)
      if (IDirect3DBaseTexture9 *texture = engineTexture(stages[n * 2]))
        samples |= offscreenCopy(texture) != 0;
    if (!samples)
      return false;
    // Only onto the picture itself. A draw that takes such a target into
    // another off-screen target is a step of the game's own post-processing
    // (the bloom chain reads the effect buffers too): following it would replay
    // pieces of that chain against inputs we do not have.
    const Layout *layout = currentLayout();
    const DrawTarget target = currentTarget(false);
    replayIsEffect = true;
    const bool done = layout && target.known && !target.handle &&
                      replayPrimitives(*layout, type, count, 0, true, indexed, &target);
    replayIsEffect = false;
    if (!done)
      return false;
    ++compositeDraws;
    return true;
  }

  // The engine's two draws without an index buffer (trails, slashes and other
  // strips; some interface pieces): `vertices` in order from the current
  // vertex buffers' start.
  constexpr uint32_t kDrawVertices = 0xB9DF60;    // (type, primitive count)
  constexpr uint32_t kDrawVerticesAll = 0xB9DFB0; // (type): every vertex of the buffer
  int (__cdecl *originalDrawVertices)(int, int) = nullptr;
  int (__cdecl *originalDrawVerticesAll)(int) = nullptr;
  unsigned plainEffectDraws = 0, plainInterfaceDraws = 0, plainOtherDraws = 0;

  void verticesDrawn(int type, int count, uint32_t caller) {
    if (state != kRunning)
      return;
    EnterCriticalSection(&captureLock);
    replayCaller = caller;
    const auto *vertexObject = at<const uint32_t *>(kCurrentStreams);
    uint32_t vertices = 0;
    if (count >= 0)
      vertices = type == D3DPT_TRIANGLELIST ? uint32_t(count) * 3 : uint32_t(count) + 2;
    else if (vertexObject && readable(vertexObject, 0x20))
      vertices = vertexObject[7];
    const Layout *layout = currentLayout();
    const auto *pending = at<const uint32_t *>(kPendingShader);
    if (layout && vertices >= 3 && pending && readable(pending, 0x1c) && pending[6]) {
      if (effectCaller(caller)) {
        const DrawTarget target = replayEffects ? currentTarget(true) : DrawTarget();
        replayIsEffect = true;
        if (target.known && replayPrimitives(*layout, type, vertices, kHostDrawDepthTest, false, false, &target)) {
          ++plainEffectDraws;
          offscreenEffects += target.handle != 0;
        }
        replayIsEffect = false;
      } else {
        // An interface draw if its pixel shader samples the interface's sampler.
        auto *pixelShader = reinterpret_cast<IDirect3DPixelShader9 *>(uintptr_t(pending[6]));
        auto sampler = interfaceSamplers.find(pixelShader);
        if (sampler == interfaceSamplers.end()) {
          int found = -1;
          forEachConstant(pixelShader, [&](const char *name, int set, int index, int) {
            if (set == 3 && !std::strcmp(name, "g_Sampler0"))
              found = index;
          });
          sampler = interfaceSamplers.emplace(pixelShader, found).first;
        }
        const DrawTarget target = sampler->second == 13 ? currentTarget(true, true) : DrawTarget();
        if (sampler->second == 13 && replayInterfaceDraws && target.known &&
            replayPrimitives(*layout, type, vertices, 0, true, false, &target))
          ++plainInterfaceDraws;
        else if (sampler->second != 13 && compositeDraw(type, vertices, false))
          ;
        else
          ++plainOtherDraws;
      }
    }
    LeaveCriticalSection(&captureLock);
  }
  int __cdecl drawVerticesHook(int type, int count) {
    verticesDrawn(type, count, uint32_t(reinterpret_cast<uintptr_t>(_ReturnAddress())));
    return originalDrawVertices(type, count);
  }
  int __cdecl drawVerticesAllHook(int type) {
    verticesDrawn(type, -1, uint32_t(reinterpret_cast<uintptr_t>(_ReturnAddress())));
    return originalDrawVerticesAll(type);
  }

  void primitivesDrawn(int type, int count, uint32_t caller) {
    if (state != kRunning)
      return;
    EnterCriticalSection(&captureLock);
    replayCaller = caller;
    if (effectCaller(caller)) {
      if (replayEffects)
        captureEffect(type, count);
    } else {
      const auto *indexObject = at<const uint32_t *>(kCurrentIndices);
      const uint32_t indexCount = !indexObject || !readable(indexObject, 0x20) ? 0
                                  : type == D3DPT_TRIANGLELIST ? (count >= 0 ? uint32_t(count) * 3 : indexObject[6])
                                                               : (count >= 0 ? uint32_t(count) + 2 : indexObject[6]);
      if (!indexCount || !compositeDraw(type, indexCount, true))
        captureInterface(type, count);
    }
    LeaveCriticalSection(&captureLock);
  }

  int __cdecl drawPrimitivesHook(int type, int count) {
    primitivesDrawn(type, count, uint32_t(reinterpret_cast<uintptr_t>(_ReturnAddress())));
    return originalDrawPrimitives(type, count);
  }
  int __cdecl drawPrimitivesAllHook(int type) {
    primitivesDrawn(type, -1, uint32_t(reinterpret_cast<uintptr_t>(_ReturnAddress())));
    return originalDrawPrimitivesAll(type);
  }

  void logChains() {
    EnterCriticalSection(&chainLock);
    std::vector<std::pair<unsigned, Chain>> sorted;
    for (const auto &[chain, count] : chains)
      sorted.push_back({count, chain});
    chains.clear();
    LeaveCriticalSection(&chainLock);
    std::sort(sorted.begin(), sorted.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
    log("  primitive draws since the last report, by call chain:");
    for (size_t i = 0; i < sorted.size() && i < 40; ++i) {
      const Chain &c = sorted[i].second;
      log("    %6u x thread %u: %08x < %08x < %08x < %08x < %08x", sorted[i].first, unsigned(c.thread), c.address[0],
          c.address[1], c.address[2], c.address[3], c.address[4]);
    }
    batchHookCalls = batchHookOtherThread = 0;
  }

  // The engine's callers keep their draw item in esi across the call.
  __declspec(naked) void drawBatchesThunk() {
    __asm {
      mov dword ptr [drawItem], esi
      jmp drawBatchesHook
    }
  }

  bool startBridge() {
    wchar_t host[MAX_PATH], remix[MAX_PATH];
    _snwprintf(host, MAX_PATH, L"%ls\\mgrr_host.exe", folder);
    wchar_t fallback[MAX_PATH];
    _snwprintf(fallback, MAX_PATH, L"%ls\\openremix\\remix.dll", folder);
    setting(L"RemixDll", fallback, remix, MAX_PATH);
    wchar_t windowMode[16];
    setting(L"Window", L"transient", windowMode, 16);
    char error[256];
    const HWND window = at<HWND>(kOsWindow);
    log("starting host %ls with %ls, game window %p", host, remix, static_cast<void *>(window));
    if (!client.start(host, remix, window, windowMode, error, sizeof error)) {
      log("bridge start failed: %s", error);
      return false;
    }
    return true;
  }

  // Once the host is up: settings that hold all session.
  void hostReady() {
    wchar_t backend[32];
    setting(L"Backend", L"raster", backend, 32);
    char narrow[32];
    WideCharToMultiByte(CP_UTF8, 0, backend, -1, narrow, sizeof narrow, nullptr, nullptr);
    client.config("rtx.native.backend", narrow);
    wchar_t interval[16];
    setting(L"ScreenshotFrames", L"0", interval, 16);
    screenshotInterval = wcstoul(interval, nullptr, 10);
    wchar_t number[32];
    setting(L"InterfaceShaders", L"1", number, 32);
    replayInterfaceDraws = number[0] != L'0';
    setting(L"Effects", L"1", number, 32);
    replayEffects = number[0] != L'0';
    setting(L"EffectBisect", L"0", number, 32);
    effectBisect = number[0] != L'0';
    setting(L"SkipGameDraws", L"1", number, 32);
    skipGameDraws = number[0] != L'0';
    setting(L"SkyEmission", L"1", number, 32);
    skyEmission = float(_wtof(number));
    setting(L"SkyAlbedo", L"1", number, 32);
    skyAlbedo = float(_wtof(number));
    setting(L"SunScale", L"4", number, 32);
    sunScale = float(_wtof(number));
    setting(L"PointLightScale", L"20", number, 32);
    pointScale = float(_wtof(number));
    setting(L"SkyScale", L"1", number, 32);
    for (float &channel : skyRadiance)
      channel *= float(_wtof(number));
    log("bridge running, backend %s", narrow);
  }

  // Meshes and textures the game stopped drawing with (unloaded, or long out of
  // view). A texture object's address may be reused for another texture later.
  void releaseStaleMeshes() {
    for (auto it = replayTextures.begin(); it != replayTextures.end();) {
      if (frameNumber > it->second.lastFrame + 1800) {
        if (it->second.held)
          it->first->Release();
        it = replayTextures.erase(it);
      } else {
        ++it;
      }
    }
    for (auto it = interfaceTextures.begin(); it != interfaceTextures.end();) {
      if (frameNumber > it->second.lastFrame + 1800) {
        if (it->second.id)
          client.destroyUITexture(it->second.id);
        it = interfaceTextures.erase(it);
      } else {
        ++it;
      }
    }
    for (auto it = placements.begin(); it != placements.end();)
      it = frameNumber > it->second.second + 600 ? placements.erase(it) : std::next(it);
    for (auto it = textures.begin(); it != textures.end();) {
      if (frameNumber > it->second.lastFrame + 1800) {
        if (it->second.hash)
          client.destroyTexture(it->second.hash);
        if (it->second.held)
          it->first.first->Release();
        it = textures.erase(it);
      } else {
        ++it;
      }
    }
    for (auto it = meshes.begin(); it != meshes.end();) {
      if (frameNumber - it->second.lastFrame > 1800) {
        if (it->second.hash)
          client.destroyMesh(it->second.hash);
        it = meshes.erase(it);
      } else {
        ++it;
      }
    }
  }

  void frame() {
    renderThread = GetCurrentThreadId();
    if (state == kIdle)
      state = startBridge() ? kStarting : kFailed;
    if (state == kStarting) {
      char error[256];
      const auto status = client.poll(error, sizeof error);
      if (status == Client::kStopped) {
        log("%s", error);
        state = kFailed;
      } else if (status == Client::kReady) {
        hostReady();
        state = kRunning;
      }
    }
    if (state != kRunning)
      return;
    if (!client.running()) {
      log("the host went away; rendering stops");
      state = kFailed;
      return;
    }
    // The frame's camera: the perspective projection most draws used.
    uint64_t chosen = 0;
    const FrameCamera *chosenCamera = nullptr;
    for (const auto &[hash, camera] : frameCameras) {
      // c7 is the projection's fourth column: (0, 0, -1, 0) for the engine's
      // right-handed perspective projections.
      const float *last = camera.registers + 28;
      const bool perspective = std::fabs(last[0]) < 1e-4f && std::fabs(last[1]) < 1e-4f &&
                               std::fabs(std::fabs(last[2]) - 1) < 1e-4f && std::fabs(last[3]) < 1e-4f;
      if (perspective && (!chosenCamera || camera.draws > chosenCamera->draws)) {
        chosen = hash;
        chosenCamera = &camera;
      }
    }
    if (frameNumber % 600 == 0) {
      log("frame %u: %u draws with %u cameras, %u meshes, %u textures sent, %u unreadable batches, %u host errors",
          frameNumber, unsigned(frameDraws.size()), unsigned(frameCameras.size()), unsigned(meshes.size()),
          texturesSent, skippedBatches,
          unsigned(client.header()->commandErrors.load()));
      for (const auto &[hash, camera] : frameCameras) {
        const float *r = camera.registers;
        log("  camera%s %u draws; view c0 %.3f %.3f %.3f %.3f c1 %.3f %.3f %.3f %.3f c2 %.3f %.3f %.3f %.3f; proj %.3f %.3f"
            " c6 %.4f %.4f c7 %.1f %.1f %.1f %.1f",
            hash == chosen ? " (chosen)" : "", camera.draws, r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8],
            r[9], r[10], r[11], r[16], r[21], r[26], r[27], r[28], r[29], r[30], r[31]);
      }
      log("  materials with a colour map: %u, without: %u", engineMaterials, fallbackMaterials);
      log("  interface draws since the last report: %u taken, %u skipped; %u replayed with the game's shaders, %u of"
          " them sampling a render target",
          interfaceDraws, interfaceSkipped, replayed, replayedTargets);
      replayed = replayedTargets = 0;
      log("  effect draws since the last report: %u replayed, %u skipped; without an index buffer: %u effect, %u"
          " interface, %u other (post-processing and the like, not replayed)",
          effectDraws, effectSkipped, plainEffectDraws, plainInterfaceDraws, plainOtherDraws);
      log("  effect draws into off-screen targets: %u (%u targets known); draws putting those targets on screen: %u;"
          " raster lighting effects left out: %u",
          offscreenEffects, unsigned(offscreenTargets.size()), compositeDraws, unwantedDraws);
      unwantedDraws = 0;
      effectDraws = effectSkipped = plainEffectDraws = plainInterfaceDraws = plainOtherDraws = offscreenEffects =
          compositeDraws = 0;
      interfaceDraws = interfaceSkipped = 0;
      log("  sky dome draws since the last report: %u (%u geometries taken for sky); largest batch radius %.0f,"
          " largest centred on the camera %.0f",
          skyDraws, unsigned(skyGeometry.size()), largestBatch, largestAroundCamera);
      skyDraws = 0;
      largestBatch = largestAroundCamera = 0;
      if (chosenCamera)
        log("  lights: sun %d (towards %.2f %.2f %.2f in view space, colour %.2f %.2f %.2f), %u point lights",
            int(chosenCamera->sun), chosenCamera->sunDirection[0], chosenCamera->sunDirection[1],
            chosenCamera->sunDirection[2], chosenCamera->sunColour[0], chosenCamera->sunColour[1],
            chosenCamera->sunColour[2], unsigned(chosenCamera->points.size()));
      engineMaterials = fallbackMaterials = 0;
      for (const auto &[address, count] : callers)
        log("  batch draws from %08x: %u", unsigned(address - reinterpret_cast<uintptr_t>(base) + 0x400000), count);
    }
    callers.clear();
    if (chosenCamera) {
      // Register k holds column k of the row-vector matrix.
      CameraCmd cmd = {};
      for (int row = 0; row < 4; ++row)
        for (int column = 0; column < 4; ++column) {
          cmd.view[row * 4 + column] = chosenCamera->registers[column * 4 + row];
          cmd.projection[row * 4 + column] = chosenCamera->registers[16 + column * 4 + row];
        }
      std::memcpy(cmd.sky, skyRadiance, sizeof cmd.sky);
      client.camera(cmd);
      sendLights(*chosenCamera);
      for (size_t i = 0; i < frameDraws.size(); ++i)
        if (frameDrawCameras[i] == chosen)
          client.draw(frameDraws[i], frameDraws[i].boneCount ? frameBones.data() + frameDrawBones[i] : nullptr);
    }
    readableRegions.clear();
    {
      UICmd ui = {};
      ui.displayWidth = std::max(1u, client.header()->drawableWidth.load());
      ui.displayHeight = std::max(1u, client.header()->drawableHeight.load());
      ui.vertexCount = uint32_t(interfaceVertices.size());
      ui.indexCount = uint32_t(interfaceIndices.size());
      ui.commandCount = uint32_t(interfaceCommands.size());
      client.ui(ui, interfaceVertices.data(), interfaceIndices.data(), interfaceCommands.data());
      interfaceVertices.clear();
      interfaceIndices.clear();
      interfaceCommands.clear();
    }
    frameCameras.clear();
    frameDrawCameras.clear();
    frameDrawBones.clear();
    frameBones.clear();
    frameDraws.clear();
    drawnThisFrame.clear();
    if (frameNumber % 300 == 299)
      releaseStaleMeshes();
    if (screenshotInterval && frameNumber % screenshotInterval == screenshotInterval - 1) {
      char path[MAX_PATH * 3], name[32];
      WideCharToMultiByte(CP_UTF8, 0, folder, -1, path, sizeof path - 32, nullptr, nullptr);
      std::snprintf(name, sizeof name, "\\shot_%u.png", (frameNumber / screenshotInterval) % 8);
      std::strcat(path, name);
      DeleteFileA(path);
      client.screenshot(path);
    }
    if (effectBisect && !bisectShaders.empty() && frameNumber % kBisectFrames == kBisectFrames * 2 / 3) {
      const size_t slot = (frameNumber / kBisectFrames) % bisectShaders.size();
      char path[MAX_PATH * 3], name[128];
      WideCharToMultiByte(CP_UTF8, 0, folder, -1, path, sizeof path - 128, nullptr, nullptr);
      std::snprintf(name, sizeof name, "\\bisect_%02u_%.80s.png", unsigned(slot), bisectShaders[slot].second);
      std::strcat(path, name);
      DeleteFileA(path);
      client.screenshot(path);
    }
    ++frameNumber;
    client.present();
  }

  void __cdecl presentHook() {
    EnterCriticalSection(&captureLock);
    frame();
    LeaveCriticalSection(&captureLock);
    originalPresentCallee();
  }

  bool patch(uint8_t *where, const void *bytes, size_t count) {
    DWORD protection;
    if (!VirtualProtect(where, count, PAGE_EXECUTE_READWRITE, &protection))
      return false;
    std::memcpy(where, bytes, count);
    VirtualProtect(where, count, protection, &protection);
    FlushInstructionCache(GetCurrentProcess(), where, count);
    return true;
  }

  // Redirects a function to `detour`. `prologue` is the function's first whole
  // instructions (5 to 16 bytes, position independent), which move to a
  // trampoline that is returned as the way to call the original.
  void *hookFunction(uint8_t *function, const uint8_t *prologue, size_t count, const void *detour) {
    if (std::memcmp(function, prologue, count) != 0)
      return nullptr;
    auto *trampoline =
        static_cast<uint8_t *>(VirtualAlloc(nullptr, count + 5, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!trampoline)
      return nullptr;
    std::memcpy(trampoline, prologue, count);
    trampoline[count] = 0xE9;
    const int32_t back = int32_t(function + count - (trampoline + count + 5));
    std::memcpy(trampoline + count + 1, &back, 4);
    uint8_t jump[16];
    std::memset(jump, 0x90, sizeof jump);
    jump[0] = 0xE9;
    const int32_t forward = int32_t(static_cast<const uint8_t *>(detour) - (function + 5));
    std::memcpy(jump + 1, &forward, 4);
    return patch(function, jump, count) ? trampoline : nullptr;
  }

  bool install() {
    base = reinterpret_cast<uint8_t *>(GetModuleHandleW(nullptr));
    const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
    const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
    uint8_t *site = base + kPresentCallSite;
    int32_t relative;
    std::memcpy(&relative, site + 1, 4);
    if (nt->FileHeader.TimeDateStamp != kLinkTime || site[0] != 0xE8 ||
        site + 5 + relative != base + kPresentCallee) {
      log("unsupported executable (link time %08lx); nothing hooked", nt->FileHeader.TimeDateStamp);
      return false;
    }
    // sub esp,0x18; push ebp; mov ebp,ecx
    static const uint8_t drawPrologue[] = {0x83, 0xEC, 0x18, 0x55, 0x8B, 0xE9};
    originalDrawBatches = reinterpret_cast<decltype(originalDrawBatches)>(hookFunction(
        base + kDrawBatches, drawPrologue, sizeof drawPrologue, reinterpret_cast<void *>(&drawBatchesThunk)));
    if (!originalDrawBatches) {
      log("the batch draw function is not as expected; nothing hooked");
      return false;
    }
    InitializeCriticalSection(&chainLock);
    InitializeCriticalSection(&captureLock);
    // sub esp,0x18; mov eax,[current index buffer]
    uint8_t primitivePrologue[8] = {0x83, 0xEC, 0x18, 0xA1};
    const uint32_t indicesAddress = uint32_t(reinterpret_cast<uintptr_t>(base)) + kCurrentIndices;
    std::memcpy(primitivePrologue + 4, &indicesAddress, 4);
    originalDrawPrimitives = reinterpret_cast<decltype(originalDrawPrimitives)>(
        hookFunction(base + kDrawPrimitives, primitivePrologue, sizeof primitivePrologue,
                     reinterpret_cast<void *>(&drawPrimitivesHook)));
    originalDrawPrimitivesAll = reinterpret_cast<decltype(originalDrawPrimitivesAll)>(
        hookFunction(base + kDrawPrimitivesAll, primitivePrologue, sizeof primitivePrologue,
                     reinterpret_cast<void *>(&drawPrimitivesAllHook)));
    // push esi; mov esi,[esp+0xc]; test esi,esi
    static const uint8_t verticesPrologue[] = {0x56, 0x8B, 0x74, 0x24, 0x0C, 0x85, 0xF6};
    originalDrawVertices = reinterpret_cast<decltype(originalDrawVertices)>(hookFunction(
        base + kDrawVertices, verticesPrologue, sizeof verticesPrologue, reinterpret_cast<void *>(&drawVerticesHook)));
    // mov eax,[the current vertex buffer]
    uint8_t allPrologue[5] = {0xA1};
    const uint32_t streamsAddress = uint32_t(reinterpret_cast<uintptr_t>(base)) + kCurrentStreams;
    std::memcpy(allPrologue + 1, &streamsAddress, 4);
    originalDrawVerticesAll = reinterpret_cast<decltype(originalDrawVerticesAll)>(hookFunction(
        base + kDrawVerticesAll, allPrologue, sizeof allPrologue, reinterpret_cast<void *>(&drawVerticesAllHook)));
    if (!originalDrawVertices || !originalDrawVerticesAll)
      log("a non-indexed draw function is not as expected; it is not hooked");
    if (!originalDrawPrimitives || !originalDrawPrimitivesAll)
      log("a primitive draw function is not as expected; it is not hooked");
    // Camera culling off: the engine tests each model against the camera's
    // frustum and stores the result in the model (+0x470: nonzero, outside the
    // main view). Right after the tests it reads that byte; storing zero there
    // instead makes every loaded model part of every frame, as a path tracer
    // needs for shadows and reflections of what is behind the camera. Meshes the
    // game hides by other means (their own visibility flags) stay hidden.
    wchar_t culling[8];
    setting(L"NoCulling", L"1", culling, 8);
    if (culling[0] != L'0') {
      static const uint8_t test[] = {0x80, 0xBE, 0x70, 0x04, 0x00, 0x00, 0x00, 0x5D, 0x74, 0x22};
      // mov byte ptr [esi+0x470],0; pop ebp; jmp (to "not culled")
      static const uint8_t store[] = {0xC6, 0x86, 0x70, 0x04, 0x00, 0x00, 0x00, 0x5D, 0xEB, 0x22};
      uint8_t *where = base + 0x613582;
      if (std::memcmp(where, test, sizeof test) == 0 && patch(where, store, sizeof store))
        log("camera culling of models is off");
      else
        log("the model culling code is not as expected; culling stays on");
    }
    originalPresentCallee = reinterpret_cast<void (__cdecl *)()>(base + kPresentCallee);
    const int32_t patched = int32_t(reinterpret_cast<uint8_t *>(&presentHook) - (site + 5));
    if (!patch(site + 1, &patched, 4))
      return false;
    log("hooks installed");
    return true;
  }

} // namespace

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    DisableThreadLibraryCalls(instance);
    GetModuleFileNameW(instance, folder, MAX_PATH);
    if (wchar_t *dot = wcsrchr(folder, L'.'))
      *dot = 0;
    wchar_t logPath[MAX_PATH];
    _snwprintf(logPath, MAX_PATH, L"%ls\\MGRRemix.log", folder);
    logFile = _wfopen(logPath, L"w");
    wchar_t enabled[8];
    setting(L"Enabled", L"1", enabled, 8);
    if (enabled[0] == L'0')
      log("disabled in MGRRemix.ini");
    else
      install();
  }
  return TRUE;
}

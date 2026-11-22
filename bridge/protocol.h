// Shared-memory protocol between the 32-bit game-side client and the 64-bit
// OpenRemix host. Everything here is plain data with fixed-width fields and no
// pointers, so both sides see the same layout.
#pragma once

#include <atomic>
#include <cstdint>

namespace mgrr {

  constexpr uint32_t kMagic = 0x5252474d; // "MGRR"
  constexpr uint32_t kVersion = 12;
  constexpr uint32_t kRingBytes = 64u << 20; // power of two
  constexpr uint32_t kHeaderBytes = 4096;

  enum HostState : uint32_t {
    kHostStarting = 0,
    kHostReady = 1,
    kHostFailed = 2,
    kHostExited = 3,
  };

  // First page of the mapping; the ring's bytes follow it.
  struct SharedHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t ringBytes;
    uint32_t reserved;
    // Byte counts since startup; the ring offset is the count modulo ringBytes.
    alignas(64) std::atomic<uint64_t> writePos; // client
    alignas(64) std::atomic<uint64_t> readPos;  // host
    alignas(64) std::atomic<uint32_t> hostState;
    std::atomic<uint32_t> hostError; // remixapi_ErrorCode of the failing call
    std::atomic<uint64_t> framesPresented;
    std::atomic<uint32_t> drawableWidth;
    std::atomic<uint32_t> drawableHeight;
    std::atomic<uint32_t> closeRequested;
    std::atomic<uint32_t> commandErrors; // commands the runtime rejected
  };
  static_assert(sizeof(SharedHeader) <= kHeaderBytes);
  static_assert(sizeof(std::atomic<uint64_t>) == 8 && sizeof(std::atomic<uint32_t>) == 4);

  enum Command : uint16_t {
    kCmdPad = 0, // filler up to the end of the ring
    kCmdConfig,
    kCmdTexture,
    kCmdDestroyTexture,
    kCmdMaterial,
    kCmdDestroyMaterial,
    kCmdMesh,
    kCmdDestroyMesh,
    kCmdCamera,
    kCmdDraw,
    kCmdPresent,
    kCmdShutdown,
    kCmdLight,
    kCmdUITexture,
    kCmdDestroyUITexture,
    kCmdUI,
    kCmdHostShader,
    kCmdHostTexture,
    kCmdHostDraw,
    kCmdScreenshot, // payload: null-terminated absolute path; saves the next presented frame
  };

  // Every record starts with this and is a multiple of 8 bytes long.
  struct RecordHeader {
    uint32_t bytes; // whole record, header included
    uint16_t command;
    uint16_t reserved;
  };

  // Followed by key and value, each null terminated.
  struct ConfigCmd {
    uint32_t keyBytes;
    uint32_t valueBytes;
  };

  // Followed by dataBytes of pixel data, all mips in order.
  struct TextureCmd {
    uint64_t hash;
    uint32_t width;
    uint32_t height;
    uint32_t mipLevels;
    uint32_t format; // remixapi_Format
    uint64_t dataBytes;
  };

  struct HashCmd {
    uint64_t hash;
  };

  // Texture fields are hashes of textures sent earlier; zero is none.
  struct MaterialCmd {
    uint64_t hash;
    uint64_t albedoTexture;
    uint64_t normalTexture;
    uint64_t roughnessTexture;
    uint64_t metallicTexture;
    uint64_t emissiveTexture;
    float albedo[3];
    float opacity;
    float roughness;
    float metallic;
    float emissive[3];
    float emissiveIntensity;
    uint32_t alphaTestType; // D3DCMPFUNC - 1; 7 is always
    uint32_t alphaReference;
    uint32_t blended; // drawn blended over what is behind it, as its draws say (DrawCmd::blend)
    uint32_t reserved;
  };

  // The same 64 bytes as remixapi_HardcodedVertex.
  struct Vertex {
    float position[3];
    float normal[3];
    float texcoord[2];
    uint32_t color;
    uint32_t pad[7];
  };
  static_assert(sizeof(Vertex) == 64);

  // Followed by surfaceCount SurfaceHeaders, each with its vertices, then its
  // indices (padded to 8 bytes), then, with bonesPerVertex nonzero, that many
  // float weights per vertex and that many uint32 bone indices per vertex.
  struct MeshCmd {
    uint64_t hash;
    uint32_t surfaceCount;
    uint32_t reserved;
  };
  struct SurfaceHeader {
    uint64_t material;
    uint32_t vertexCount;
    uint32_t indexCount;
    uint32_t bonesPerVertex;
    uint32_t reserved;
  };

  // Row-vector matrices as Direct3D stores them.
  struct CameraCmd {
    float view[16];
    float projection[16];
    float sky[3]; // radiance of the environment where rays leave the scene
    uint32_t reserved;
  };

  // A light for this frame; one that stops being sent goes away.
  enum LightType : uint32_t {
    kLightDistant = 0, // vector: the direction it shines in; size: angular diameter in degrees
    kLightSphere = 1,  // vector: its position; size: its radius
  };
  struct LightCmd {
    uint64_t hash;
    uint32_t type;
    float vector[3];
    float radiance[3];
    float size;
  };

  enum DrawFlags : uint32_t {
    kDrawDoubleSided = 1,
    // A backdrop (the sky dome): the camera sees it, but it casts no shadow
    // and stops no light, so the sun and sky still reach what it surrounds.
    kDrawCameraOnly = 2,
    kDrawNoDepthWrite = 4, // a blended draw that leaves the depth buffer alone
  };
  // DrawCmd::blend: zero, or kBlendEnabled with the D3DBLEND source factor in
  // bits 8-11, the destination factor in bits 12-15 and the D3DBLENDOP in 16-19;
  // an alpha test with it has its D3DCMPFUNC in bits 20-23 (zero: none) and its
  // reference in bits 24-31.
  constexpr uint32_t kBlendEnabled = 1;
  struct DrawCmd {
    uint64_t mesh;
    uint64_t instanceId;
    float transform[12]; // 3x4, column-vector convention: row i is [r r r t]
    uint32_t classification; // remixapi_InstanceClassEXT
    uint32_t flags;
    uint32_t boneCount; // followed by this many 3x4 bone transforms
    uint32_t blend;
  };

  // A texture for the interface: width * height BGRA8 pixels follow.
  struct UITextureCmd {
    uint64_t id; // nonzero; zero is the runtime's plain white
    uint32_t width;
    uint32_t height;
  };

  // The frame's interface (HUD, menus), drawn over the finished image in the
  // order given. Followed by vertexCount UIVertex, indexCount uint32 and
  // commandCount UICommand. Sent every frame; an empty one clears it.
  struct UIVertex {
    float x, y, z; // pixels of the display size below, from its top left
    float u, v;
    uint32_t color; // RGBA8, red in the low byte
  };
  struct UICommand {
    uint64_t texture;
    uint32_t indexCount;
    uint32_t indexOffset;
    int32_t vertexOffset;
    uint32_t flags; // REMIXAPI_UI_* draw flags
  };
  struct UICmd {
    uint32_t displayWidth;
    uint32_t displayHeight;
    uint32_t vertexCount;
    uint32_t indexCount;
    uint32_t commandCount;
    uint32_t reserved;
  };

  // ---- The game's own shaders, replayed by the runtime (host passes) ----

  // A Direct3D 9 vertex or pixel shader: its bytecode follows (bytes long). The
  // host compiles it to SPIR-V and registers it.
  struct HostShaderCmd {
    uint64_t id;
    uint32_t bytes;
    uint32_t reserved;
  };

  // A texture such a shader samples: width * height BGRA8 pixels follow.
  struct HostTextureCmd {
    uint64_t handle; // nonzero, below 0xffffffff00000000
    uint32_t width;
    uint32_t height;
  };

  // One draw with the game's shaders onto the frame, in submission order,
  // after the frame is composed and before the interface layer. Followed by:
  // attributeCount HostAttribute, samplerCount HostSampler, vertexConstants
  // then pixelConstants float4 registers (from c0), each stream's vertices
  // (vertexBytes, padded to 8) and indexCount uint32 indices.
  struct HostAttribute { // an element of the vertex declaration
    uint8_t usage;       // D3DDECLUSAGE
    uint8_t usageIndex;
    uint8_t type;        // D3DDECLTYPE
    uint8_t stream;      // 0..3
    uint32_t offset;
  };
  enum HostSamplerFlags : uint32_t {
    kHostSamplerVertexStage = 1,
    kHostSamplerLinear = 2,
    kHostSamplerClampU = 4, // otherwise repeat
    kHostSamplerClampV = 8,
    kHostSamplerCube = 16,
    kHostSamplerFrame = 32, // samples the frame as composed so far, not a texture
    // The game's scene depth texture: the host gives the scene's depth, encoded
    // by the draw's depthDecode, where it has one; else the target named.
    kHostSamplerSceneDepth = 64,
  };
  struct HostSampler {
    uint64_t target; // a HostTextureCmd handle
    uint32_t sampler; // the shader's sampler register
    uint32_t flags;
  };
  enum HostDrawFlags : uint32_t {
    // The draw is in the world: tested against the scene's depth where the
    // runtime has one to give (a path-traced frame); drawn untested otherwise.
    kHostDrawDepthTest = 1,
  };
  struct HostDrawCmd {
    uint64_t vertexShader;
    uint64_t pixelShader;
    uint32_t vertexBytes[4]; // per vertex stream; zero: the stream is not used
    uint32_t vertexStride[4];
    uint32_t indexCount;
    uint32_t strip; // 0: triangle list, 1: triangle strip
    uint32_t attributeCount;
    uint32_t samplerCount;
    uint32_t vertexConstants; // registers sent
    uint32_t pixelConstants;
    uint32_t blendEnable;
    uint32_t sourceBlend; // D3DBLEND
    uint32_t destinationBlend;
    uint32_t blendOperation; // D3DBLENDOP
    uint32_t alphaFunction;  // D3DCMPFUNC; 0: no alpha test
    uint32_t alphaReference;
    uint32_t flags; // HostDrawFlags
    uint32_t colorWriteMask; // red 1, green 2, blue 4, alpha 8
    // The scissor rectangle (x, y, width, height; width 0: none), in pixels of
    // the target, whose size follows. For the frame the host scales it to its
    // own frame's size.
    int32_t scissor[4];
    uint32_t targetWidth;
    uint32_t targetHeight;
    // Where the draw goes: 0, the frame; otherwise an off-screen target of the
    // host's of that size (made on first use, cleared before the first draw
    // into it each frame), which later draws sample by this handle.
    uint64_t target;
    // For kHostSamplerSceneDepth: the shader takes a sampled value v as the
    // distance v * depthDecode[1] + depthDecode[0] from the camera.
    float depthDecode[2];
  };

  // Object names for one session; %08x is the game process id.
  constexpr const char *kMappingName = "Local\\mgrr-%08x-ring";
  constexpr const char *kDataEventName = "Local\\mgrr-%08x-data";
  constexpr const char *kSpaceEventName = "Local\\mgrr-%08x-space";

} // namespace mgrr

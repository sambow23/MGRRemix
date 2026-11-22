// 32-bit test of the bridge without the game: a Cornell box sent through the
// ring to the 64-bit host.
//
// usage: bridge_test.exe HOST_EXE REMIX_DLL [FRAMES] [SCREENSHOT] [BACKEND]
//   BACKEND is raster (default) or pathtrace. A sixth argument (transient, child or
//   popup) makes the test open a window of its own, as the game has, for the host
//   to cover in that mode.
#include "../client/bridge_client.h"

#include <windows.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using namespace mgrr;

namespace {
  struct Vec3 {
    float x, y, z;
  };
  struct Geometry {
    std::vector<Vertex> vertices;
    std::vector<uint32_t> indices;
    void quad(Vec3 a, Vec3 b, Vec3 c, Vec3 d) {
      const Vec3 u = {b.x - a.x, b.y - a.y, b.z - a.z}, v = {c.x - a.x, c.y - a.y, c.z - a.z};
      Vec3 n = {u.y * v.z - u.z * v.y, u.z * v.x - u.x * v.z, u.x * v.y - u.y * v.x};
      const float length = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
      const auto base = uint32_t(vertices.size());
      for (Vec3 p : {a, b, c, d}) {
        Vertex vertex = {};
        vertex.position[0] = p.x, vertex.position[1] = p.y, vertex.position[2] = p.z;
        vertex.normal[0] = n.x / length, vertex.normal[1] = n.y / length, vertex.normal[2] = n.z / length;
        vertex.color = 0xffffffff;
        const size_t corner = vertices.size() - base;
        vertex.texcoord[0] = corner == 1 || corner == 2 ? 2.f : 0.f;
        vertex.texcoord[1] = corner >= 2 ? 2.f : 0.f;
        vertices.push_back(vertex);
      }
      for (uint32_t i : {0u, 1u, 2u, 0u, 2u, 3u})
        indices.push_back(base + i);
    }
    void block(Vec3 c, float w, float h) {
      const Vec3 p[8] = {{c.x - w, c.y, c.z - w},     {c.x + w, c.y, c.z - w},     {c.x + w, c.y, c.z + w},
                         {c.x - w, c.y, c.z + w},     {c.x - w, c.y + h, c.z - w}, {c.x + w, c.y + h, c.z - w},
                         {c.x + w, c.y + h, c.z + w}, {c.x - w, c.y + h, c.z + w}};
      quad(p[4], p[5], p[6], p[7]);
      quad(p[0], p[1], p[5], p[4]);
      quad(p[1], p[2], p[6], p[5]);
      quad(p[2], p[3], p[7], p[6]);
      quad(p[3], p[0], p[4], p[7]);
    }
  };

  MaterialCmd material(uint64_t hash, Vec3 albedo, float emission = 0) {
    MaterialCmd m = {};
    m.blended = std::getenv("MGRR_BLEND") != nullptr; // the draws say which are blended
    m.hash = hash;
    m.albedo[0] = albedo.x, m.albedo[1] = albedo.y, m.albedo[2] = albedo.z;
    m.opacity = 1;
    m.roughness = 1;
    m.alphaTestType = 7;
    m.emissive[0] = 1, m.emissive[1] = .85f, m.emissive[2] = .63f;
    m.emissiveIntensity = emission;
    return m;
  }
} // namespace

int wmain(int argc, wchar_t **argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: bridge_test HOST_EXE REMIX_DLL [FRAMES] [SCREENSHOT]\n");
    return 2;
  }
  const unsigned frames = argc > 3 ? wcstoul(argv[3], nullptr, 10) : 300;
  char screenshot[MAX_PATH] = "";
  if (argc > 4)
    WideCharToMultiByte(CP_UTF8, 0, argv[4], -1, screenshot, sizeof screenshot, nullptr, nullptr);

  char backend[32] = "raster";
  if (argc > 5)
    WideCharToMultiByte(CP_UTF8, 0, argv[5], -1, backend, sizeof backend, nullptr, nullptr);

  HWND window = nullptr;
  if (argc > 6) {
    WNDCLASSW cls = {};
    cls.lpfnWndProc = DefWindowProcW;
    cls.hInstance = GetModuleHandleW(nullptr);
    cls.lpszClassName = L"bridge-test";
    RegisterClassW(&cls);
    window = CreateWindowExW(0, cls.lpszClassName, L"bridge test (game window)", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100,
                             100, 960, 540, nullptr, nullptr, cls.hInstance, nullptr);
  }
  // The game pumps its messages once a frame.
  auto pump = [] {
    MSG message;
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
      DispatchMessageW(&message);
  };

  // MGRR_SHADERS: a folder with the game's uibaseshader.vso/.pso, to test host passes.
  const char *shaderFolder = std::getenv("MGRR_SHADERS");

  Client client;
  char error[256];
  if (!client.start(argv[1], argv[2], window, argc > 6 ? argv[6] : L"transient", error, sizeof error)) {
    std::fprintf(stderr, "bridge start failed: %s\n", error);
    return 1;
  }
  for (Client::Status status; (status = client.poll(error, sizeof error)) != Client::kReady; Sleep(10), pump())
    if (status == Client::kStopped) {
      std::fprintf(stderr, "bridge start failed: %s\n", error);
      return 1;
    }
  std::printf("host ready\n");
  client.config("rtx.native.backend", backend);
  client.config("rtx.native.pathtrace.accumulate", "1");
  client.config("rtx.native.pathtrace.bounces", "4");
  client.config("rtx.native.pathtrace.emissiveLights", "1");
  client.config("rtx.native.pathtrace.overrideLight", "0");

  // A BGRA checkerboard and a BC1 block texture, to exercise texture upload.
  {
    uint8_t pixels[8 * 8 * 4];
    for (int i = 0; i < 64; ++i) {
      const uint8_t v = ((i % 8) / 2 + (i / 8) / 2) % 2 ? 230 : 60;
      pixels[i * 4] = pixels[i * 4 + 1] = pixels[i * 4 + 2] = v;
      pixels[i * 4 + 3] = 255;
    }
    TextureCmd texture = {};
    texture.hash = 0xe0, texture.width = texture.height = 8, texture.mipLevels = 1, texture.format = 50;
    texture.dataBytes = sizeof pixels;
    client.texture(texture, pixels);
    // 8x8 BC1 with mips 4x4, 2x2, 1x1: 4 + 1 + 1 + 1 blocks of solid colours.
    uint8_t blocks[7 * 8] = {};
    for (int b = 0; b < 7; ++b)
      blocks[b * 8] = uint8_t(0x1f << (b % 3)), blocks[b * 8 + 1] = uint8_t(b * 0x20), blocks[b * 8 + 2] = blocks[b * 8],
                 blocks[b * 8 + 3] = blocks[b * 8 + 1];
    texture.hash = 0xe1, texture.mipLevels = 4, texture.format = 132, texture.dataBytes = sizeof blocks;
    client.texture(texture, blocks);
  }
  MaterialCmd checker = material(0xc0, {1, 1, 1});
  checker.albedoTexture = 0xe0;
  client.material(checker);
  MaterialCmd blocky = material(0xc4, {1, 1, 1});
  blocky.albedoTexture = 0xe1;
  client.material(blocky);
  client.material(material(0xc1, {.63f, .065f, .05f}));
  client.material(material(0xc2, {.14f, .45f, .091f}));
  client.material(material(0xc3, {.78f, .78f, .78f}, 15));
  Geometry walls, left, right, blocks, panel;
  walls.quad({-1, -1, 0}, {1, -1, 0}, {1, -1, 2}, {-1, -1, 2});
  walls.quad({-1, 1, 2}, {1, 1, 2}, {1, 1, 0}, {-1, 1, 0});
  walls.quad({-1, -1, 2}, {1, -1, 2}, {1, 1, 2}, {-1, 1, 2});
  left.quad({-1, -1, 0}, {-1, -1, 2}, {-1, 1, 2}, {-1, 1, 0});
  right.quad({1, -1, 2}, {1, -1, 0}, {1, 1, 0}, {1, 1, 2});
  blocks.block({-.33f, -1, 1.3f}, .3f, 1.2f);
  blocks.block({.35f, -1, .65f}, .3f, .6f);
  panel.quad({-.25f, .995f, .75f}, {.25f, .995f, .75f}, {.25f, .995f, 1.25f}, {-.25f, .995f, 1.25f});
  const struct {
    uint64_t hash, material;
    const Geometry &geometry;
  } meshes[] = {{0xd0, 0xc0, walls}, {0xd1, 0xc1, left}, {0xd2, 0xc2, right}, {0xd3, 0xc4, blocks}, {0xd4, 0xc3, panel}};
  for (const auto &m : meshes) {
    const Surface surface = {m.material, m.geometry.vertices.data(), uint32_t(m.geometry.vertices.size()),
                             m.geometry.indices.data(), uint32_t(m.geometry.indices.size())};
    client.mesh(m.hash, &surface, 1);
  }
  // A skinned strip: its lower vertices follow bone 0, its upper ones bone 1.
  {
    Geometry strip;
    strip.quad({-.9f, -.2f, .3f}, {-.5f, -.2f, .3f}, {-.5f, .6f, .3f}, {-.9f, .6f, .3f});
    const float weights[16] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
    const uint32_t bones[16] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
    Surface surface = {0xc1, strip.vertices.data(), 4, strip.indices.data(), 6};
    surface.bonesPerVertex = 4;
    surface.weights = weights;
    surface.bones = bones;
    client.mesh(0xd5, &surface, 1);
  }
  // Something bigger than one lap of the ring, to exercise wrapping and the
  // writer waiting for space: 40 x 3 MB meshes that are never drawn.
  {
    std::vector<Vertex> big(48000);
    std::vector<uint32_t> bigIndices(48000);
    for (uint32_t i = 0; i < 48000; ++i) {
      big[i].position[0] = float(i % 3), big[i].position[1] = float(i % 5), big[i].position[2] = 100 + float(i % 7);
      bigIndices[i] = i;
    }
    for (uint64_t i = 0; i < 40; ++i) {
      const Surface surface = {0xc0, big.data(), 48000, bigIndices.data(), 48000};
      client.mesh(0x1000 + i, &surface, 1);
      client.destroyMesh(0x1000 + i);
    }
  }

  // Direct3D row-vector matrices: camera at z -2.75 looking down +z.
  const float fovY = 40 * 3.14159265f / 180, nearZ = .05f, farZ = 100;
  // A screenshot is of a frame presented after it is asked for, and is written
  // once that frame completes: the same frames go on until the file is there.
  auto more = [&](unsigned frame) {
    return frame < frames ||
           (screenshot[0] && frame < frames + 300 && GetFileAttributesA(screenshot) == INVALID_FILE_ATTRIBUTES);
  };
  for (unsigned frame = 0; more(frame) && client.running(); ++frame) {
    pump();
    const SharedHeader *shared = client.header();
    if (shared->closeRequested.load())
      break;
    const float width = float(shared->drawableWidth.load()), height = float(shared->drawableHeight.load());
    const float aspect = height > 0 ? width / height : 16.f / 9;
    CameraCmd camera = {};
    camera.view[0] = camera.view[5] = camera.view[10] = camera.view[15] = 1;
    camera.view[14] = 2.75f;
    const float y = 1 / std::tan(fovY / 2);
    camera.projection[0] = y / aspect;
    camera.projection[5] = y;
    camera.projection[10] = farZ / (farZ - nearZ);
    camera.projection[11] = 1;
    camera.projection[14] = -nearZ * camera.projection[10];
    camera.sky[0] = camera.sky[1] = camera.sky[2] = .2f;
    client.camera(camera);
    {
      LightCmd sun = {};
      sun.hash = 0xf0, sun.type = kLightDistant, sun.size = .6f;
      sun.vector[0] = .3f, sun.vector[1] = -.9f, sun.vector[2] = .3f;
      sun.radiance[0] = sun.radiance[1] = sun.radiance[2] = 3;
      client.light(sun);
      LightCmd lamp = {};
      lamp.hash = 0xf1, lamp.type = kLightSphere, lamp.size = .1f;
      lamp.vector[1] = .5f, lamp.vector[2] = 1 + .3f * float(frame % 60) / 60; // moves: rebuilt as it goes
      lamp.radiance[0] = 20, lamp.radiance[1] = 10, lamp.radiance[2] = 5;
      client.light(lamp);
    }
    for (const auto &m : meshes) {
      DrawCmd draw = {};
      draw.mesh = m.hash;
      draw.instanceId = m.hash;
      draw.transform[0] = draw.transform[5] = draw.transform[10] = 1;
      draw.flags = kDrawDoubleSided;
      client.draw(draw);
    }
    {
      // Bone 1 leans the strip's top to the right.
      DrawCmd draw = {};
      draw.mesh = 0xd5;
      draw.instanceId = 0xd5;
      draw.transform[0] = draw.transform[5] = draw.transform[10] = 1;
      draw.flags = kDrawDoubleSided;
      draw.boneCount = 2;
      if (const char *blend = std::getenv("MGRR_BLEND")) // the strip blended: "add", or alpha
        draw.blend = kBlendEnabled | 5 << 8 | (blend[0] == 'a' ? 2 : 6) << 12 | 1 << 16, draw.flags |= kDrawNoDepthWrite;
      const float bones[24] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 1, 0, 0, .6f, 0, 1, 0, 0, 0, 0, 1, 0};
      client.draw(draw, bones);
    }
    {
      // Interface: a textured quad top left and a translucent plain one beside it.
      if (frame == 0) {
        uint8_t pixels[4 * 4 * 4];
        for (int i = 0; i < 16; ++i) {
          const bool lit = (i % 4 + i / 4) % 2;
          pixels[i * 4] = 40, pixels[i * 4 + 1] = lit ? 220 : 90, pixels[i * 4 + 2] = lit ? 255 : 60;
          pixels[i * 4 + 3] = 255;
        }
        UITextureCmd texture = {0x99, 4, 4};
        client.uiTexture(texture, pixels);
      }
      const UIVertex vertices[8] = {{20, 20, 0, 0, 0, 0xffffffff},   {220, 20, 0, 1, 0, 0xffffffff},
                                    {220, 120, 0, 1, 1, 0xffffffff}, {20, 120, 0, 0, 1, 0xffffffff},
                                    {240, 20, 0, 0, 0, 0x80ff8000},  {440, 20, 0, 0, 0, 0x80ff8000},
                                    {440, 120, 0, 0, 0, 0x80ff8000}, {240, 120, 0, 0, 0, 0x80ff8000}};
      const uint32_t indices[12] = {0, 1, 2, 0, 2, 3, 0, 1, 2, 0, 2, 3};
      const UICommand commands[2] = {{0x99, 6, 0, 0, 0}, {0, 6, 6, 4, 0x10 | (6 << 8) | (7 << 12)}};
      UICmd ui = {uint32_t(width > 0 ? width : 1280), uint32_t(height > 0 ? height : 720), 8, 12, 2, 0};
      client.ui(ui, vertices, indices, commands);
    }
    if (shaderFolder) {
      // The game's own interface shader (uibaseshader), replayed by the runtime:
      // a quad in the middle of a 1280x720 canvas.
      if (frame == 0) {
        const std::string family = std::getenv("MGRR_SHADER") ? std::getenv("MGRR_SHADER") : "uibaseshader";
        for (const auto &[id, extension] : {std::pair<uint64_t, const char *>{0x501, ".vso"}, {0x502, ".pso"}}) {
          const std::string name = family + extension;
          std::ifstream file(std::string(shaderFolder) + "\\" + name, std::ios::binary);
          const std::vector<char> code((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
          std::printf("%s: %u bytes\n", name.c_str(), unsigned(code.size()));
          client.hostShader(id, code.data(), uint32_t(code.size()));
        }
        uint8_t pixels[8 * 8 * 4];
        for (int i = 0; i < 64; ++i) {
          const bool lit = (i % 8 / 2 + i / 8 / 2) % 2;
          pixels[i * 4] = lit ? 255 : 30, pixels[i * 4 + 1] = lit ? 160 : 30, pixels[i * 4 + 2] = 30;
          pixels[i * 4 + 3] = 255;
        }
        client.hostTexture({0x510, 8, 8}, pixels);
        const uint8_t white[4] = {255, 255, 255, 255};
        client.hostTexture({0x511, 1, 1}, white);
      }
      const float corners[4][2] = {{440, 260}, {840, 260}, {440, 460}, {840, 460}};
      float vertices[4][12] = {};
      for (int i = 0; i < 4; ++i) {
        vertices[i][0] = corners[i][0], vertices[i][1] = corners[i][1];
        vertices[i][3] = std::getenv("MGRR_SHADER") ? 1.f : 0.f; // uibaseshader: w picks the world matrix
        vertices[i][4] = float(i % 2), vertices[i][5] = float(i / 2);
        vertices[i][8] = vertices[i][9] = vertices[i][10] = 1, vertices[i][11] = .85f;
      }
      const uint32_t indices[6] = {0, 1, 2, 2, 1, 3};
      const HostAttribute attributes[3] = {{0, 0, 3, 0, 0}, {5, 0, 3, 0, 16}, {10, 0, 3, 0, 32}};
      const HostSampler samplers[2] = {{0x510, 13, 0}, {0x511, 14, kHostSamplerClampU | kHostSamplerClampV}};
      std::vector<float> constants(256 * 4, 0.f);
      auto set = [&](int index, float x, float y, float z, float w) {
        constants[index * 4] = x, constants[index * 4 + 1] = y, constants[index * 4 + 2] = z, constants[index * 4 + 3] = w;
      };
      set(54, 2.f / 1280, 0, 0, -1), set(55, 0, -2.f / 720, 0, 1), set(56, 0, 0, 1, 0), set(57, 0, 0, 0, 1);
      set(58, 1, 0, 0, 0), set(59, 0, 1, 0, 0), set(60, 0, 0, 1, 0);
      set(218, 1, 1, 1, 1), set(221, 1, 1, 1, 1), set(223, 1, 0, 0, 0), set(224, 1, 0, 0, 0);
      // The font shader's: a 4x4 world matrix, then g_Color, g_param and g_ZSortOffset.
      set(61, 0, 0, 0, 1), set(62, 1, 1, 1, 1), set(65, 1, 0, 0, 0), set(66, 1, 0, 0, 0);
      HostDrawCmd draw = {};
      draw.vertexShader = 0x501, draw.pixelShader = 0x502;
      draw.vertexBytes[0] = sizeof vertices, draw.vertexStride[0] = 48, draw.indexCount = 6;
      draw.attributeCount = 3, draw.samplerCount = 2, draw.vertexConstants = 256;
      draw.colorWriteMask = 0xf;
      // Scissored to its right three quarters, as the game clips its minimap.
      draw.scissor[0] = 540, draw.scissor[1] = 0, draw.scissor[2] = 740, draw.scissor[3] = 720;
      draw.targetWidth = 1280, draw.targetHeight = 720;
      draw.blendEnable = 1, draw.sourceBlend = 5, draw.destinationBlend = 6, draw.blendOperation = 1;
      if (const char *depth = std::getenv("MGRR_DEPTH")) {
        // Tested against the scene's depth, at this depth-buffer value.
        draw.flags = kHostDrawDepthTest;
        for (auto &vertex : vertices)
          vertex[2] = float(std::atof(depth));
      }
      HostSampler depthSamplers[2] = {samplers[0], samplers[1]};
      if (const char *soft = std::getenv("MGRR_SOFT")) {
        // Its texture: the scene's depth as a soft particle reads it, in units of this many scene units.
        depthSamplers[0].flags = kHostSamplerSceneDepth | kHostSamplerClampU | kHostSamplerClampV;
        draw.depthDecode[0] = 0, draw.depthDecode[1] = float(std::atof(soft));
      }
      const void *const streams[4] = {vertices, nullptr, nullptr, nullptr};
      if (std::getenv("MGRR_OFFSCREEN")) {
        // The same quad into an off-screen target first, then that target on
        // the frame through the quad: a quad within the quad.
        HostDrawCmd inner = draw;
        inner.target = 0x700, inner.targetWidth = 320, inner.targetHeight = 180;
        inner.scissor[2] = 0;
        inner.blendEnable = 0;
        client.hostDraw(inner, attributes, samplers, constants.data(), nullptr, streams, indices);
        const HostSampler outer[2] = {{0x700, 13, kHostSamplerLinear | kHostSamplerClampU | kHostSamplerClampV},
                                      {0x511, 14, kHostSamplerClampU | kHostSamplerClampV}};
        draw.scissor[2] = 0;
        client.hostDraw(draw, attributes, outer, constants.data(), nullptr, streams, indices);
      } else {
        client.hostDraw(draw, attributes, depthSamplers, constants.data(), nullptr, streams, indices);
      }
    }
    if (screenshot[0] && frame + 1 == frames)
      client.screenshot(screenshot);
    client.present();
  }
  const SharedHeader *shared = client.header();
  // The host may still be one frame behind.
  for (unsigned waited = 0; waited < 200 && shared->framesPresented.load() < frames; ++waited)
    Sleep(10);
  const unsigned presented = unsigned(shared->framesPresented.load()), errors = shared->commandErrors.load();
  const bool alive = client.running();
  std::printf("presented %u frames, %u command errors, host %s, drawable %ux%u\n", presented, errors,
              alive ? "alive" : "DEAD", unsigned(shared->drawableWidth.load()), unsigned(shared->drawableHeight.load()));
  client.stop();
  return alive && !errors && presented >= frames ? 0 : 1;
}

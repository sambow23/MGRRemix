// 64-bit host: owns OpenRemix and the output window, and replays the commands
// the 32-bit game writes into the shared ring.
//
// usage: mgrr_host.exe GAME_PID GAME_HWND REMIX_DLL [WINDOW_MODE]
//   GAME_HWND 0 gives the host an ordinary window of its own; otherwise the
//   output window covers that window's client area and never takes focus.
//   WINDOW_MODE says how it is tied to the game's window:
//     transient (default): a top-level window owned by the game's, which the
//       window manager keeps just above it (under Wine: a managed window).
//     child: a child window inside the game's window.
//     popup: an unmanaged popup; under Wine it sits above every window.
#include "../bridge/protocol.h"
#include "host_passes.h"

#include <remix/remix_c.h>
#include <remix/remix_native_ext.h>

#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <vector>

using namespace mgrr;

namespace {

  remixapi_Interface api = {};
  SharedHeader *shared = nullptr;
  FILE *logFile = nullptr;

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

  // A runtime call failed for one command: count it, log the first few.
  void check(remixapi_ErrorCode code, const char *what, uint64_t hash = 0) {
    if (!code)
      return;
    if (shared->commandErrors.fetch_add(1) < 50)
      log("%s failed: 0x%x (hash %016llx)", what, unsigned(code), static_cast<unsigned long long>(hash));
  }

  std::unordered_map<uint64_t, remixapi_TextureHandle> textures;
  std::unordered_map<uint64_t, remixapi_MaterialHandle> materials;
  std::unordered_map<uint64_t, remixapi_MeshHandle> meshes;

  HWND gameWindow = nullptr;
  HWND outputWindow = nullptr;
  enum { kTransient, kChild, kPopup } windowMode = kTransient;
  bool closeRequested = false;
  // The runtime's settings panel is open: the output window then takes the
  // keyboard and mouse; otherwise it leaves them to the game.
  bool panelOpen = false;

  void giveFocusToGame() {
    if (gameWindow && GetForegroundWindow() != gameWindow)
      SetForegroundWindow(gameWindow);
  }

  LRESULT CALLBACK windowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_CLOSE:
      closeRequested = true;
      return 0;
    case WM_MOUSEACTIVATE:
      if (gameWindow && !panelOpen) {
        // A click on the picture is a click on the game.
        giveFocusToGame();
        return MA_NOACTIVATE;
      }
      break;
    case WM_ACTIVATE:
      if (gameWindow && !panelOpen && LOWORD(wparam) != WA_INACTIVE) {
        // The window manager activated us anyway (Wine hands the window to it).
        giveFocusToGame();
        return 0;
      }
      break;
    }
    return DefWindowProcW(window, message, wparam, lparam);
  }

  bool gameClientRect(RECT &rect) {
    POINT origin = {0, 0};
    if (!GetClientRect(gameWindow, &rect))
      return false;
    // A child is placed in its parent's client coordinates.
    if (windowMode != kChild) {
      if (!ClientToScreen(gameWindow, &origin))
        return false;
      OffsetRect(&rect, origin.x, origin.y);
    }
    return rect.right > rect.left && rect.bottom > rect.top;
  }

  bool createWindow() {
    WNDCLASSW cls = {};
    cls.lpfnWndProc = windowProc;
    cls.hInstance = GetModuleHandleW(nullptr);
    cls.lpszClassName = L"mgrr-output";
    cls.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)); // IDC_ARROW
    if (!RegisterClassW(&cls))
      return false;
    if (gameWindow) {
      RECT rect = {0, 0, 1280, 720};
      gameClientRect(rect);
      // WS_SYSMENU on a popup is what makes Wine hand the window to the window
      // manager, as a transient of its owner, instead of drawing it over everything.
      const DWORD style = windowMode == kChild ? WS_CHILD : windowMode == kPopup ? WS_POPUP : WS_POPUP | WS_SYSMENU;
      outputWindow = CreateWindowExW(WS_EX_NOACTIVATE, cls.lpszClassName, L"MGR OpenRemix", style, rect.left,
                                     rect.top, rect.right - rect.left, rect.bottom - rect.top, gameWindow, nullptr,
                                     cls.hInstance, nullptr);
      if (outputWindow)
        ShowWindow(outputWindow, SW_SHOWNOACTIVATE);
    } else {
      RECT rect = {0, 0, 1280, 720};
      AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
      outputWindow = CreateWindowExW(0, cls.lpszClassName, L"MGR OpenRemix", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                                     CW_USEDEFAULT, rect.right - rect.left, rect.bottom - rect.top, nullptr, nullptr,
                                     cls.hInstance, nullptr);
      if (outputWindow)
        ShowWindow(outputWindow, SW_SHOW);
    }
    return outputWindow != nullptr;
  }

  // Alt+X opens and closes the runtime's settings panel. The runtime handles
  // the shortcut itself while its window has the keyboard; while the game has
  // it, the keys are watched here.
  void setPanel(bool open) {
    panelOpen = open;
    LONG_PTR style = GetWindowLongPtrW(outputWindow, GWL_EXSTYLE);
    style = open ? style & ~LONG_PTR(WS_EX_NOACTIVATE) : style | WS_EX_NOACTIVATE;
    SetWindowLongPtrW(outputWindow, GWL_EXSTYLE, style);
    if (open) {
      SetForegroundWindow(outputWindow);
      SetFocus(outputWindow);
    } else {
      giveFocusToGame();
    }
  }
  void pollPanel() {
    if (!gameWindow || !api.GetUIState)
      return;
    static bool wasDown = false;
    const bool down = (GetAsyncKeyState(VK_MENU) & 0x8000) && (GetAsyncKeyState('X') & 0x8000);
    const bool pressed = down && !wasDown;
    wasDown = down;
    const bool shown = api.GetUIState() != REMIXAPI_UI_STATE_NONE;
    if (pressed && GetForegroundWindow() == gameWindow) {
      api.SetUIState(shown ? REMIXAPI_UI_STATE_NONE : REMIXAPI_UI_STATE_ADVANCED);
      setPanel(!shown);
    } else if (shown != panelOpen) {
      setPanel(shown); // the runtime opened or closed it itself
    }
  }

  // Our window's messages, and keeping it over the game's client area.
  void pumpWindow() {
    pollPanel();
    MSG message;
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&message);
      DispatchMessageW(&message);
    }
    if (!gameWindow)
      return;
    RECT want, have;
    bool placed = GetWindowRect(outputWindow, &have);
    if (placed && windowMode == kChild) {
      POINT corner = {have.left, have.top};
      placed = ScreenToClient(gameWindow, &corner);
      OffsetRect(&have, corner.x - have.left, corner.y - have.top);
    }
    if (gameClientRect(want) && placed && !EqualRect(&want, &have))
      SetWindowPos(outputWindow, nullptr, want.left, want.top, want.right - want.left, want.bottom - want.top,
                   SWP_NOACTIVATE | SWP_NOZORDER);
    if (windowMode == kChild)
      return; // shown and hidden with its parent
    const bool visible = IsWindowVisible(gameWindow) && !IsIconic(gameWindow);
    if (visible != bool(IsWindowVisible(outputWindow)))
      ShowWindow(outputWindow, visible ? SW_SHOWNOACTIVATE : SW_HIDE);
  }

  // "0x<hash>" names a texture created through the API.
  const wchar_t *texturePath(uint64_t hash, wchar_t (&buffer)[20]) {
    if (!hash || !textures.count(hash))
      return nullptr;
    _snwprintf(buffer, 20, L"0x%llx", static_cast<unsigned long long>(hash));
    return buffer;
  }

  void createTexture(const TextureCmd &cmd) {
    if (auto it = textures.find(cmd.hash); it != textures.end()) {
      api.DestroyTexture(it->second);
      textures.erase(it);
    }
    remixapi_TextureInfo info = {};
    info.sType = REMIXAPI_STRUCT_TYPE_TEXTURE_INFO;
    info.hash = cmd.hash;
    info.width = cmd.width;
    info.height = cmd.height;
    info.depth = 1;
    info.mipLevels = cmd.mipLevels;
    info.format = remixapi_Format(cmd.format);
    info.data = &cmd + 1;
    info.dataSize = cmd.dataBytes;
    remixapi_TextureHandle handle = nullptr;
    check(api.CreateTexture(&info, &handle), "CreateTexture", cmd.hash);
    if (handle)
      textures[cmd.hash] = handle;
  }

  void createMaterial(const MaterialCmd &cmd) {
    if (auto it = materials.find(cmd.hash); it != materials.end()) {
      api.DestroyMaterial(it->second);
      materials.erase(it);
    }
    wchar_t albedo[20], normal[20], roughness[20], metallic[20], emissive[20];
    remixapi_MaterialInfoOpaqueEXT opaque = {};
    opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    opaque.roughnessTexture = texturePath(cmd.roughnessTexture, roughness);
    opaque.metallicTexture = texturePath(cmd.metallicTexture, metallic);
    opaque.albedoConstant = {cmd.albedo[0], cmd.albedo[1], cmd.albedo[2]};
    opaque.opacityConstant = cmd.opacity;
    opaque.roughnessConstant = cmd.roughness;
    opaque.metallicConstant = cmd.metallic;
    opaque.alphaTestType = int(cmd.alphaTestType);
    opaque.alphaReferenceValue = uint8_t(cmd.alphaReference);
    opaque.useDrawCallAlphaState = cmd.blended != 0;
    remixapi_MaterialInfo info = {};
    info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    info.pNext = &opaque;
    info.hash = cmd.hash;
    info.albedoTexture = texturePath(cmd.albedoTexture, albedo);
    info.normalTexture = texturePath(cmd.normalTexture, normal);
    info.emissiveTexture = texturePath(cmd.emissiveTexture, emissive);
    info.emissiveIntensity = cmd.emissiveIntensity;
    info.emissiveColorConstant = {cmd.emissive[0], cmd.emissive[1], cmd.emissive[2]};
    info.filterMode = 1; // linear
    info.wrapModeU = info.wrapModeV = 1; // repeat
    remixapi_MaterialHandle handle = nullptr;
    check(api.CreateMaterial(&info, &handle), "CreateMaterial", cmd.hash);
    if (handle)
      materials[cmd.hash] = handle;
  }

  void createMesh(const MeshCmd &cmd) {
    if (auto it = meshes.find(cmd.hash); it != meshes.end()) {
      api.DestroyMesh(it->second);
      meshes.erase(it);
    }
    std::vector<remixapi_MeshInfoSurfaceTriangles> surfaces(cmd.surfaceCount);
    const auto *in = reinterpret_cast<const uint8_t *>(&cmd + 1);
    for (auto &surface : surfaces) {
      SurfaceHeader header;
      std::memcpy(&header, in, sizeof header);
      in += sizeof header;
      surface = {};
      surface.vertices_values = reinterpret_cast<const remixapi_HardcodedVertex *>(in);
      surface.vertices_count = header.vertexCount;
      in += size_t(header.vertexCount) * sizeof(Vertex);
      surface.indices_values = reinterpret_cast<const uint32_t *>(in);
      surface.indices_count = header.indexCount;
      in += (size_t(header.indexCount) * sizeof(uint32_t) + 7) & ~size_t(7);
      if (header.bonesPerVertex) {
        const size_t count = size_t(header.vertexCount) * header.bonesPerVertex;
        surface.skinning_hasvalue = true;
        surface.skinning_value.bonesPerVertex = header.bonesPerVertex;
        surface.skinning_value.blendWeights_values = reinterpret_cast<const float *>(in);
        surface.skinning_value.blendWeights_count = uint32_t(count);
        surface.skinning_value.blendIndices_values = reinterpret_cast<const uint32_t *>(in + count * 4);
        surface.skinning_value.blendIndices_count = uint32_t(count);
        in += count * 8;
      }
      if (auto it = materials.find(header.material); it != materials.end())
        surface.material = it->second;
    }
    remixapi_MeshInfo info = {};
    info.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
    info.hash = cmd.hash;
    info.surfaces_values = surfaces.data();
    info.surfaces_count = cmd.surfaceCount;
    remixapi_MeshHandle handle = nullptr;
    check(api.CreateMeshBatched(&info, &handle), "CreateMesh", cmd.hash);
    if (handle)
      meshes[cmd.hash] = handle;
  }

  void setCamera(const CameraCmd &cmd) {
    remixapi_CameraInfo info = {};
    info.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO;
    info.type = REMIXAPI_CAMERA_TYPE_WORLD;
    std::memcpy(info.view, cmd.view, sizeof info.view);
    std::memcpy(info.projection, cmd.projection, sizeof info.projection);
    remixapi_CameraEnvironmentEXT environment = {};
    environment.sType = REMIXAPI_STRUCT_TYPE_CAMERA_ENVIRONMENT_EXT;
    environment.enabled = cmd.sky[0] > 0 || cmd.sky[1] > 0 || cmd.sky[2] > 0;
    environment.radiance = {cmd.sky[0], cmd.sky[1], cmd.sky[2]};
    info.pNext = &environment;
    check(api.SetupCamera(&info), "SetupCamera");
    host_passes::projection(cmd.projection);
  }

  // Lights live while the game keeps sending them.
  struct Light {
    remixapi_LightHandle handle = nullptr;
    LightCmd definition = {};
    uint64_t lastFrame = 0;
  };
  std::unordered_map<uint64_t, Light> lights;
  uint64_t hostFrame = 0;

  void drawLight(const LightCmd &cmd) {
    Light &light = lights[cmd.hash];
    if (!light.handle || std::memcmp(&light.definition, &cmd, sizeof cmd) != 0) {
      if (light.handle)
        api.DestroyLight(light.handle);
      light.handle = nullptr;
      light.definition = cmd;
      remixapi_LightInfoDistantEXT distant = {};
      remixapi_LightInfoSphereEXT sphere = {};
      remixapi_LightInfo info = {};
      info.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO;
      info.hash = cmd.hash;
      info.radiance = {cmd.radiance[0], cmd.radiance[1], cmd.radiance[2]};
      if (cmd.type == kLightDistant) {
        distant.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_DISTANT_EXT;
        distant.direction = {cmd.vector[0], cmd.vector[1], cmd.vector[2]};
        distant.angularDiameterDegrees = cmd.size;
        distant.volumetricRadianceScale = 1;
        info.pNext = &distant;
      } else {
        sphere.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_SPHERE_EXT;
        sphere.position = {cmd.vector[0], cmd.vector[1], cmd.vector[2]};
        sphere.radius = cmd.size;
        sphere.volumetricRadianceScale = 1;
        info.pNext = &sphere;
      }
      check(api.CreateLight(&info, &light.handle), "CreateLight", cmd.hash);
    }
    light.lastFrame = hostFrame;
    if (light.handle)
      check(api.DrawLightInstance(light.handle), "DrawLightInstance", cmd.hash);
  }

  void submitUI(const UICmd &cmd) {
    static_assert(sizeof(UIVertex) == sizeof(remixapi_UIVertex) && sizeof(UICommand) == sizeof(remixapi_UIDrawCommand));
    const auto *vertices = reinterpret_cast<const remixapi_UIVertex *>(&cmd + 1);
    const auto *indices = reinterpret_cast<const uint32_t *>(vertices + cmd.vertexCount);
    const auto *commands = reinterpret_cast<const remixapi_UIDrawCommand *>(indices + cmd.indexCount);
    remixapi_UIDrawList list = {};
    list.sType = REMIXAPI_STRUCT_TYPE_UI_DRAW_LIST;
    list.displayWidth = cmd.displayWidth;
    list.displayHeight = cmd.displayHeight;
    list.pVertices = vertices;
    list.vertexCount = cmd.vertexCount;
    list.pIndices = indices;
    list.indexCount = cmd.indexCount;
    list.pCommands = commands;
    list.commandCount = cmd.commandCount;
    check(api.SubmitUIDrawList(cmd.commandCount ? &list : nullptr), "SubmitUIDrawList");
  }

  uint32_t blendedDraws = 0; // this frame, so far
  void draw(const DrawCmd &cmd) {
    auto it = meshes.find(cmd.mesh);
    if (it == meshes.end()) {
      check(REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "Draw of an unknown mesh", cmd.mesh);
      return;
    }
    remixapi_InstanceIdentityEXT identity = {};
    identity.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_IDENTITY_EXT;
    identity.instanceId = cmd.instanceId;
    identity.classification = cmd.classification;
    identity.rasterVisible = true;
    remixapi_InstanceInfoBoneTransformsEXT bones = {};
    if (cmd.boneCount) {
      bones.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BONE_TRANSFORMS_EXT;
      bones.boneTransforms_values = reinterpret_cast<const remixapi_Transform *>(&cmd + 1);
      bones.boneTransforms_count = cmd.boneCount;
      identity.pNext = &bones;
    }
    remixapi_InstanceInfoCameraOnlyEXT cameraOnly = {};
    if (cmd.flags & kDrawCameraOnly) {
      cameraOnly.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_CAMERA_ONLY_EXT;
      cameraOnly.pNext = identity.pNext;
      identity.pNext = &cameraOnly;
    }
    // A blended draw: the game's blend factors (D3DBLEND to Vulkan's), tested
    // against the scene's depth and, as the game has it, not written to it.
    remixapi_InstanceInfoBlendEXT blend = {};
    remixapi_InstanceRasterStateEXT raster = {};
    remixapi_InstanceInfoRasterOrderEXT order = {};
    if (cmd.blend & kBlendEnabled) {
      static const uint32_t factors[12] = {1, 0, 1, 2, 3, 6, 7, 8, 9, 4, 5, 14};
      blend.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BLEND_EXT;
      blend.alphaBlendEnabled = true;
      blend.srcColorBlendFactor = blend.srcAlphaBlendFactor = factors[(cmd.blend >> 8 & 15) % 12];
      blend.dstColorBlendFactor = blend.dstAlphaBlendFactor = factors[(cmd.blend >> 12 & 15) % 12];
      blend.colorBlendOp = blend.alphaBlendOp = std::min((cmd.blend >> 16 & 15) - 1, 4u);
      blend.writeMask = 15;
      if (const uint32_t test = cmd.blend >> 20 & 15) {
        blend.alphaTestEnabled = true;
        blend.alphaTestCompareOp = test - 1; // D3DCMPFUNC to Vulkan's
        blend.alphaTestReferenceValue = uint8_t(cmd.blend >> 24);
      }
      blend.pNext = const_cast<void *>(static_cast<const void *>(identity.pNext));
      raster.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_RASTER_STATE_EXT;
      raster.depthTest = true;
      raster.depthWrite = !(cmd.flags & kDrawNoDepthWrite);
      raster.depthCompare = 3; // less or equal
      // In the game's own order among the blended draws, not sorted by distance:
      // a character's hair is many overlapping pieces whose centres say little.
      order.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_RASTER_ORDER_EXT;
      order.order = ++blendedDraws;
      order.pNext = blend.pNext;
      blend.pNext = &order;
      raster.pNext = &blend;
      identity.pNext = &raster;
    }
    remixapi_InstanceInfo info = {};
    info.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
    info.pNext = &identity;
    info.mesh = it->second;
    info.doubleSided = (cmd.flags & kDrawDoubleSided) != 0;
    std::memcpy(info.transform.matrix, cmd.transform, sizeof info.transform.matrix);
    check(api.DrawInstance(&info), "DrawInstance", cmd.mesh);
  }

  void present() {
    blendedDraws = 0;
    host_passes::submit(shared->drawableWidth.load(), shared->drawableHeight.load());
    pumpWindow();
    check(api.PumpEvents(), "PumpEvents");
    check(api.Present(nullptr), "Present");
    remixapi_WindowState state = {};
    if (!api.GetWindowState(&state)) {
      shared->drawableWidth.store(state.drawableWidth);
      shared->drawableHeight.store(state.drawableHeight);
    }
    shared->closeRequested.store(closeRequested);
    for (auto it = lights.begin(); it != lights.end();) {
      if (it->second.lastFrame != hostFrame) {
        if (it->second.handle)
          api.DestroyLight(it->second.handle);
        it = lights.erase(it);
      } else {
        ++it;
      }
    }
    ++hostFrame;
    shared->framesPresented.fetch_add(1, std::memory_order_release);
  }

  // Returns false on the shutdown command.
  bool execute(const RecordHeader &record) {
    const void *payload = &record + 1;
    switch (record.command) {
    case kCmdPad:
      break;
    case kCmdConfig: {
      const auto &cmd = *static_cast<const ConfigCmd *>(payload);
      const char *key = reinterpret_cast<const char *>(&cmd + 1);
      const char *value = key + cmd.keyBytes;
      if (api.SetConfigVariable(key, value))
        log("setting rejected: %s = %s", key, value);
      break;
    }
    case kCmdTexture:
      createTexture(*static_cast<const TextureCmd *>(payload));
      break;
    case kCmdMaterial:
      createMaterial(*static_cast<const MaterialCmd *>(payload));
      break;
    case kCmdMesh:
      createMesh(*static_cast<const MeshCmd *>(payload));
      break;
    case kCmdDestroyTexture:
      if (auto it = textures.find(static_cast<const HashCmd *>(payload)->hash); it != textures.end()) {
        api.DestroyTexture(it->second);
        textures.erase(it);
      }
      break;
    case kCmdDestroyMaterial:
      if (auto it = materials.find(static_cast<const HashCmd *>(payload)->hash); it != materials.end()) {
        api.DestroyMaterial(it->second);
        materials.erase(it);
      }
      break;
    case kCmdDestroyMesh:
      if (auto it = meshes.find(static_cast<const HashCmd *>(payload)->hash); it != meshes.end()) {
        api.DestroyMesh(it->second);
        meshes.erase(it);
      }
      break;
    case kCmdCamera:
      setCamera(*static_cast<const CameraCmd *>(payload));
      break;
    case kCmdLight:
      drawLight(*static_cast<const LightCmd *>(payload));
      break;
    case kCmdUITexture: {
      const auto &cmd = *static_cast<const UITextureCmd *>(payload);
      check(api.RegisterUITexture(cmd.id, cmd.width, cmd.height, REMIXAPI_FORMAT_B8G8R8A8_UNORM, &cmd + 1,
                                  uint64_t(cmd.width) * cmd.height * 4),
            "RegisterUITexture", cmd.id);
      break;
    }
    case kCmdDestroyUITexture:
      api.FreeUITexture(static_cast<const HashCmd *>(payload)->hash);
      break;
    case kCmdUI:
      submitUI(*static_cast<const UICmd *>(payload));
      break;
    case kCmdHostShader:
      host_passes::shader(*static_cast<const HostShaderCmd *>(payload));
      break;
    case kCmdHostTexture:
      host_passes::texture(*static_cast<const HostTextureCmd *>(payload));
      break;
    case kCmdHostDraw:
      host_passes::draw(*static_cast<const HostDrawCmd *>(payload));
      break;
    case kCmdDraw:
      draw(*static_cast<const DrawCmd *>(payload));
      break;
    case kCmdPresent:
      present();
      break;
    case kCmdScreenshot:
      check(api.RequestPresentedScreenshot(static_cast<const char *>(payload)), "RequestPresentedScreenshot");
      break;
    case kCmdShutdown:
      return false;
    default:
      log("unknown command %u (%u bytes)", unsigned(record.command), unsigned(record.bytes));
      break;
    }
    return true;
  }

} // namespace

int wmain(int argc, wchar_t **argv) {
  if (argc < 4)
    return 2;
  const DWORD gamePid = wcstoul(argv[1], nullptr, 10);
  gameWindow = reinterpret_cast<HWND>(static_cast<uintptr_t>(_wcstoui64(argv[2], nullptr, 10)));
  const wchar_t *remixPath = argv[3];
  if (argc > 4)
    windowMode = !wcscmp(argv[4], L"child") ? kChild : !wcscmp(argv[4], L"popup") ? kPopup : kTransient;

  // The log sits beside the host.
  wchar_t logPath[MAX_PATH];
  GetModuleFileNameW(nullptr, logPath, MAX_PATH);
  if (wchar_t *dot = wcsrchr(logPath, L'.'))
    wcscpy(dot, L".log");
  logFile = _wfopen(logPath, L"w");

  char name[64];
  std::snprintf(name, sizeof name, kMappingName, unsigned(gamePid));
  HANDLE mapping = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, name);
  auto *base = mapping ? static_cast<uint8_t *>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0)) : nullptr;
  if (!base) {
    log("cannot open the ring %s (error %lu)", name, GetLastError());
    return 3;
  }
  shared = reinterpret_cast<SharedHeader *>(base);
  const uint8_t *ring = base + kHeaderBytes;
  auto fail = [&](const char *what, remixapi_ErrorCode code) {
    log("%s failed: 0x%x", what, unsigned(code));
    shared->hostError.store(code);
    shared->hostState.store(kHostFailed);
    return 4;
  };
  if (shared->magic != kMagic || shared->version != kVersion || shared->ringBytes != kRingBytes)
    return fail("protocol version check", REMIXAPI_ERROR_CODE_INCOMPATIBLE_VERSION);
  std::snprintf(name, sizeof name, kDataEventName, unsigned(gamePid));
  HANDLE dataEvent = OpenEventA(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, name);
  std::snprintf(name, sizeof name, kSpaceEventName, unsigned(gamePid));
  HANDLE spaceEvent = OpenEventA(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, name);
  HANDLE game = OpenProcess(SYNCHRONIZE, FALSE, gamePid);
  if (!dataEvent || !spaceEvent || !game)
    return fail("opening the session objects", REMIXAPI_ERROR_CODE_GENERAL_FAILURE);

  log("session open; creating the output window (mode %d)", int(windowMode));
  if (!createWindow())
    return fail("creating the output window", REMIXAPI_ERROR_CODE_GENERAL_FAILURE);
  log("loading %ls", remixPath);
  remixapi_HMODULE library = nullptr;
  if (auto code = remixapi_lib_loadRemixDllAndInitialize(remixPath, &api, &library))
    return fail("loading remix.dll", code);
  host_passes::initialize(reinterpret_cast<HMODULE>(library), log);
  log("starting OpenRemix");
  remixapi_StartupInfo startup = {};
  startup.sType = REMIXAPI_STRUCT_TYPE_STARTUP_INFO;
  startup.hwnd = outputWindow;
  if (auto code = api.Startup(&startup))
    return fail("Startup", code);
  log("OpenRemix started; game pid %lu, game window %p", gamePid, static_cast<void *>(gameWindow));
  shared->hostState.store(kHostReady);

  uint64_t read = 0;
  const uint32_t mask = kRingBytes - 1;
  for (bool running = true; running;) {
    const uint64_t write = shared->writePos.load(std::memory_order_acquire);
    if (read == write) {
      // Idle: keep the window responsive and notice the game going away.
      pumpWindow();
      const HANDLE handles[2] = {dataEvent, game};
      const DWORD woke = MsgWaitForMultipleObjects(2, handles, FALSE, 50, QS_ALLINPUT);
      if (woke == WAIT_OBJECT_0 + 1 && shared->writePos.load(std::memory_order_acquire) == read) {
        log("the game exited");
        break;
      }
      continue;
    }
    while (read != write && running) {
      const auto &record = *reinterpret_cast<const RecordHeader *>(ring + (uint32_t(read) & mask));
      if (record.bytes < sizeof(RecordHeader) || record.bytes > write - read) {
        log("corrupt record at %llu", static_cast<unsigned long long>(read));
        running = false;
        break;
      }
      running = execute(record);
      read += record.bytes;
      shared->readPos.store(read, std::memory_order_release);
      SetEvent(spaceEvent);
    }
  }
  log("shutting down; %u command errors", unsigned(shared->commandErrors.load()));
  const auto code = remixapi_lib_shutdownAndUnloadRemixDll(&api, library);
  shared->hostState.store(kHostExited);
  return code ? 5 : 0;
}

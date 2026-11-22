#include "host_passes.h"

#include "dxso/dxso_modinfo.h"
#include "dxso/dxso_module.h"
#include "dxso/dxso_util.h"
#include "d3d9/d3d9_caps.h"
#include "d3d9/d3d9_spec_constants.h"
#include "d3d9/d3d9_state.h"

#include <remix/remix_c.h>
#include <remix/remix_native_ext.h>

#include "host_shaders.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <memory>
#include <unordered_map>
#include <vector>

using namespace mgrr;

namespace host_passes {
  namespace {

    void (*logLine)(const char *format, ...) = nullptr;
    PFN_remixapi_RegisterHostShaderEXT registerShader = nullptr;
    PFN_remixapi_SubmitHostPassesEXT submitPasses = nullptr;
    PFN_remixapi_UpdateHostTargetEXT updateTarget = nullptr;
    PFN_remixapi_GetHostPassStatisticsEXT statistics = nullptr;

    struct Shader {
      remixapi_HostShaderHandleEXT handle = 0; // zero: it did not compile or register
      bool vertex = false;
      std::vector<remixapi_HostShaderBindingEXT> bindings;
      struct Input {
        uint32_t usage, usageIndex, location;
      };
      std::vector<Input> inputs; // a vertex shader's: the location of each semantic
      uint32_t inputMask = 0;
      uint32_t pushConstantBytes = 0;
      // Constants the shader defines itself but reads through the constant
      // buffer (it indexes its constants): register, value.
      std::vector<std::pair<uint32_t, std::array<float, 4>>> defined;
    };
    std::unordered_map<uint64_t, Shader> shaders;

    // One draw of the frame, owning everything its pass points at.
    struct Draw {
      remixapi_HostPassEXT pass = {};
      std::vector<std::vector<uint8_t>> buffers;
      std::vector<remixapi_HostPassBufferEXT> bufferBindings;
      std::vector<remixapi_HostPassSamplerEXT> samplers;
      std::vector<uint8_t> vertices[4];
      std::vector<uint32_t> indices;
      remixapi_HostPassVertexBindingEXT vertexBindings[4] = {};
      uint32_t vertexBindingCount = 0;
      std::vector<remixapi_HostPassAttributeEXT> attributes;
      dxvk::D3D9RenderStateInfo renderState = {};
      bool depthTest = false;
      std::vector<uint32_t> depthSamplers; // of `samplers`: the game's scene depth texture
      int32_t scissor[4] = {}; // in pixels of a target of targetSize
      uint32_t scissorTarget[2] = {};
      uint64_t target = 0; // an off-screen target; zero: the frame
    };
    std::vector<std::unique_ptr<Draw>> draws;
    unsigned dropped = 0; // draws whose shaders are not usable, since the last report

    // Scene depth for the game's world-space draws: a pass of our own copies the
    // runtime's scene depth into the frame depth those draws are tested
    // against. Whether the frame has one (not while loading) is found by
    // trying the pass on its own now and then.
    remixapi_HostShaderHandleEXT depthVertex = 0, depthFragment = 0;
    enum { kDepthUnknown, kDepthProbing, kDepthAvailable } depthState = kDepthUnknown;
    float depthProjection[2] = {1, 0}; // the depth buffer holds scale + offset / view distance
    // The scene's depth as the game's soft particles read it (depth_linear.frag).
    remixapi_HostShaderHandleEXT linearVertex = 0, linearFragment = 0;
    float depthDecode[2] = {0, 1};
    constexpr uint64_t kLinearDepthTarget = 0x6c696e6561720008ull;
    uint64_t frames = 0;

    // The Vulkan format of a vertex declaration type (D3DDECLTYPE).
    uint32_t attributeFormat(uint32_t type) {
      switch (type) {
      case 0: return VK_FORMAT_R32_SFLOAT;
      case 1: return VK_FORMAT_R32G32_SFLOAT;
      case 2: return VK_FORMAT_R32G32B32_SFLOAT;
      case 3: return VK_FORMAT_R32G32B32A32_SFLOAT;
      case 4: return VK_FORMAT_B8G8R8A8_UNORM; // D3DCOLOR
      case 5: return VK_FORMAT_R8G8B8A8_UINT;
      case 6: return VK_FORMAT_R16G16_SINT;
      case 7: return VK_FORMAT_R16G16B16A16_SINT;
      case 8: return VK_FORMAT_R8G8B8A8_UNORM;
      case 9: return VK_FORMAT_R16G16_SNORM;
      case 10: return VK_FORMAT_R16G16B16A16_SNORM;
      case 11: return VK_FORMAT_R16G16_UNORM;
      case 12: return VK_FORMAT_R16G16B16A16_UNORM;
      case 15: return VK_FORMAT_R16G16_SFLOAT;
      case 16: return VK_FORMAT_R16G16B16A16_SFLOAT;
      default: return 0;
      }
    }

    uint32_t blendFactor(uint32_t d3d) {
      switch (d3d) {
      case 1: return VK_BLEND_FACTOR_ZERO;
      case 2: return VK_BLEND_FACTOR_ONE;
      case 3: return VK_BLEND_FACTOR_SRC_COLOR;
      case 4: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
      case 5: return VK_BLEND_FACTOR_SRC_ALPHA;
      case 6: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
      case 7: return VK_BLEND_FACTOR_DST_ALPHA;
      case 8: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
      case 9: return VK_BLEND_FACTOR_DST_COLOR;
      case 10: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
      case 11: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
      default: return VK_BLEND_FACTOR_ONE;
      }
    }
    uint32_t blendOperation(uint32_t d3d) {
      switch (d3d) {
      case 2: return VK_BLEND_OP_SUBTRACT;
      case 3: return VK_BLEND_OP_REVERSE_SUBTRACT;
      case 4: return VK_BLEND_OP_MIN;
      case 5: return VK_BLEND_OP_MAX;
      default: return VK_BLEND_OP_ADD;
      }
    }

  } // namespace

  bool initialize(HMODULE remix, void (*log)(const char *format, ...)) {
    logLine = log;
    registerShader = reinterpret_cast<PFN_remixapi_RegisterHostShaderEXT>(
        GetProcAddress(remix, "remixapi_RegisterHostShaderEXT"));
    submitPasses =
        reinterpret_cast<PFN_remixapi_SubmitHostPassesEXT>(GetProcAddress(remix, "remixapi_SubmitHostPassesEXT"));
    updateTarget =
        reinterpret_cast<PFN_remixapi_UpdateHostTargetEXT>(GetProcAddress(remix, "remixapi_UpdateHostTargetEXT"));
    statistics = reinterpret_cast<PFN_remixapi_GetHostPassStatisticsEXT>(
        GetProcAddress(remix, "remixapi_GetHostPassStatisticsEXT"));
    if (!registerShader || !submitPasses || !updateTarget) {
      logLine("this runtime has no host passes; the game's shaders are not replayed");
      return false;
    }
    return true;
  }

  void projection(const float matrix[16]) {
    // Clip z = m * z_view + n with w = -z_view (right-handed) or +z_view: in
    // terms of the view distance d = |z_view|.
    const float sign = matrix[11] < 0 ? -1.f : 1.f;
    depthProjection[0] = sign * matrix[10];
    depthProjection[1] = matrix[14];
  }

  void shader(const HostShaderCmd &cmd) {
    Shader &shader = shaders[cmd.id];
    shader = {};
    if (!registerShader || cmd.bytes < 8)
      return;
    try {
      // The reader walks the bytecode in place; it is aligned in the ring.
      dxvk::DxsoReader reader(reinterpret_cast<const char *>(&cmd + 1));
      dxvk::DxsoModule module(reader);
      dxvk::DxsoModuleInfo info = {};
      std::memset(&info.options, 0, sizeof info.options); // its constructor leaves them unset
      const auto analysis = module.analyze();
      shader.vertex = module.info().type() == dxvk::DxsoProgramTypes::VertexShader;
      dxvk::D3D9ConstantLayout layout = {};
      layout.floatCount = shader.vertex ? dxvk::caps::MaxFloatConstantsVS : dxvk::caps::MaxFloatConstantsPS;
      layout.intCount = dxvk::caps::MaxOtherConstants;
      layout.boolCount = dxvk::caps::MaxOtherConstants;
      layout.bitmaskCount = 1;
      char name[32];
      std::snprintf(name, sizeof name, "%s_%016llx", shader.vertex ? "vs" : "ps",
                    static_cast<unsigned long long>(cmd.id));
      const auto compiled = module.compile(info, name, analysis, layout);
      bool supported = true;
      for (const auto &binding : compiled->bindings()) {
        if (binding.descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER)
          shader.bindings.push_back({binding.resourceBinding, REMIXAPI_HOST_BINDING_UNIFORM_BUFFER_EXT});
        else if (binding.descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)
          shader.bindings.push_back({binding.resourceBinding, REMIXAPI_HOST_BINDING_SAMPLER_EXT});
        else
          supported = false;
      }
      shader.inputMask = compiled->info().inputMask;
      shader.pushConstantBytes = compiled->info().pushConstSize;
      const auto &inputs = module.isgn();
      for (uint32_t i = 0; i < inputs.elemCount; ++i)
        shader.inputs.push_back({uint32_t(inputs.elems[i].semantic.usage), inputs.elems[i].semantic.usageIndex,
                                 inputs.elems[i].slot});
      for (const auto &constant : module.constants())
        shader.defined.push_back({constant.uboIdx, {constant.float32[0], constant.float32[1], constant.float32[2],
                                                    constant.float32[3]}});
      const auto &code = compiled->code();
      remixapi_HostShaderInfoEXT registration = {};
      registration.sType = REMIXAPI_STRUCT_TYPE_HOST_SHADER_INFO_EXT;
      registration.stage = shader.vertex ? REMIXAPI_HOST_SHADER_VERTEX_EXT : REMIXAPI_HOST_SHADER_FRAGMENT_EXT;
      registration.code = code.data();
      registration.codeBytes = code.size();
      registration.bindings = shader.bindings.data();
      registration.bindingCount = uint32_t(shader.bindings.size());
      registration.pushConstantBytes = shader.pushConstantBytes;
      const auto result = supported ? registerShader(&registration, &shader.handle) : REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
      logLine("shader %s: %u bytes of bytecode, %u of SPIR-V, %u bindings, %u inputs, %u defined constants in the buffer,"
              " %u push constant bytes: %s",
              name, cmd.bytes, unsigned(code.size()), unsigned(shader.bindings.size()), unsigned(shader.inputs.size()),
              unsigned(shader.defined.size()), shader.pushConstantBytes,
              !supported ? "a binding kind the runtime has no place for" : result ? "the runtime refused it" : "registered");
      if (result)
        shader.handle = 0;
    } catch (const dxvk::DxvkError &error) {
      logLine("shader %016llx did not compile: %s", static_cast<unsigned long long>(cmd.id), error.message().c_str());
    } catch (...) {
      logLine("shader %016llx did not compile", static_cast<unsigned long long>(cmd.id));
    }
  }

  void texture(const HostTextureCmd &cmd) {
    if (!updateTarget)
      return;
    const auto result = updateTarget(cmd.handle, cmd.width, cmd.height, VK_FORMAT_B8G8R8A8_UNORM, &cmd + 1,
                                     uint64_t(cmd.width) * cmd.height * 4);
    if (result)
      logLine("host texture %016llx (%ux%u) refused: 0x%x", static_cast<unsigned long long>(cmd.handle), cmd.width,
              cmd.height, unsigned(result));
  }

  void draw(const HostDrawCmd &cmd) {
    const auto vs = shaders.find(cmd.vertexShader), ps = shaders.find(cmd.pixelShader);
    if (vs == shaders.end() || ps == shaders.end() || !vs->second.handle || !ps->second.handle || !vs->second.vertex ||
        ps->second.vertex) {
      ++dropped;
      return;
    }
    const auto *attributes = reinterpret_cast<const HostAttribute *>(&cmd + 1);
    const auto *samplers = reinterpret_cast<const HostSampler *>(attributes + cmd.attributeCount);
    const auto *vertexConstants = reinterpret_cast<const uint8_t *>(samplers + cmd.samplerCount);
    const uint8_t *pixelConstants = vertexConstants + size_t(cmd.vertexConstants) * 16;
    const uint8_t *vertices = pixelConstants + size_t(cmd.pixelConstants) * 16;

    auto owned = std::make_unique<Draw>();
    Draw &draw = *owned;
    // Each stream in use becomes a vertex binding, in order.
    int bindingOf[4] = {-1, -1, -1, -1};
    for (int stream = 0; stream < 4; ++stream) {
      if (!cmd.vertexBytes[stream] || !cmd.vertexStride[stream])
        continue;
      draw.vertices[stream].assign(vertices, vertices + cmd.vertexBytes[stream]);
      vertices += (size_t(cmd.vertexBytes[stream]) + 7) & ~size_t(7);
      bindingOf[stream] = int(draw.vertexBindingCount);
      draw.vertexBindings[draw.vertexBindingCount++] = {draw.vertices[stream].data(), cmd.vertexBytes[stream],
                                                        cmd.vertexStride[stream]};
    }
    const auto *indices = reinterpret_cast<const uint32_t *>(vertices);
    draw.indices.assign(indices, indices + cmd.indexCount);
    if (!draw.vertexBindingCount) {
      ++dropped;
      return;
    }
    // Each declared element goes to the location the compiler gave its semantic.
    for (uint32_t i = 0; i < cmd.attributeCount; ++i) {
      const uint32_t format = attributeFormat(attributes[i].type);
      const int binding = attributes[i].stream < 4 ? bindingOf[attributes[i].stream] : -1;
      for (const auto &input : vs->second.inputs)
        if (input.usage == attributes[i].usage && input.usageIndex == attributes[i].usageIndex && format &&
            binding >= 0 && (vs->second.inputMask & (1u << input.location)))
          draw.attributes.push_back({input.location, uint32_t(binding), format, attributes[i].offset});
    }

    // What the shaders sample, and the sampler facts they were compiled to ask about.
    uint32_t samplerTypes = 0, samplerNull = 0;
    for (const auto *shader : {&vs->second, &ps->second})
      for (const auto &binding : shader->bindings) {
        if (binding.type != REMIXAPI_HOST_BINDING_SAMPLER_EXT)
          continue;
        const auto stage = shader->vertex ? dxvk::DxsoProgramTypes::VertexShader : dxvk::DxsoProgramTypes::PixelShader;
        const HostSampler *source = nullptr;
        uint32_t index = 0;
        for (uint32_t i = 0; i < cmd.samplerCount; ++i)
          if (bool(samplers[i].flags & kHostSamplerVertexStage) == shader->vertex &&
              dxvk::computeResourceSlotId(stage, dxvk::DxsoBindingType::Image, samplers[i].sampler) == binding.binding) {
            source = &samplers[i];
            index = samplers[i].sampler;
          }
        remixapi_HostPassSamplerEXT sampler = {};
        sampler.binding = binding.binding;
        if (source) {
          sampler.target = source->flags & kHostSamplerFrame ? 0 : source->target;
          if (source->flags & kHostSamplerSceneDepth) {
            draw.depthSamplers.push_back(uint32_t(draw.samplers.size()));
            depthDecode[0] = cmd.depthDecode[0], depthDecode[1] = cmd.depthDecode[1];
          }
          sampler.linear = (source->flags & kHostSamplerLinear) != 0;
          sampler.addressU = source->flags & kHostSamplerClampU ? 1 : 0;
          sampler.addressV = source->flags & kHostSamplerClampV ? 1 : 0;
          if (!shader->vertex && (source->flags & kHostSamplerCube))
            samplerTypes |= 2u << (2 * index);
        } else {
          // Nothing bound: the frame stands in, and the shader is told the sampler is null.
          sampler.target = 0;
          sampler.addressU = sampler.addressV = 1;
          for (uint32_t n = 0; n < 16 && !shader->vertex; ++n)
            if (dxvk::computeResourceSlotId(stage, dxvk::DxsoBindingType::Image, n) == binding.binding)
              samplerNull |= 1u << n;
        }
        draw.samplers.push_back(sampler);
      }
    dxvk::D3D9SpecializationInfo spec = {};
    spec.set<dxvk::SpecSamplerType>(samplerTypes);
    spec.set<dxvk::SpecSamplerNull>(samplerNull);
    spec.set<dxvk::SpecAlphaCompareOp>(cmd.alphaFunction >= 1 && cmd.alphaFunction <= 8 ? cmd.alphaFunction - 1
                                                                                         : uint32_t(VK_COMPARE_OP_ALWAYS));
    spec.set<dxvk::SpecAlphaPrecisionBits>(8u);

    // Constants: {int4 i[16]; float4 f[N]} for each stage, and the specialization block.
    const uint32_t vertexSlot = dxvk::computeResourceSlotId(dxvk::DxsoProgramTypes::VertexShader,
                                                            dxvk::DxsoBindingType::ConstantBuffer, dxvk::VSConstantBuffer),
                   pixelSlot = dxvk::computeResourceSlotId(dxvk::DxsoProgramTypes::PixelShader,
                                                           dxvk::DxsoBindingType::ConstantBuffer, dxvk::PSConstantBuffer);
    for (const auto *shader : {&vs->second, &ps->second})
      for (const auto &binding : shader->bindings) {
        if (binding.type != REMIXAPI_HOST_BINDING_UNIFORM_BUFFER_EXT)
          continue;
        std::vector<uint8_t> data;
        if (binding.binding == vertexSlot) {
          data.assign(16 * 16 + 256 * 16, 0);
          std::memcpy(data.data() + 16 * 16, vertexConstants, size_t(std::min(cmd.vertexConstants, 256u)) * 16);
          for (const auto &[index, value] : shader->defined)
            if (index < 256)
              std::memcpy(data.data() + 16 * 16 + index * 16, value.data(), 16);
        } else if (binding.binding == pixelSlot) {
          data.assign(16 * 16 + 224 * 16, 0);
          std::memcpy(data.data() + 16 * 16, pixelConstants, size_t(std::min(cmd.pixelConstants, 224u)) * 16);
          for (const auto &[index, value] : shader->defined)
            if (index < 224)
              std::memcpy(data.data() + 16 * 16 + index * 16, value.data(), 16);
        } else if (binding.binding == dxvk::getSpecConstantBufferSlot()) {
          data.assign(dxvk::D3D9SpecializationInfo::MaxSpecDwords * 4, 0);
          std::memcpy(data.data(), spec.data.data(), data.size());
        } else {
          data.assign(512, 0); // the shared pixel stage block and anything else: unused here
        }
        draw.buffers.push_back(std::move(data));
        draw.bufferBindings.push_back({binding.binding, nullptr, 0});
      }
    for (size_t i = 0; i < draw.buffers.size(); ++i) {
      draw.bufferBindings[i].data = draw.buffers[i].data();
      draw.bufferBindings[i].bytes = uint32_t(draw.buffers[i].size());
    }
    draw.renderState.alphaRef = cmd.alphaReference & 0xff;

    remixapi_HostPassEXT &pass = draw.pass;
    pass.kind = REMIXAPI_HOST_PASS_DRAW_EXT;
    pass.target = 0; // the frame
    pass.vertexShader = vs->second.handle;
    pass.fragmentShader = ps->second.handle;
    pass.buffers = draw.bufferBindings.data();
    pass.bufferCount = uint32_t(draw.bufferBindings.size());
    pass.samplers = draw.samplers.data();
    pass.samplerCount = uint32_t(draw.samplers.size());
    pass.pushConstants = &draw.renderState;
    pass.pushConstantBytes = std::max(vs->second.pushConstantBytes, ps->second.pushConstantBytes);
    if (pass.pushConstantBytes > sizeof draw.renderState)
      pass.pushConstantBytes = sizeof draw.renderState;
    pass.vertexBindings = draw.vertexBindings;
    pass.vertexBindingCount = draw.vertexBindingCount;
    pass.attributes = draw.attributes.data();
    pass.attributeCount = uint32_t(draw.attributes.size());
    pass.indices = draw.indices.data();
    pass.indexCount = cmd.indexCount;
    pass.topology = cmd.strip ? 1 : 0;
    pass.blendEnable = cmd.blendEnable != 0;
    pass.srcColorBlend = pass.srcAlphaBlend = blendFactor(cmd.sourceBlend);
    pass.dstColorBlend = pass.dstAlphaBlend = blendFactor(cmd.destinationBlend);
    pass.colorBlendOp = pass.alphaBlendOp = blendOperation(cmd.blendOperation);
    pass.colorWriteMask = cmd.colorWriteMask & 0xf;
    draw.depthTest = (cmd.flags & kHostDrawDepthTest) != 0;
    std::memcpy(draw.scissor, cmd.scissor, sizeof draw.scissor);
    draw.scissorTarget[0] = cmd.targetWidth;
    draw.scissorTarget[1] = cmd.targetHeight;
    draw.target = cmd.target && cmd.targetWidth && cmd.targetHeight ? cmd.target : 0;
    draws.push_back(std::move(owned));
  }

  void submit(uint32_t width, uint32_t height) {
    if (!submitPasses)
      return;
    static bool registered = false;
    if (registerShader && !registered) { // once the runtime is up
      registered = true;
      remixapi_HostShaderInfoEXT info = {};
      info.sType = REMIXAPI_STRUCT_TYPE_HOST_SHADER_INFO_EXT;
      info.stage = REMIXAPI_HOST_SHADER_VERTEX_EXT;
      info.code = k_depth_fill_vert;
      info.codeBytes = sizeof k_depth_fill_vert;
      info.pushConstantBytes = 8;
      registerShader(&info, &depthVertex);
      const remixapi_HostShaderBindingEXT binding = {0, REMIXAPI_HOST_BINDING_SAMPLER_EXT};
      info.stage = REMIXAPI_HOST_SHADER_FRAGMENT_EXT;
      info.code = k_depth_fill_frag;
      info.codeBytes = sizeof k_depth_fill_frag;
      info.bindings = &binding;
      info.bindingCount = 1;
      registerShader(&info, &depthFragment);
      info.pushConstantBytes = 16;
      info.code = k_depth_linear_frag;
      info.codeBytes = sizeof k_depth_linear_frag;
      registerShader(&info, &linearFragment);
      info.stage = REMIXAPI_HOST_SHADER_VERTEX_EXT;
      info.code = k_depth_fill_vert;
      info.codeBytes = sizeof k_depth_fill_vert;
      info.bindings = nullptr;
      info.bindingCount = 0;
      registerShader(&info, &linearVertex);
      if (!depthVertex || !depthFragment)
        logLine("the scene depth shaders were refused; the game's world-space draws go untested");
    }
    // What the runtime did with the last frame's passes (a submission resets the counts).
    remixapi_HostPassStatisticsEXT stats = {};
    stats.structSize = sizeof stats;
    const bool counted = statistics && !statistics(&stats);
    // Whether there is a view depth: the fill pass ran, or was skipped for want of one.
    static bool filled = false; // the last submission had the fill pass
    static bool retry = false; // the fill pass's pipeline was still compiling: nothing learnt
    // The runtime presents on a thread of its own: these counts may be of a
    // frame recorded before this pass list reached it, or of none at all. So
    // one count settles nothing: the depth is there once the fill pass has
    // run, and gone only when it has been skipped for a second running.
    static unsigned missing = 0, reports = 0;
    (void)retry;
    if (counted && filled) {
      const auto before = depthState;
      if (stats.skippedViewDepth)
        ++missing;
      else if (stats.passes && !stats.skippedPipeline)
        missing = 0, depthState = kDepthAvailable;
      if (missing > 60)
        depthState = kDepthUnknown;
      if (depthState != before || (reports < 12 && (stats.skippedViewDepth || !stats.passes) && ++reports))
        logLine("scene depth for the game's draws: %s (the frame before ran %u passes, skipped %u: no scene depth %u,"
                " pipeline %u, target %u)",
                depthState == kDepthAvailable ? "available" : "none", stats.passes, stats.skipped, stats.skippedViewDepth,
                stats.skippedPipeline, stats.skippedTarget);
    }
    // The fill pass goes with every list, wanted or not: the runtime takes the
    // scene's depth for a frame whose passes sample it, and a list that asks
    // only now and then would find frames that had not taken it.
    const bool fill = depthVertex && depthFragment;
    filled = fill;

    static const float corners[4][2] = {{-1, -1}, {1, -1}, {-1, 1}, {1, 1}};
    static const uint32_t cornerIndices[6] = {0, 1, 2, 2, 1, 3};
    static const remixapi_HostPassVertexBindingEXT cornerBinding = {corners, sizeof corners, 8};
    static const remixapi_HostPassAttributeEXT cornerAttribute = {0, 0, VK_FORMAT_R32G32_SFLOAT, 0};
    static const remixapi_HostPassSamplerEXT depthSampler = {0, REMIXAPI_HOST_TARGET_SCENE_DEPTH_EXT, 0, 1, 1};
    std::vector<remixapi_HostPassEXT> passes;
    passes.reserve(draws.size() * 2 + 2);
    if (fill) {
      remixapi_HostPassEXT pass = {};
      pass.kind = REMIXAPI_HOST_PASS_DRAW_EXT;
      pass.target = REMIXAPI_HOST_TARGET_FRAME_DEPTH_EXT;
      pass.depth = (VK_COMPARE_OP_ALWAYS + 1) | REMIXAPI_HOST_DEPTH_WRITE_EXT;
      pass.vertexShader = depthVertex;
      pass.fragmentShader = depthFragment;
      pass.samplers = &depthSampler;
      pass.samplerCount = 1;
      pass.pushConstants = depthProjection;
      pass.pushConstantBytes = sizeof depthProjection;
      pass.vertexBindings = &cornerBinding;
      pass.vertexBindingCount = 1;
      pass.attributes = &cornerAttribute;
      pass.attributeCount = 1;
      pass.indices = cornerIndices;
      pass.indexCount = 6;
      passes.push_back(pass);
    }
    // The same depth for the game's soft particles, as their shaders decode it.
    const bool anySoft = std::any_of(draws.begin(), draws.end(), [](const auto &draw) { return !draw->depthSamplers.empty(); });
    const bool linear = fill && depthState == kDepthAvailable && anySoft && linearVertex && linearFragment && width &&
                        height && depthDecode[1] != 0;
    const float linearParameters[4] = {depthProjection[0], depthProjection[1], depthDecode[0], depthDecode[1]};
    if (linear) {
      remixapi_HostPassEXT pass = passes.back(); // the fill pass: the same quad and sampler
      pass.target = kLinearDepthTarget;
      pass.targetWidth = width;
      pass.targetHeight = height;
      pass.targetFormat = VK_FORMAT_R32_SFLOAT;
      pass.depth = 0;
      pass.vertexShader = linearVertex;
      pass.fragmentShader = linearFragment;
      pass.pushConstants = linearParameters;
      pass.pushConstantBytes = sizeof linearParameters;
      pass.colorWriteMask = 0xf;
      passes.push_back(pass);
      for (const auto &draw : draws)
        for (uint32_t index : draw->depthSamplers) {
          draw->samplers[index].target = kLinearDepthTarget;
          draw->samplers[index].linear = 0;
        }
    }
    std::vector<uint64_t> cleared; // off-screen targets already drawn into this frame
    for (const auto &draw : draws) {
      if (draw->target) {
        // An off-screen target: the game clears it each frame before drawing
        // into it; so do we, before the first draw.
        remixapi_HostPassEXT pass = draw->pass;
        pass.target = draw->target;
        pass.targetWidth = draw->scissorTarget[0];
        pass.targetHeight = draw->scissorTarget[1];
        pass.targetFormat = VK_FORMAT_B8G8R8A8_UNORM;
        pass.depth = 0;
        if (std::find(cleared.begin(), cleared.end(), draw->target) == cleared.end()) {
          cleared.push_back(draw->target);
          remixapi_HostPassEXT clear = {};
          clear.kind = REMIXAPI_HOST_PASS_CLEAR_EXT;
          clear.target = pass.target;
          clear.targetWidth = pass.targetWidth;
          clear.targetHeight = pass.targetHeight;
          clear.targetFormat = pass.targetFormat;
          passes.push_back(clear);
        }
        if (draw->scissor[2] > 0 && draw->scissor[3] > 0)
          std::memcpy(pass.scissor, draw->scissor, sizeof pass.scissor);
        passes.push_back(pass);
        continue;
      }
      passes.push_back(draw->pass);
      // Nearer or as near as the scene: the game's depth runs 0 near to 1 far.
      if (draw->depthTest && depthState == kDepthAvailable && fill)
        passes.back().depth = VK_COMPARE_OP_LESS_OR_EQUAL + 1;
      // The game's scissor rectangle, in this frame's pixels.
      if (draw->scissor[2] > 0 && draw->scissor[3] > 0 && draw->scissorTarget[0] && draw->scissorTarget[1] && width &&
          height) {
        const double sx = double(width) / draw->scissorTarget[0], sy = double(height) / draw->scissorTarget[1];
        const int32_t left = std::clamp(int32_t(std::lround(draw->scissor[0] * sx)), 0, int32_t(width)),
                      top = std::clamp(int32_t(std::lround(draw->scissor[1] * sy)), 0, int32_t(height)),
                      right = std::clamp(int32_t(std::lround((draw->scissor[0] + draw->scissor[2]) * sx)), 0,
                                         int32_t(width)),
                      bottom = std::clamp(int32_t(std::lround((draw->scissor[1] + draw->scissor[3]) * sy)), 0,
                                          int32_t(height));
        if (right > left && bottom > top) {
          const int32_t rect[4] = {left, top, right - left, bottom - top};
          std::memcpy(passes.back().scissor, rect, sizeof rect);
        } else {
          passes.pop_back(); // scissored away entirely
        }
      }
    }
    // These draws are the game's own picture (its interface), not an
    // experimental stand-in for the runtime's work: always replayed.
    const std::vector<uint32_t> flags(passes.size(), REMIXAPI_HOST_PASS_ALWAYS_EXT);
    remixapi_HostPassListFlagsEXT listFlags = {};
    listFlags.sType = REMIXAPI_STRUCT_TYPE_HOST_PASS_LIST_FLAGS_EXT;
    listFlags.flags = flags.data();
    listFlags.flagCount = uint32_t(flags.size());
    remixapi_HostPassListEXT list = {};
    list.sType = REMIXAPI_STRUCT_TYPE_HOST_PASS_LIST_EXT;
    list.pNext = &listFlags;
    list.passes = passes.data();
    list.passCount = uint32_t(passes.size());
    const auto result = submitPasses(&list);
    if (frames++ % 300 == 150 || result) {
      logLine("host passes: %u draws submitted (%u dropped for their shaders), result 0x%x", unsigned(passes.size()),
              dropped, unsigned(result));
      if (counted)
        logLine("  the frame before, the runtime ran %u passes (%u draws), skipped %u: shaders %u, pipeline not ready %u,"
                " descriptors %u, buffer %u, sampler %u, target %u; %u shaders, %u targets, %u pipelines; always %u,"
                " dropped by the setting %u",
                stats.passes, stats.draws, stats.skipped, stats.skippedShaders, stats.skippedPipeline,
                stats.skippedDescriptors, stats.skippedBuffer, stats.skippedSampler, stats.skippedTarget, stats.shaders,
                stats.targets, stats.pipelines, stats.always, stats.dropped);
      if (counted && stats.skippedViewDepth)
        logLine("  %u of the skipped had no view depth to sample", stats.skippedViewDepth);
    }
    dropped = 0;
    draws.clear();
  }

} // namespace host_passes

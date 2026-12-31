// The raw light output (remix_raw_light_ext.h) from the host's side: a small
// Direct3D 11 "game" with a window of its own makes the textures and the
// fence, OpenRemix path traces a lit box into them, and the game shows the
// picture in its window, reads it back and checks it. It can also build alone.
//
// usage: raw_light_d3d11 REMIX.DLL [windowless|window] [KEY=VALUE ...]
//   windowless: OpenRemix has no window (the game's is the only one);
//   window:     OpenRemix presents to a second window as well.
//   KEY=VALUE:  settings, e.g. rtx.native.pathtrace.upscaler=off
// RAW_LIGHT_VENDOR=10de picks the graphics card, RAW_LIGHT_TIMEOUT the seconds
// to wait for the first picture (900: shaders may have to be compiled),
// RAW_LIGHT_OUT=FILE writes the text there. Returns 0 when every check passed.
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <remix/remix_c.h>
#include <remix/remix_editor_ext.h>
#include <remix/remix_native_ext.h>
#include <remix/remix_raw_light_ext.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <vector>

namespace {
  [[noreturn]] void fail(const char *step, long long code) {
    std::printf("FAILED at: %s (0x%llx)\nRESULT: failed\n", step, (unsigned long long)(uint32_t)code);
    std::fflush(stdout);
    std::_Exit(1);
  }
  void hr(HRESULT result, const char *step) {
    if (FAILED(result))
      fail(step, result);
  }
  void ok(remixapi_ErrorCode result, const char *step) {
    if (result != REMIXAPI_ERROR_CODE_SUCCESS)
      fail(step, result);
  }
  int wrong = 0;
  void expect(bool value, const char *what) {
    std::printf("  %s: %s\n", value ? "ok" : "WRONG", what);
    wrong += !value;
  }
  float half(uint16_t h) {
    const int e = (h >> 10) & 31, m = h & 1023;
    const float v = e == 31 ? (m ? NAN : INFINITY)
                    : e     ? std::ldexp(1 + m / 1024.f, e - 15)
                            : std::ldexp(m / 1024.f, -14);
    return h & 0x8000 ? -v : v;
  }

  // The scene: a box open towards the camera, x and y -1..1, z 0..2, with an
  // emissive panel under its ceiling as the only light. The camera is at
  // (0, 0, -kEye), looks along +z and sees past the box at both sides.
  constexpr float kEye = 2.75f, kFovY = 40, kEmission = 15;
  struct Scene {
    remixapi_Interface &api;
    std::vector<remixapi_MeshHandle> meshes;

    remixapi_MaterialHandle material(uint64_t hash, float r, float g, float b, float emission) {
      remixapi_MaterialInfoOpaqueEXT opaque = {};
      opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
      opaque.albedoConstant = {r, g, b};
      opaque.opacityConstant = 1;
      opaque.roughnessConstant = 1;
      opaque.alphaTestType = 7; // always
      remixapi_MaterialInfo info = {};
      info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
      info.pNext = &opaque;
      info.hash = hash;
      info.emissiveIntensity = emission;
      if (emission > 0)
        info.emissiveColorConstant = {1, 1, 1};
      remixapi_MaterialHandle handle = nullptr;
      ok(api.CreateMaterial(&info, &handle), "CreateMaterial");
      return handle;
    }
    // Quads of four corners each, one normal per quad.
    struct Quad {
      float corners[4][3];
      float normal[3];
    };
    void mesh(uint64_t hash, remixapi_MaterialHandle material, std::initializer_list<Quad> quads) {
      std::vector<remixapi_HardcodedVertex> vertices;
      std::vector<uint32_t> indices;
      for (const Quad &quad : quads) {
        const auto base = uint32_t(vertices.size());
        for (int i = 0; i < 4; ++i) {
          remixapi_HardcodedVertex v = {};
          std::copy_n(quad.corners[i], 3, v.position);
          std::copy_n(quad.normal, 3, v.normal);
          v.texcoord[0] = float(i == 1 || i == 2);
          v.texcoord[1] = float(i >= 2);
          v.color = 0xffffffff;
          vertices.push_back(v);
        }
        for (uint32_t i : {0u, 1u, 2u, 0u, 2u, 3u})
          indices.push_back(base + i);
      }
      remixapi_MeshInfoSurfaceTriangles surface = {};
      surface.vertices_values = vertices.data();
      surface.vertices_count = vertices.size();
      surface.indices_values = indices.data();
      surface.indices_count = indices.size();
      surface.material = material;
      remixapi_MeshInfo info = {};
      info.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
      info.hash = hash;
      info.surfaces_count = 1;
      info.surfaces_values = &surface;
      remixapi_MeshHandle handle = nullptr;
      ok(api.CreateMeshBatched(&info, &handle), "CreateMesh");
      meshes.push_back(handle);
    }
    void create() {
      const auto white = material(0xc0, .73f, .73f, .73f, 0), panel = material(0xc3, .78f, .78f, .78f, kEmission);
      mesh(0xd0, white,
           {{{{-1, -1, 0}, {1, -1, 0}, {1, -1, 2}, {-1, -1, 2}}, {0, 1, 0}},
            {{{-1, 1, 2}, {1, 1, 2}, {1, 1, 0}, {-1, 1, 0}}, {0, -1, 0}},
            {{{-1, -1, 2}, {1, -1, 2}, {1, 1, 2}, {-1, 1, 2}}, {0, 0, -1}},
            {{{-1, -1, 0}, {-1, -1, 2}, {-1, 1, 2}, {-1, 1, 0}}, {1, 0, 0}},
            {{{1, -1, 2}, {1, -1, 0}, {1, 1, 0}, {1, 1, 2}}, {-1, 0, 0}}});
      mesh(0xd4, panel, {{{{-.4f, .99f, .6f}, {.4f, .99f, .6f}, {.4f, .99f, 1.4f}, {-.4f, .99f, 1.4f}}, {0, -1, 0}}});
    }
    void draw(float aspect) {
      remixapi_CameraInfoParameterizedEXT parameters = {};
      parameters.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO_PARAMETERIZED_EXT;
      parameters.position = {0, 0, -kEye};
      parameters.forward = {0, 0, 1};
      parameters.up = {0, 1, 0};
      parameters.right = {1, 0, 0};
      parameters.aspect = aspect;
      parameters.fovYInDegrees = kFovY;
      parameters.nearPlane = .05f; // not the planes the game asks its depth in
      parameters.farPlane = 100;
      remixapi_CameraInfo camera = {};
      camera.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO;
      camera.pNext = &parameters;
      ok(api.SetupCamera(&camera), "SetupCamera");
      for (size_t i = 0; i < meshes.size(); ++i) {
        remixapi_InstanceIdentityEXT identity = {};
        identity.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_IDENTITY_EXT;
        identity.instanceId = i + 1;
        identity.rasterVisible = true;
        remixapi_InstanceInfo instance = {};
        instance.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
        instance.pNext = &identity;
        instance.mesh = meshes[i];
        instance.doubleSided = true;
        for (int axis = 0; axis < 3; ++axis)
          instance.transform.matrix[axis][axis] = 1;
        ok(api.DrawInstance(&instance), "DrawInstance");
      }
    }
  };

  HWND window(const wchar_t *title, int width, int height) {
    WNDCLASSW type{};
    type.lpfnWndProc = DefWindowProcW;
    type.hInstance = GetModuleHandleW(nullptr);
    type.lpszClassName = L"RawLightTest";
    RegisterClassW(&type); // the second time it exists
    RECT area{0, 0, width, height};
    AdjustWindowRect(&area, WS_OVERLAPPEDWINDOW, FALSE);
    const HWND handle =
        CreateWindowExW(0, type.lpszClassName, title, WS_OVERLAPPEDWINDOW | WS_VISIBLE, 40, 40, area.right - area.left,
                        area.bottom - area.top, nullptr, nullptr, type.hInstance, nullptr);
    if (!handle)
      fail("making a window", GetLastError());
    return handle;
  }
  void messages() {
    MSG message;
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&message);
      DispatchMessageW(&message);
    }
  }

  struct Picture {
    UINT width = 0, height = 0;
    std::vector<uint16_t> color; // RGBA
    std::vector<float> depth;
    // At a point of the picture, 0..1 from the top left.
    size_t at(float x, float y) const {
      return size_t(std::min(UINT(y * height), height - 1)) * width + std::min(UINT(x * width), width - 1);
    }
    float red(size_t i) const { return half(color[4 * i]); }
  };

  struct Game {
    ID3D11Device5 *device = nullptr;
    ID3D11DeviceContext4 *context = nullptr;
    IDXGIFactory2 *factory = nullptr;
    LUID luid{};
    HWND hwnd = nullptr;
    IDXGISwapChain1 *swapchain = nullptr;
    ID3D11Fence *fence = nullptr;
    HANDLE fenceHandle = nullptr;
    ID3D11Query *idle = nullptr;
    UINT width = 0, height = 0;
    ID3D11Texture2D *textures[2]{}, *staging[2]{};
    HANDLE handles[2]{};
    uint64_t value = 0; // the fence's last

    void start(UINT vendor) {
      hr(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "DXGI factory");
      IDXGIAdapter1 *adapter = nullptr;
      DXGI_ADAPTER_DESC1 desc{};
      for (UINT i = 0; factory->EnumAdapters1(i, &adapter) == S_OK; ++i) {
        adapter->GetDesc1(&desc);
        if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && (!vendor || desc.VendorId == vendor))
          break;
        adapter->Release();
        adapter = nullptr;
      }
      if (!adapter)
        fail("finding the graphics card", 0);
      std::printf("game: %ls\n", desc.Description);
      luid = desc.AdapterLuid;
      ID3D11Device *base = nullptr;
      ID3D11DeviceContext *baseContext = nullptr;
      const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
      hr(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &base, nullptr,
                           &baseContext),
         "Direct3D 11 device");
      hr(base->QueryInterface(IID_PPV_ARGS(&device)), "ID3D11Device5");
      hr(baseContext->QueryInterface(IID_PPV_ARGS(&context)), "ID3D11DeviceContext4");
      hr(device->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence)), "the shared fence");
      hr(fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &fenceHandle), "the fence's handle");
      const D3D11_QUERY_DESC query{D3D11_QUERY_EVENT, 0};
      hr(device->CreateQuery(&query, &idle), "query");
      hwnd = window(L"Raw light test: the game", 1280, 720);
    }

    void size(UINT w, UINT h) {
      for (int i = 0; i < 2; ++i) {
        if (textures[i])
          textures[i]->Release();
        if (staging[i])
          staging[i]->Release();
      }
      width = w;
      height = h;
      const DXGI_FORMAT formats[] = {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R32_FLOAT};
      for (int i = 0; i < 2; ++i) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = w;
        desc.Height = h;
        desc.MipLevels = desc.ArraySize = 1;
        desc.Format = formats[i];
        desc.SampleDesc.Count = 1;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        hr(device->CreateTexture2D(&desc, nullptr, &textures[i]), "a shared texture");
        IDXGIResource1 *resource = nullptr;
        hr(textures[i]->QueryInterface(IID_PPV_ARGS(&resource)), "IDXGIResource1");
        hr(resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr,
                                        &handles[i]),
           "a texture's handle");
        resource->Release();
        desc.BindFlags = desc.MiscFlags = 0;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        hr(device->CreateTexture2D(&desc, nullptr, &staging[i]), "a readback texture");
      }
      // The game's own window shows the raw picture (scRGB), as a real host
      // would show what its effects made of it.
      if (swapchain) {
        hr(swapchain->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0), "resizing the game's swapchain");
      } else {
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = w;
        desc.Height = h;
        desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        hr(factory->CreateSwapChainForHwnd(device, hwnd, &desc, nullptr, nullptr, &swapchain), "the game's swapchain");
      }
    }

    // Until the card has done all the game gave it. Without the other side's
    // signal it never does.
    void finish(const char *what) {
      context->End(idle);
      context->Flush();
      for (const ULONGLONG start = GetTickCount64(); context->GetData(idle, nullptr, 0, 0) == S_FALSE; Sleep(0))
        if (GetTickCount64() - start > 10000)
          fail(what, 0);
    }

    Picture read() {
      Picture out{width, height, std::vector<uint16_t>(size_t(4) * width * height),
                  std::vector<float>(size_t(width) * height)};
      for (int i = 0; i < 2; ++i) {
        context->CopyResource(staging[i], textures[i]);
        D3D11_MAPPED_SUBRESOURCE map{};
        hr(context->Map(staging[i], 0, D3D11_MAP_READ, 0, &map), "reading back");
        const size_t row = size_t(width) * (i ? 4 : 8);
        auto *to = i ? reinterpret_cast<uint8_t *>(out.depth.data()) : reinterpret_cast<uint8_t *>(out.color.data());
        for (UINT y = 0; y < height; ++y)
          std::memcpy(to + y * row, static_cast<const uint8_t *>(map.pData) + size_t(y) * map.RowPitch, row);
        context->Unmap(staging[i], 0);
      }
      return out;
    }
  };

  double seconds() { return double(GetTickCount64()) / 1000; }
} // namespace

int main(int argc, char **argv) {
  if (const char *file = std::getenv("RAW_LIGHT_OUT"))
    if (!std::freopen(file, "w", stdout))
      return 2;
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  if (argc < 2)
    fail("arguments: REMIX.DLL [windowless|window] [KEY=VALUE ...]", 0);
  const bool windowless = argc < 3 || std::strcmp(argv[2], "window") != 0;
  const char *vendor = std::getenv("RAW_LIGHT_VENDOR"), *patience = std::getenv("RAW_LIGHT_TIMEOUT");
  const double timeout = patience ? std::atof(patience) : 900;

  Game game;
  game.start(vendor ? UINT(std::strtoul(vendor, nullptr, 16)) : 0);

  remixapi_Interface api = {};
  remixapi_HMODULE library = nullptr;
  ok(remixapi_lib_loadRemixDllAndInitialize(std::filesystem::absolute(argv[1]).c_str(), &api, &library),
     "loading OpenRemix");
  const auto configure =
      reinterpret_cast<PFN_remixapi_ConfigureRawLightEXT>(GetProcAddress(library, "remixapi_ConfigureRawLightEXT"));
  const auto setFrame =
      reinterpret_cast<PFN_remixapi_SetRawLightFrameEXT>(GetProcAddress(library, "remixapi_SetRawLightFrameEXT"));
  const auto getStatus =
      reinterpret_cast<PFN_remixapi_GetRawLightStatusEXT>(GetProcAddress(library, "remixapi_GetRawLightStatusEXT"));
  if (!configure || !setFrame || !getStatus)
    fail("this OpenRemix has no raw light output", 0);

  // Startup: on the game's card, and without a window unless asked for one.
  remixapi_RawLightStartupEXT card = {};
  card.sType = REMIXAPI_STRUCT_TYPE_RAW_LIGHT_STARTUP_EXT;
  std::memcpy(card.adapterLuid, &game.luid, sizeof(card.adapterLuid));
  remixapi_EditorStartupEXT editor = {};
  editor.sType = REMIXAPI_STRUCT_TYPE_EDITOR_STARTUP_EXT;
  editor.pNext = &card;
  editor.version = 1;
  editor.headless = windowless;
  editor.disableProfiles = editor.disableMods = true;
  remixapi_StartupInfo startup = {};
  startup.sType = REMIXAPI_STRUCT_TYPE_STARTUP_INFO;
  startup.pNext = &editor;
  startup.hwnd = windowless ? nullptr : window(L"Raw light test: OpenRemix", 960, 540);
  ok(api.Startup(&startup), "Startup");
  const auto status = [&] {
    remixapi_RawLightStatusEXT state = {};
    state.structSize = sizeof(state);
    ok(getStatus(&state), "GetRawLightStatus");
    return state;
  };
  if (!status().supported) {
    std::printf("why: %s\n", status().message);
    fail("raw light is not supported here", 0);
  }
  ok(api.SetConfigVariable("rtx.native.backend", "pathtrace"), "the path tracer");
  ok(api.SetConfigVariable("rtx.native.pathtrace.emissiveLights", "1"), "emissive lights");
  ok(api.SetConfigVariable("rtx.native.pathtrace.overrideLight", "0"), "no light but the scene's");
  for (int i = 3; i < argc; ++i) {
    const std::string pair = argv[i];
    const size_t equals = pair.find('=');
    if (equals == std::string::npos ||
        api.SetConfigVariable(pair.substr(0, equals).c_str(), pair.substr(equals + 1).c_str()))
      fail(argv[i], 0);
  }
  Scene scene{api, {}};
  scene.create();

  const auto output = [&](UINT width, UINT height, const remixapi_RawLightDepthEXT &depth, float scale) {
    game.size(width, height);
    remixapi_RawLightOutputEXT out = {};
    out.structSize = sizeof(out);
    out.width = width;
    out.height = height;
    out.colorTexture = game.handles[0];
    out.depthTexture = game.handles[1];
    out.fence = game.fenceHandle;
    std::memcpy(out.adapterLuid, &game.luid, sizeof(out.adapterLuid));
    out.depth = depth;
    out.colorScale = scale;
    const auto result = configure(&out);
    for (HANDLE handle : game.handles)
      CloseHandle(handle);
    if (result) {
      std::printf("why: %s\n", status().message);
      fail("ConfigureRawLight", result);
    }
  };
  // One frame of the game, as in the header's description.
  const auto frame = [&](const remixapi_RawLightDepthEXT *depth = nullptr) {
    messages();
    if (!windowless)
      ok(api.PumpEvents(), "PumpEvents");
    const uint64_t wait = ++game.value, signal = ++game.value;
    hr(game.context->Signal(game.fence, wait), "the game's signal");
    game.context->Flush();
    remixapi_RawLightFrameEXT next = {};
    next.structSize = sizeof(next);
    next.waitValue = wait;
    next.signalValue = signal;
    next.depth = depth;
    ok(setFrame(&next), "SetRawLightFrame");
    scene.draw(float(game.width) / float(game.height));
    ok(api.Present(nullptr), "Present");
    hr(game.context->Wait(game.fence, signal), "the game's wait");
    ID3D11Texture2D *back = nullptr;
    hr(game.swapchain->GetBuffer(0, IID_PPV_ARGS(&back)), "the game's back buffer");
    game.context->CopyResource(back, game.textures[0]);
    back->Release();
    game.finish("OpenRemix never signalled the fence (10 s)");
    hr(game.swapchain->Present(0, 0), "the game's Present");
    return signal;
  };
  // Until the picture arrives, then `settle` frames for the denoiser.
  const auto pictures = [&](int settle, const remixapi_RawLightDepthEXT *depth = nullptr) {
    const double start = seconds();
    std::string said;
    for (;;) {
      const uint64_t signal = frame(depth);
      const auto state = status();
      if (state.writtenValue == signal)
        break;
      if (said != state.message)
        std::printf("  waiting: %s\n", (said = state.message).c_str());
      if (seconds() - start > timeout)
        fail("no picture in time", 0);
      Sleep(5);
    }
    std::printf("  first picture after %.1f s\n", seconds() - start);
    for (int i = 0; i < settle; ++i)
      frame(depth);
    return game.read();
  };

  // Points of the picture whose view distance is known.
  const float up = std::tan(kFovY / 2 * 3.14159265f / 180);
  const auto point = [&](const Picture &p, float x, float y, float z) {
    const float w = z + kEye;
    return p.at(.5f + .5f * x / (w * up * float(p.width) / float(p.height)), .5f - .5f * y / (w * up));
  };
  // The panel's brightest pixel in its middle, in the texture's values.
  const auto panel = [&](const Picture &p) { return p.red(point(p, 0, .99f, 1)); };
  const auto colours = [&](const Picture &p, float scale) {
    float most = 0;
    size_t above = 0, broken = 0, lit = 0;
    for (size_t i = 0; i < size_t(p.width) * p.height; ++i) {
      for (int c = 0; c < 3; ++c) {
        const float v = half(p.color[4 * i + c]);
        broken += !std::isfinite(v) || v < 0;
      }
      most = std::max(most, p.red(i));
      above += p.red(i) > 1;
      lit += p.red(i) > 0;
    }
    const float wall = p.red(point(p, .5f, .5f, 2));
    std::printf("  brightest %.3f, lamp %.3f, back wall %.3f, %zu pixels above 1, %zu lit\n", most, panel(p), wall,
                above, lit);
    expect(!broken, "no negative, infinite or NaN value");
    expect(above > 0, "values above 1");
    expect(wall > 0, "the wall is lit");
    // The lamp's light as given (15), not exposed or tone mapped.
    expect(std::abs(panel(p) / scale - kEmission) < .1f * kEmission, "the lamp has the light it was given");
  };
  const auto distance = [&](const Picture &p, float x, float y, float z, auto &&toDistance) {
    const float read = p.depth[point(p, x, y, z)], w = toDistance(read);
    std::printf("  depth %.6f: %.3f away, should be %.3f\n", read, w, z + kEye);
    expect(std::abs(w - (z + kEye)) < .02f * (z + kEye), "the depth is right");
  };

  std::printf("1. 1280x720, %s, reversed depth without a far plane\n",
              windowless ? "OpenRemix without a window" : "two windows");
  const remixapi_RawLightDepthEXT reversed{REMIXAPI_RAW_LIGHT_DEPTH_PLANES_EXT, true, .1f, 0, {}};
  output(1280, 720, reversed, 0);
  {
    const Picture p = pictures(60);
    const auto state = status();
    expect(bool(state.windowless) == windowless && state.active && state.width == 1280 && state.height == 720,
           "status");
    expect(state.sceneLightPerValue == 1, "values are scene light");
    std::printf("  OpenRemix's own exposure would be %.3f\n", state.exposure);
    colours(p, 1);
    distance(p, .5f, .5f, 2, [](float d) { return .1f / d; });
    distance(p, .5f, -1, 1, [](float d) { return .1f / d; });
    expect(p.depth[p.at(.02f, .5f)] == 0, "0 where nothing was hit");
  }

  std::printf("2. A frame with its own depth settings: view distance\n");
  {
    const remixapi_RawLightDepthEXT view{REMIXAPI_RAW_LIGHT_DEPTH_VIEW_DISTANCE_EXT, false, 0, 1000, {}};
    const Picture p = pictures(2, &view);
    distance(p, .5f, .5f, 2, [](float d) { return d; });
    expect(p.depth[p.at(.02f, .5f)] == 1000, "the far plane where nothing was hit");
  }

  std::printf("3. New textures: 960x540, colour x 0.25, a projection's depth\n");
  {
    remixapi_RawLightDepthEXT projection{REMIXAPI_RAW_LIGHT_DEPTH_PROJECTION_EXT, false, 0, 0, {}};
    const float n = .2f, f = 50;
    projection.projection[0][0] = projection.projection[1][1] = 1;
    projection.projection[2][2] = f / (f - n);
    projection.projection[2][3] = 1;
    projection.projection[3][2] = -n * f / (f - n);
    output(960, 540, projection, .25f);
    const Picture p = pictures(60);
    expect(status().sceneLightPerValue == 4, "the scale is reported");
    colours(p, .25f);
    distance(p, .5f, .5f, 2, [=](float d) { return n * f / (f - d * (f - n)); });
    expect(p.depth[p.at(.02f, .5f)] == 1, "1 where nothing was hit");
  }

  std::printf("4. Off\n");
  ok(configure(nullptr), "switching off");
  expect(!status().active, "no output");
  for (int i = 0; i < 3; ++i) {
    scene.draw(16.f / 9);
    ok(api.Present(nullptr), "Present without the output");
  }

  ok(remixapi_lib_shutdownAndUnloadRemixDll(&api, library), "shutdown");
  std::printf("RESULT: %s\n", wrong ? "failed" : "passed");
  return wrong ? 1 : 0;
}

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <remix/remix_usd_ext.h>
void require(bool value, const char *message) {
  if (!value) {
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
  }
}
int main(int argc, char **argv) {
  require(argc == 2, "fixture path");
  remixapi_TextureReaderEXT reader{sizeof(reader), 1, nullptr, nullptr, 7};
  require(remixapi_SetTextureReaderEXT(&reader) == REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "null reader");
  unsigned reads = 0;
  reader.userData = &reads;
  reader.read = [](void *user, const char *path, uint64_t offset, void *out, uint64_t bytes) -> uint64_t {
    // Uncompressed 1x1 true-colour TGA.
    const unsigned char image[] = {0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 1, 0, 24, 0, 23, 45, 67};
    if (!std::string_view(path).ends_with("/texture-reader-test/maps/red.tga"))
      return 0;
    if (!out)
      return sizeof(image);
    require(offset <= sizeof(image) && bytes <= sizeof(image) - offset, "bounded texture request");
    ++*static_cast<unsigned *>(user);
    std::memcpy(out, image + offset, bytes);
    return bytes;
  };
  reader.version = 2;
  require(remixapi_SetTextureReaderEXT(&reader) == REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "unsupported reader");
  reader.version = 1;
  require(!remixapi_SetTextureReaderEXT(&reader), "install host files");
  require(remixapi_SetTextureReaderEXT(&reader) == REMIXAPI_ERROR_CODE_ALREADY_EXISTS, "keep the active reader");
  const auto root = std::filesystem::absolute("texture-reader-test");
  require(std::filesystem::create_directory(root), "new reader test directory");
  const auto file = root / "mod.usda";
  std::ofstream(file) << R"(#usda 1.0
def Xform "RootNode" {
    def Scope "Looks" {
        def Material "mat_0123456789ABCDEF" {
            token outputs:mdl:surface.connect = </RootNode/Looks/mat_0123456789ABCDEF/Shader.outputs:out>
            def Shader "Shader" {
                asset inputs:diffuse_texture = @./maps/red.tga@
                token outputs:out
            }
        }
    }
}
)";
  const auto text = file.generic_u8string();
  const std::string name(text.begin(), text.end());
  remixapi_USDLoadOptionsEXT test{sizeof(test), 1, name.c_str(), 0, 0, 0};
  remixapi_USDSceneHandleEXT hosted = 0;
  require(!remixapi_LoadUSDSceneEXT(&test, &hosted) && reads, "load texture relative to its authoring layer");
  require(!remixapi_DestroyUSDSceneEXT(hosted), "release host scene");
  std::filesystem::remove(file);
  std::filesystem::remove(root);
  require(!remixapi_SetTextureReaderEXT(nullptr), "reset host files");
  remixapi_USDLoadOptionsEXT options{sizeof(options), 1, argv[1], 0, 0, 0};
  remixapi_USDSceneHandleEXT scene = 0;
  // Loading and diagnostics must work without Startup or a Vulkan device.
  require(remixapi_LoadUSDSceneEXT(&options, &scene) == REMIXAPI_ERROR_CODE_SUCCESS && scene,
          "CPU-only extension load");
  remixapi_USDDiagnosticsEXT diagnostics{};
  diagnostics.structSize = sizeof(diagnostics);
  require(!remixapi_GetUSDDiagnosticsEXT(scene, &diagnostics) && diagnostics.version == 1 && diagnostics.meshes == 2 &&
              diagnostics.generation == 1,
          "versioned scene diagnostics");
  require(!remixapi_ReloadUSDSceneEXT(scene), "schedule asynchronous reload");
  require(!remixapi_DestroyUSDSceneEXT(scene), "destroy joins parser without a renderer");
  require(remixapi_GetUSDDiagnosticsEXT(scene, &diagnostics) == REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS,
          "destroyed handle rejected");
  options.version = 2;
  require(remixapi_LoadUSDSceneEXT(&options, &scene) == REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS && scene == 0,
          "unknown version rejected");
  options.version = 1;
  options.path = "missing-openremix-api-test.usda";
  require(remixapi_LoadUSDSceneEXT(&options, &scene) == REMIXAPI_ERROR_CODE_GENERAL_FAILURE && scene == 0,
          "failed load returns no handle");
  require(!remixapi_GetUSDDiagnosticsEXT(0, &diagnostics) && std::strlen(diagnostics.message) > 0,
          "failed load diagnostic can be retrieved");
  std::puts("CPU-only versioned USD API passed");
}

// Static capture composition adapted from the Godot toolkit. CPU-only OpenUSD 25.11.
#include "alpha_state.h"
#include "capture_categories.h"
#include "skinning.h"
#include "snapshot.h"
#include "platform/utf8_path.h"
#include "scene/packages.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <atomic>
#include <map>
#include <mutex>
#include <pxr/base/gf/vec2f.h>
#include <pxr/usd/ar/resolver.h>
#include <pxr/usd/ar/resolverContextBinder.h>
#include <pxr/usd/sdf/layerUtils.h>
#include <pxr/usd/usd/primRange.h>
#include <pxr/usd/usdGeom/camera.h>
#include <pxr/usd/usdGeom/mesh.h>
#include <pxr/usd/usdGeom/metrics.h>
#include <pxr/usd/usdGeom/pointInstancer.h>
#include <pxr/usd/usdGeom/primvarsAPI.h>
#include <pxr/usd/usdGeom/subset.h>
#include <pxr/usd/usdSkel/bindingAPI.h>
#include <pxr/usd/usdGeom/xformCache.h>
#include <pxr/usd/usdLux/blackbody.h>
#include <pxr/usd/usdLux/lightAPI.h>
#include <pxr/usd/usdShade/material.h>
#include <pxr/usd/usdShade/materialBindingAPI.h>
#include <pxr/usd/usdShade/shader.h>
#include <set>
#include <thread>

PXR_NAMESPACE_USING_DIRECTIVE
namespace remix::usd {
  namespace {
    std::string source_path(const UsdPrim &prim) {
      for (const auto &spec : prim.GetPrimStack()) {
        const auto path = spec->GetPath().GetString();
        if (path.rfind("/RootNode/meshes/", 0) == 0 || path.rfind("/RootNode/lights/", 0) == 0)
          return path;
      }
      return prim.GetPath().GetString();
    }
    Json matrix_json(const GfMatrix4d &matrix) {
      Json values = Json::array();
      for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
          values.push_back(matrix[r][c]);
      return values;
    }
    template <typename T> T attribute(const UsdPrim &prim, const char *name, const T &fallback) {
      T result = fallback;
      if (!prim)
        return result;
      auto attr = prim.GetAttribute(TfToken(name));
      if (attr)
        attr.Get(&result);
      return result;
    }
    int sampler_mode(const UsdPrim &shader, const char *name, int maximum) {
      // Captures author uints; MDL editors can author ints. Remix defaults to
      // linear filtering and repeat wrapping (both encoded as 1).
      if (!shader)
        return 1;
      const auto attr = shader.GetAttribute(TfToken(name));
      VtValue value;
      if (!attr || !attr.Get(&value))
        return 1;
      if (value.IsHolding<unsigned int>()) {
        const auto mode = value.Get<unsigned int>();
        return mode <= unsigned(maximum) ? int(mode) : 1;
      }
      if (value.IsHolding<int>()) {
        const auto mode = value.Get<int>();
        return mode >= 0 && mode <= maximum ? mode : 1;
      }
      return 1;
    }
    double number_attribute(const UsdPrim &prim, const char *name, double fallback, double maximum) {
      VtValue value;
      const auto attr = prim ? prim.GetAttribute(TfToken(name)) : UsdAttribute();
      if (!attr || !attr.Get(&value))
        return fallback;
      const auto converted = VtValue::Cast<double>(value);
      if (!converted.IsHolding<double>())
        return fallback;
      const auto number = converted.Get<double>();
      return std::isfinite(number) && number >= 0 && number <= maximum ? number : fallback;
    }
    Json capture_alpha(const UsdPrim &prim) {
      auto result = capture_alpha_defaults();
      for (auto it = result.begin(); it != result.end(); ++it) {
        const auto name = "primvars:_remix_metadata:" + it.key();
        if (it.value().is_boolean())
          it.value() = attribute(prim, name.c_str(), it.value().get<bool>());
        else {
          const auto key = it.key();
          const double maximum = key == "tFactor"                   ? double(UINT32_MAX)
                                 : key == "alphaTestReferenceValue" ? 255
                                 : key == "alphaTestCompareOp" || key.find("Operation") != std::string::npos ? 7
                                 : key.find("Source") != std::string::npos                                   ? 3
                                 : key.find("BlendOp") != std::string::npos                                  ? 4
                                 : key == "writeMask"                                                        ? 15
                                                                                                             : 18;
          it.value() = uint32_t(number_attribute(prim, name.c_str(), it.value().get<double>(), maximum));
        }
      }
      return result;
    }
    uint32_t packed_color(const GfVec3f &color, float alpha) {
      auto byte = [](float value) {
        return uint32_t(std::lround(std::clamp(std::isfinite(value) ? value : 1.f, 0.f, 1.f) * 255.f));
      };
      // displayColor is linear (as RTX Remix reads it); the renderers take a
      // vertex colour as display encoded (scene.glsl linearColor).
      auto encoded = [&](float value) {
        return byte(std::isfinite(value) ? std::pow(std::max(value, 0.f), 1 / 2.2f) : 1.f);
      };
      // HardcodedVertex's color is VK_FORMAT_B8G8R8A8_UNORM.
      return encoded(color[2]) | (encoded(color[1]) << 8) | (encoded(color[0]) << 16) | (byte(alpha) << 24);
    }
    std::string texture(const UsdPrim &shader, const char *name, Json &warnings) {
      if (!shader)
        return {};
      const auto attr = shader.GetAttribute(TfToken(name));
      SdfAssetPath value;
      if (!attr || !attr.Get(&value) || value.GetAssetPath().empty())
        return {};
      if (!value.GetResolvedPath().empty())
        return value.GetResolvedPath();

      // Captures made on Windows can contain backslashes even when opened on Linux.
      // Anchor the normalized identifier at the strongest authored value's layer:
      // references and sublayers may put it far from the project or capture root.
      auto normalized = value.GetAssetPath();
      std::replace(normalized.begin(), normalized.end(), '\\', '/');
      ArResolverContextBinder context(shader.GetStage()->GetPathResolverContext());
      std::string anchor;
      for (const auto &spec : attr.GetPropertyStack(UsdTimeCode::Default())) {
        if (!spec->HasInfo(SdfFieldKeys->Default))
          continue;
        anchor = spec->GetLayer()->GetIdentifier();
        auto identifier = SdfComputeAssetPathRelativeToLayer(spec->GetLayer(), normalized);
        auto resolved = ArGetResolver().Resolve(identifier);
        if (!resolved.empty())
          return resolved.GetPathString();
        // An unresolved search path ("textures/x.dds") can stay relative.
        // Ask the host for it beside the authoring layer, never beside the exe.
        if (!identifier.empty()) {
          const auto texturePath = utf8Path(identifier);
          const auto file = texturePath.is_absolute() ? texturePath : utf8Path(anchor).parent_path() / texturePath;
          if (scene::readHostTexture(file)) {
            const auto text = file.lexically_normal().generic_u8string();
            return {text.begin(), text.end()};
          }
          if (!scene::packageOf(texturePath).empty())
            return identifier;
        }
        // A missing strong opinion must not silently fall back to a weaker texture.
        break;
      }
      warnings.push_back("Unresolved texture " + attr.GetPath().GetString() + ": " + value.GetAssetPath() +
                         (anchor.empty() ? "" : " (authored in " + anchor + ")"));
      return {};
    }
    // OpenPBR's layers (remixapi_MaterialOpenPbrEXT) from a shader's
    // attributes: `prefix` + a name per field, OpenRemix's own
    // (openremix:openpbr:coatWeight) or OpenPBR Surface's (inputs:coat_weight).
    Json openpbr_layers(const UsdPrim &shader, const std::string &prefix, bool snake) {
      const auto name = [&](const char *camel) {
        std::string result = prefix;
        for (const char *c = camel; *c; ++c)
          if (snake && *c >= 'A' && *c <= 'Z') {
            result += '_';
            result += char(*c - 'A' + 'a');
          } else
            result += *c;
        return result;
      };
      const auto number = [&](const char *field, float fallback) {
        return attribute(shader, name(field).c_str(), fallback);
      };
      const auto colour = [&](const char *field, float fallback = 1) {
        const auto v = attribute(shader, name(field).c_str(), GfVec3f(fallback));
        return Json::array({v[0], v[1], v[2]});
      };
      return {{"base_weight", number("baseWeight", 1.f)},
              {"base_diffuse_roughness", number("baseDiffuseRoughness", 0.f)},
              {"specular_weight", number("specularWeight", 1.f)},
              {"specular_color", colour("specularColor")},
              {"specular_ior", number("specularIor", 1.5f)},
              {"specular_roughness_anisotropy", number("specularRoughnessAnisotropy", 0.f)},
              {"coat_weight", number("coatWeight", 0.f)},
              {"coat_color", colour("coatColor")},
              {"coat_roughness", number("coatRoughness", 0.f)},
              {"coat_ior", number("coatIor", 1.6f)},
              {"coat_darkening", number("coatDarkening", 1.f)},
              {"fuzz_weight", number("fuzzWeight", 0.f)},
              {"fuzz_color", colour("fuzzColor")},
              {"fuzz_roughness", number("fuzzRoughness", .5f)},
              {"coat_roughness_anisotropy", number("coatRoughnessAnisotropy", 0.f)},
              {"tangent_rotation", number("tangentRotation", 0.f)},
              {"transmission_weight", number("transmissionWeight", 1.f)},
              {"transmission_scatter", colour("transmissionScatter", 0)},
              {"base_color", colour("baseColor", .8f)},
              {"transmission_dispersion_scale", number("transmissionDispersionScale", 0.f)},
              {"transmission_dispersion_abbe_number", number("transmissionDispersionAbbeNumber", 20.f)},
              {"weight_texture", ""},
              {"tint_texture", ""},
              {"specular_texture", ""},
              {"coat_texture", ""},
              {"roughness_texture", ""},
              {"coat_normal_texture", ""},
              {"tangent_texture", ""},
              {"coat_tangent_rotation", number("coatTangentRotation", 0.f)},
              {"transmission_scatter_anisotropy", number("transmissionScatterAnisotropy", 0.f)},
              {"coat_tangent_texture", ""},
              {"index_texture", ""},
              {"transmission_texture", ""},
              {"scatter_texture", ""}};
    }
    // The image file an OpenPBR Surface input is connected to: through node
    // graph outputs and a normal map node to a MaterialX image node (or a
    // UsdUVTexture). Other nodes between them are not evaluated.
    std::string connected_image(const UsdPrim &shader, const char *input, Json &warnings) {
      auto attr = shader.GetAttribute(TfToken(input));
      for (int depth = 0; attr && depth < 8; ++depth) {
        SdfPathVector sources;
        if (!attr.GetConnections(&sources) || sources.empty())
          return {};
        const auto node = shader.GetStage()->GetPrimAtPath(sources[0].GetPrimPath());
        const auto id = attribute(node, "info:id", TfToken()).GetString();
        if (id.rfind("ND_image_", 0) == 0 || id.rfind("ND_tiledimage_", 0) == 0 || id == "UsdUVTexture")
          return texture(node, "inputs:file", warnings);
        if (id.rfind("ND_normalmap", 0) == 0)
          attr = node.GetAttribute(TfToken("inputs:in"));
        else if (id.empty())
          attr = shader.GetStage()->GetAttributeAtPath(sources[0]); // a node graph's output or input
        else {
          warnings.push_back("Ignored the connection of " + shader.GetPath().GetString() + "." + input + ": a " + id +
                             " node is not evaluated");
          return {};
        }
      }
      return {};
    }
    // A MaterialX OpenPBR Surface shader (ND_open_pbr_surface_surfaceshader)
    // as the material JSON an AperturePBR shader gives (material_json): the
    // base, specular, coat and fuzz as OpenPBR's layers, the thin film as
    // the iridescence, the subsurface as a diffusion profile. A transmissive
    // one (transmission_weight above 0) is a translucent material instead,
    // an OpenPBR glass: its coat and fuzz, the share that transmits, the
    // body's scattering and dispersion.
    Json openpbr_surface_json(const UsdPrim &prim, const UsdPrim &shader, Json &warnings) {
      const auto number = [&](const char *name, float fallback) { return attribute(shader, name, fallback); };
      const auto color = attribute(shader, "inputs:base_color", GfVec3f(.8f));
      const auto emission = attribute(shader, "inputs:emission_color", GfVec3f(1.f));
      const auto where = prim.GetPath().GetString();
      const float transmission = number("inputs:transmission_weight", 0.f);
      const bool glass = transmission > 0;
      const auto through = attribute(shader, "inputs:transmission_color", GfVec3f(1.f));
      const float depth = number("inputs:transmission_depth", 0.f);
      Json result = {{"id", where},
                     {"kind", glass ? "translucent" : "opaque"},
                     // The transmissive body: OpenPBR's colour reached at its depth (without one, over a unit).
                     {"ior", number("inputs:specular_ior", 1.5f)},
                     {"transmittance", {through[0], through[1], through[2]}},
                     {"transmittance_distance", depth > 0 ? depth : 1.f},
                     {"thin_walled", attribute(shader, "inputs:geometry_thin_walled", false)},
                     {"thin_wall_thickness", 1.f},
                     {"use_diffuse_layer", false},
                     {"albedo", {color[0], color[1], color[2]}},
                     {"roughness", number("inputs:specular_roughness", .3f)},
                     {"metallic", number("inputs:base_metalness", 0.f)},
                     {"opacity", number("inputs:geometry_opacity", 1.f)},
                     {"use_legacy_alpha", false},
                     {"blend_enabled", false},
                     {"blend_type", 0},
                     {"inverted_blend", false},
                     {"alpha_test", 7},
                     {"alpha_reference", 0},
                     {"emissive", {emission[0], emission[1], emission[2]}},
                     // OpenPBR's luminance is in nits; the runtime's intensity has no unit.
                     {"emissive_intensity", number("inputs:emission_luminance", 0.f)},
                     {"filter_mode", 1},
                     {"wrap_mode_u", 1},
                     {"wrap_mode_v", 1},
                     {"albedo_texture",
                      connected_image(shader, glass ? "inputs:transmission_color" : "inputs:base_color", warnings)},
                     {"normal_texture", connected_image(shader, "inputs:geometry_normal", warnings)},
                     {"normal_encoding", 1}, // MaterialX normal maps: tangent space, OpenGL
                     {"roughness_texture", connected_image(shader, "inputs:specular_roughness", warnings)},
                     {"metallic_texture", connected_image(shader, "inputs:base_metalness", warnings)},
                     {"emissive_texture", connected_image(shader, "inputs:emission_color", warnings)}};
      if (const float film = number("inputs:thin_film_weight", 0.f); film > 0)
        result["iridescence"] = {{"thickness", number("inputs:thin_film_thickness", .5f) * 1000}, // micrometres
                                 {"from_alpha", false},
                                 {"strength", film},
                                 {"ior", number("inputs:thin_film_ior", 1.4f)},
                                 {"texture", ""}};
      // OpenPBR's subsurface as a diffusion profile: the radius (a length in
      // the stage's units) times its scale per channel, the runtime's scale
      // counting tenths of a millimetre. Its colour is the surface's: a
      // connected image replaces the albedo, a constant takes the base
      // colour's place by the weight where no image gives the albedo.
      // (On a glass: of the share that does not transmit, whose colour is the layers' base colour.)
      const auto subsurface = [&](bool glass) {
        const float weight = std::clamp(number("inputs:subsurface_weight", 0.f), 0.f, 1.f);
        if (weight <= 0)
          return;
        const auto scale = attribute(shader, "inputs:subsurface_radius_scale", GfVec3f(1.f, .5f, .25f));
        const auto inside = attribute(shader, "inputs:subsurface_color", GfVec3f(.8f));
        const auto image = connected_image(shader, "inputs:subsurface_color", warnings);
        if (!glass && image.empty() && result["albedo_texture"].get<std::string>().empty())
          result["albedo"] = {color[0] + (inside[0] - color[0]) * weight, color[1] + (inside[1] - color[1]) * weight,
                              color[2] + (inside[2] - color[2]) * weight};
        const double metres = UsdGeomGetStageMetersPerUnit(prim.GetStage());
        result["subsurface"] = {
            {"diffusion_profile", true},
            {"weight", weight},
            {"radius", {scale[0], scale[1], scale[2]}},
            {"radius_scale", float(number("inputs:subsurface_radius", 1.f) * metres / 1e-4)},
            {"max_sample_radius", 16.f},
            {"anisotropy", std::clamp(number("inputs:subsurface_scatter_anisotropy", 0.f), -.9f, .9f)},
            {"transmittance", {1.f, 1.f, 1.f}},
            {"measurement_distance", 0.f},
            {"single_scattering_albedo", {.5f, .5f, .5f}},
            {"transmittance_texture", glass ? std::string() : image},
            {"thickness_texture", ""},
            {"single_scattering_texture", ""},
            {"radius_texture", ""}};
      };
      if (glass) {
        subsurface(true);
        auto &layers = result["extensions"]["openpbr"] = openpbr_layers(shader, "inputs:", true);
        layers["transmission_weight"] = std::clamp(transmission, 0.f, 1.f);
        const auto coat = connected_image(shader, "inputs:coat_weight", warnings);
        layers["weight_texture"] = coat.empty() ? connected_image(shader, "inputs:fuzz_weight", warnings) : coat;
        layers["tint_texture"] = connected_image(shader, "inputs:fuzz_color", warnings);
        layers["coat_texture"] = connected_image(shader, "inputs:coat_color", warnings);
        layers["coat_normal_texture"] = connected_image(shader, "inputs:geometry_coat_normal", warnings);
        layers["coat_tangent_texture"] = connected_image(shader, "inputs:geometry_coat_tangent", warnings);
        // A connected transmission_weight or transmission_scatter image is the map, its constant then one.
        if (const auto map = connected_image(shader, "inputs:transmission_weight", warnings); !map.empty()) {
          layers["transmission_texture"] = map;
          layers["transmission_weight"] = 1.f;
        }
        if (const auto map = connected_image(shader, "inputs:transmission_scatter", warnings); !map.empty()) {
          layers["scatter_texture"] = map;
          layers["transmission_scatter"] = {1.f, 1.f, 1.f};
        }
        return result;
      }
      subsurface(false);
      auto &layers = result["extensions"]["openpbr"] = openpbr_layers(shader, "inputs:", true);
      // One map holds both weights (coat in red, fuzz in green): a connected
      // coat_weight image, else fuzz_weight's.
      const auto coat = connected_image(shader, "inputs:coat_weight", warnings);
      const auto fuzz = connected_image(shader, "inputs:fuzz_weight", warnings);
      layers["weight_texture"] = coat.empty() ? fuzz : coat;
      // The fuzz's colour map is the tint map's colour.
      layers["tint_texture"] = connected_image(shader, "inputs:fuzz_color", warnings);
      // The specular and coat colours' maps (their alphas, which scale the
      // specular weight and the coat's anisotropy, are 1 in a colour image),
      // the coat's normal map and the tangent's (taken as a direction in the
      // texture's plane, red and green about a half).
      layers["specular_texture"] = connected_image(shader, "inputs:specular_color", warnings);
      layers["coat_texture"] = connected_image(shader, "inputs:coat_color", warnings);
      layers["coat_normal_texture"] = connected_image(shader, "inputs:geometry_coat_normal", warnings);
      layers["tangent_texture"] = connected_image(shader, "inputs:geometry_tangent", warnings);
      layers["coat_tangent_texture"] = connected_image(shader, "inputs:geometry_coat_tangent", warnings);
      const bool coated = layers.value("coat_weight", 0.f) > 0, fuzzed = layers.value("fuzz_weight", 0.f) > 0;
      if (coat.empty() ? !fuzz.empty() && coated : fuzzed && fuzz != coat)
        warnings.push_back("The coat and fuzz weights of " + prim.GetPath().GetString() +
                           " share one map (coat in red, fuzz in green): " + (coat.empty() ? fuzz : coat));
      return result;
    }
    Json material_json(const UsdPrim &prim, Json &warnings) {
      UsdPrim shader;
      if (auto material = UsdShadeMaterial(prim); material && prim.IsA<UsdShadeMaterial>()) {
        if (auto connected = material.ComputeSurfaceSource(TfToken("mdl")))
          shader = connected.GetPrim();
        else if (auto mtlx = material.ComputeSurfaceSource(TfToken("mtlx")))
          shader = mtlx.GetPrim();
      }
      if (shader && attribute(shader, "info:id", TfToken()) == TfToken("ND_open_pbr_surface_surfaceshader"))
        return openpbr_surface_json(prim, shader, warnings);
      if (!shader) {
        if (auto child = prim.GetChild(TfToken("Shader")))
          shader = child;
        else {
          for (auto child : prim.GetChildren())
            if (child.IsA<UsdShadeShader>() || child.GetName() == "Shader") {
              shader = child;
              break;
            }
        }
      }
      if (!shader)
        shader = prim;
      auto color = attribute(shader, "inputs:diffuse_color_constant", GfVec3f(0.7f));
      auto emission = attribute(shader, "inputs:emissive_color_constant", GfVec3f(0.0f));
      auto transmission = attribute(shader, "inputs:transmittance_color", GfVec3f(1.0f));
      auto source = attribute(shader, "info:mdl:sourceAsset", SdfAssetPath()).GetAssetPath();
      const bool translucent = source.find("Translucent") != std::string::npos;
      Json result = {
          {"id", prim.GetPath().GetString()},
          {"kind", translucent ? "translucent" : "opaque"},
          {"albedo", {color[0], color[1], color[2]}},
          {"roughness", attribute(shader, "inputs:reflection_roughness_constant", 0.5f)},
          {"metallic", attribute(shader, "inputs:metallic_constant", 0.0f)},
          {"opacity", attribute(shader, "inputs:opacity_constant", 1.0f)},
          {"use_legacy_alpha", attribute(shader, "inputs:use_legacy_alpha_state", true)},
          {"blend_enabled", attribute(shader, "inputs:blend_enabled", false)},
          {"blend_type", int(number_attribute(shader, "inputs:blend_type", 0, 10))},
          {"inverted_blend", attribute(shader, "inputs:inverted_blend", false)},
          {"alpha_test", int(number_attribute(shader, "inputs:alpha_test_type", 7, 7))},
          {"alpha_reference", int(number_attribute(shader, "inputs:alpha_test_reference_value", 0, 255))},
          {"emissive", {emission[0], emission[1], emission[2]}},
          {"emissive_intensity", attribute(shader, "inputs:enable_emission", false)
                                     ? attribute(shader, "inputs:emissive_intensity", 40.0f)
                                     : 0.0f},
          {"ior", attribute(shader, "inputs:ior_constant", 1.3f)},
          {"transmittance", {transmission[0], transmission[1], transmission[2]}},
          // AperturePBR_Translucent's body: a thin wall, or the distance over
          // which the transmittance colour is reached (Beer-Lambert).
          {"transmittance_distance", attribute(shader, "inputs:transmittance_measurement_distance", 1.0f)},
          {"thin_walled", attribute(shader, "inputs:thin_walled", false)},
          {"thin_wall_thickness", attribute(shader, "inputs:thin_wall_thickness", 1.0f)},
          {"use_diffuse_layer", attribute(shader, "inputs:use_diffuse_layer", false)},
          {"filter_mode", sampler_mode(shader, "inputs:filter_mode", 1)},
          {"wrap_mode_u", sampler_mode(shader, "inputs:wrap_mode_u", 3)},
          {"wrap_mode_v", sampler_mode(shader, "inputs:wrap_mode_v", 3)},
          {"albedo_texture",
           texture(shader, translucent ? "inputs:transmittance_texture" : "inputs:diffuse_texture", warnings)},
          {"normal_texture", texture(shader, "inputs:normalmap_texture", warnings)},
          {"normal_encoding", attribute(shader, "inputs:encoding", 0)},
          {"roughness_texture", texture(shader, "inputs:reflectionroughness_texture", warnings)},
          {"metallic_texture", texture(shader, "inputs:metallic_texture", warnings)},
          {"emissive_texture", texture(shader, "inputs:emissive_mask_texture", warnings)}};
      // AperturePBR's height map and its depths below and above the surface
      // (RTX Remix's defaults 0.05 and 0), kept only with a map so other
      // materials keep their hashes.
      if (!translucent) {
        if (auto height = texture(shader, "inputs:height_texture", warnings); !height.empty()) {
          result["height_texture"] = height;
          result["displace_in"] = std::min(std::fabs(attribute(shader, "inputs:displace_in", 0.05f)), 65504.f);
          result["displace_out"] = std::clamp(attribute(shader, "inputs:displace_out", 0.0f), 0.f, 65504.f);
        }
      }
      // AperturePBR's thin film, with OpenRemix's iridescence attributes
      // (openremix:iridescence:*, outside the MDL inputs). OpenRemix also
      // reads the film on AperturePBR_Translucent, which has none of its own.
      if (attribute(shader, "inputs:enable_thin_film", false))
        result["iridescence"] = {
            {"thickness", attribute(shader, "inputs:thin_film_thickness_constant", 200.0f)},
            {"from_alpha", attribute(shader, "inputs:thin_film_thickness_from_albedo_alpha", false)},
            {"strength", attribute(shader, "openremix:iridescence:strength", 1.0f)},
            {"ior", attribute(shader, "openremix:iridescence:filmIor", 1.5f)},
            {"texture", texture(shader, "openremix:iridescence:thicknessTexture", warnings)},
            {"min", attribute(shader, "openremix:iridescence:thicknessMin", 100.0f)},
            {"max", attribute(shader, "openremix:iridescence:thicknessMax", 800.0f)},
            {"flow_amplitude", attribute(shader, "openremix:iridescence:flowAmplitude", 0.0f)},
            {"flow_scale", attribute(shader, "openremix:iridescence:flowScale", 1.0f)},
            {"flow_speed", attribute(shader, "openremix:iridescence:flowSpeed", 0.1f)},
            {"structural", attribute(shader, "openremix:iridescence:structural", 0.0f)}};
      // RTX Remix's subsurface inputs, with OpenRemix's weight outside them
      // (openremix:subsurface:weight). Under a profile the unauthored colour
      // leaves the albedo as it is, where RTX Remix's grey would replace it.
      const bool profile = attribute(shader, "inputs:subsurface_diffusion_profile", false);
      const float measurement = attribute(shader, "inputs:subsurface_measurement_distance", 0.0f),
                  weight = attribute(shader, "openremix:subsurface:weight", 1.0f);
      if (!translucent && (profile || measurement > 0) && weight > 0) {
        const auto vector = [](const GfVec3f &v) { return Json::array({v[0], v[1], v[2]}); };
        const float neutral = profile ? 1.f : .5f;
        result["subsurface"] = {
            {"diffusion_profile", profile},
            {"weight", weight},
            {"radius", vector(attribute(shader, "inputs:subsurface_radius", GfVec3f(.5f)))},
            {"radius_scale", attribute(shader, "inputs:subsurface_radius_scale", 1.0f)},
            {"max_sample_radius", attribute(shader, "inputs:subsurface_max_sample_radius", 16.0f)},
            {"anisotropy", attribute(shader, "inputs:subsurface_volumetric_anisotropy", 0.0f)},
            {"transmittance", vector(attribute(shader, "inputs:subsurface_transmittance_color", GfVec3f(neutral)))},
            {"measurement_distance", measurement},
            {"single_scattering_albedo",
             vector(attribute(shader, "inputs:subsurface_single_scattering_albedo", GfVec3f(.5f)))},
            {"transmittance_texture", texture(shader, "inputs:subsurface_transmittance_texture", warnings)},
            {"thickness_texture", texture(shader, "inputs:subsurface_thickness_texture", warnings)},
            {"single_scattering_texture", texture(shader, "inputs:subsurface_single_scattering_texture", warnings)},
            {"radius_texture", texture(shader, "inputs:subsurface_radius_texture", warnings)}};
      }
      // OpenRemix's material extensions (remix_native_ext.h), authored as
      // openremix:* attributes outside the MDL inputs. Each is read only where
      // its attributes are authored, and only where the runtime accepts it:
      // otherwise it is left out with a warning, and the material still loads.
      const auto authored = [&](const std::string &name) {
        const auto attr = shader.GetAttribute(TfToken(name));
        return attr && attr.HasAuthoredValue();
      };
      const auto vec2 = [](const GfVec2f &v) { return Json::array({v[0], v[1]}); };
      const auto vec3 = [](const GfVec3f &v) { return Json::array({v[0], v[1], v[2]}); };
      const auto skip = [&](const char *what, const char *why) {
        warnings.push_back(std::string("Ignored ") + what + " on " + prim.GetPath().GetString() + ": " + why);
      };
      const bool film = result.contains("iridescence");
      Json extensions = Json::object();
      if (!translucent) {
        if (authored("openremix:metal:color"))
          extensions["metal_color"] = vec3(attribute(shader, "openremix:metal:color", GfVec3f(1.f)));
        for (const char *map : {"roughness", "metallic"}) {
          const std::string base = std::string("openremix:remap:") + map + ":";
          bool any = false;
          for (const char *field : {"channel", "invert", "curve", "exponent", "bias", "scale"})
            any = any || authored(base + field);
          if (any)
            extensions["remap"][map] = {{"channel", int(number_attribute(shader, (base + "channel").c_str(), 0, 3))},
                                        {"invert", attribute(shader, (base + "invert").c_str(), false)},
                                        {"curve", int(number_attribute(shader, (base + "curve").c_str(), 0, 1))},
                                        {"exponent", attribute(shader, (base + "exponent").c_str(), 1.0f)},
                                        {"bias", attribute(shader, (base + "bias").c_str(), 0.0f)},
                                        {"scale", attribute(shader, (base + "scale").c_str(), 1.0f)}};
        }
        // OpenPBR's layers: read where any is authored, the others at
        // OpenPBR's defaults.
        for (const auto &attr : shader.GetAttributes())
          if (attr.GetName().GetString().rfind("openremix:openpbr:", 0) == 0 && attr.HasAuthoredValue()) {
            extensions["openpbr"] = openpbr_layers(shader, "openremix:openpbr:", false);
            extensions["openpbr"]["weight_texture"] = texture(shader, "openremix:openpbr:weightTexture", warnings);
            extensions["openpbr"]["tint_texture"] = texture(shader, "openremix:openpbr:tintTexture", warnings);
            for (const auto &[key, name] :
                 {std::pair{"specular_texture", "openremix:openpbr:specularTexture"},
                  std::pair{"coat_texture", "openremix:openpbr:coatTexture"},
                  std::pair{"roughness_texture", "openremix:openpbr:roughnessTexture"},
                  std::pair{"coat_normal_texture", "openremix:openpbr:coatNormalTexture"},
                  std::pair{"tangent_texture", "openremix:openpbr:tangentTexture"},
                  std::pair{"coat_tangent_texture", "openremix:openpbr:coatTangentTexture"},
                  std::pair{"index_texture", "openremix:openpbr:indexTexture"},
                  std::pair{"transmission_texture", "openremix:openpbr:transmissionTexture"},
                  std::pair{"scatter_texture", "openremix:openpbr:scatterTexture"}})
              extensions["openpbr"][key] = texture(shader, name, warnings);
            break;
          }
        if (authored("openremix:roughness:blurLod"))
          extensions["pbr_blur"] = attribute(shader, "openremix:roughness:blurLod", 0.0f);
        if (attribute(shader, "openremix:paint:finish", false))
          extensions["paint_finish"] = true;
        if (authored("openremix:directSpecular"))
          extensions["direct_specular"] = attribute(shader, "openremix:directSpecular", true);
        const auto gradient = texture(shader, "openremix:gradient:texture", warnings);
        if (!gradient.empty()) {
          const auto range = attribute(shader, "openremix:gradient:bloodRange", GfVec2f(0.f, 1.f));
          if (film)
            skip("gradient map", "a gradient map cannot share a material with a thin film");
          else if (!(range[0] < range[1]))
            skip("gradient map", "openremix:gradient:bloodRange must rise");
          else
            extensions["gradient"] = {
                {"texture", gradient},
                {"detail_texture", texture(shader, "openremix:gradient:detailTexture", warnings)},
                {"burn_texture", texture(shader, "openremix:gradient:burnTexture", warnings)},
                {"skin_row", attribute(shader, "openremix:gradient:skinRow", 0.25f)},
                {"cloth_row", attribute(shader, "openremix:gradient:clothRow", 0.75f)},
                {"sprite_offset", vec2(attribute(shader, "openremix:gradient:spriteOffset", GfVec2f(0.f)))},
                {"detail_u", vec2(attribute(shader, "openremix:gradient:detailU", GfVec2f(1.f, 0.f)))},
                {"detail_v", vec2(attribute(shader, "openremix:gradient:detailV", GfVec2f(0.f, 1.f)))},
                {"blood_color", vec3(attribute(shader, "openremix:gradient:bloodColor", GfVec3f(.5f, 0.f, 0.f)))},
                {"blood_range", vec2(range)},
                {"burn_strength", attribute(shader, "openremix:gradient:burnStrength", 0.0f)}};
        }
        const auto mask = texture(shader, "openremix:blendModulation:mask", warnings);
        if (!mask.empty()) {
          if (film || extensions.contains("gradient"))
            skip("blend modulation", "blend modulation cannot share a material with a thin film or a gradient map");
          else
            extensions["blend_modulation"] = {
                {"mask", mask},
                {"u", vec3(attribute(shader, "openremix:blendModulation:uRow", GfVec3f(1.f, 0.f, 0.f)))},
                {"v", vec3(attribute(shader, "openremix:blendModulation:vRow", GfVec3f(0.f, 1.f, 0.f)))}};
        }
      } else {
        // A measured body (no thin wall): water whose depth fades to its colour.
        const bool thin = attribute(shader, "inputs:thin_walled", false);
        const float distance = attribute(shader, "inputs:transmittance_measurement_distance", 1.0f),
                    wall = attribute(shader, "inputs:thin_wall_thickness", 1.0f);
        if (authored("openremix:fog:end")) {
          const float start = attribute(shader, "openremix:fog:start", 0.0f),
                      end = attribute(shader, "openremix:fog:end", 0.0f);
          if (thin || !(distance > 0))
            skip("translucent fog", "fog needs a body: thin-walled off and a measurement distance above zero");
          else if (film)
            skip("translucent fog", "fog cannot share a material with a thin film");
          else if (!(end > 0) || !(start < end))
            skip("translucent fog", "openremix:fog:end must be above zero and above openremix:fog:start");
          else
            extensions["translucent_fog"] = {
                {"start", start},
                {"end", end},
                {"refract_tint", vec3(attribute(shader, "openremix:fog:refractTint", GfVec3f(1.f)))}};
        }
        if (authored("openremix:transmittance:scroll")) {
          if (!thin || !(wall > 0) || !(distance > 0))
            skip("transmittance scroll",
                 "scrolling needs a thin wall with a thickness and a measurement distance above zero");
          else
            extensions["transmittance_scroll"] =
                vec2(attribute(shader, "openremix:transmittance:scroll", GfVec2f(0.f)));
        }
      }
      if (!extensions.empty())
        result["extensions"] = extensions;
      return result;
    }
    int element_index(const TfToken &interpolation, int face, int corner, int vertex) {
      if (interpolation == UsdGeomTokens->constant)
        return 0;
      if (interpolation == UsdGeomTokens->uniform)
        return face;
      if (interpolation == UsdGeomTokens->faceVarying)
        return corner;
      return vertex;
    }
    // Project onto the dominant plane so concave polygon faces can be ear-clipped.
    std::vector<std::array<int, 3>> triangulate(const VtVec3fArray &points, const VtIntArray &indices, int start,
                                                int count) {
      std::vector<std::array<int, 3>> triangles;
      if (count < 3)
        return triangles;
      GfVec3f normal(0);
      for (int i = 0; i < count; ++i)
        normal += GfCross(points[indices[start + i]], points[indices[start + (i + 1) % count]]);
      int axis = 0;
      if (std::abs(normal[1]) > std::abs(normal[axis]))
        axis = 1;
      if (std::abs(normal[2]) > std::abs(normal[axis]))
        axis = 2;
      int x = (axis + 1) % 3, y = (axis + 2) % 3;
      auto cross = [&](int a, int b, int c) {
        const auto &pa = points[indices[start + a]];
        const auto &pb = points[indices[start + b]];
        const auto &pc = points[indices[start + c]];
        return (pb[x] - pa[x]) * (pc[y] - pa[y]) - (pb[y] - pa[y]) * (pc[x] - pa[x]);
      };
      const float sign = normal[axis] >= 0 ? 1.f : -1.f;
      std::vector<int> corners;
      for (int i = 0; i < count; ++i)
        corners.push_back(i);
      while (corners.size() > 3) {
        bool found = false;
        for (size_t i = 0; i < corners.size(); ++i) {
          int a = corners[(i + corners.size() - 1) % corners.size()], b = corners[i],
              c = corners[(i + 1) % corners.size()];
          if (cross(a, b, c) * sign <= 1e-12f)
            continue;
          bool contains = false;
          for (int p : corners) {
            if (p == a || p == b || p == c)
              continue;
            if (cross(a, b, p) * sign >= 0 && cross(b, c, p) * sign >= 0 && cross(c, a, p) * sign >= 0) {
              contains = true;
              break;
            }
          }
          if (contains)
            continue;
          triangles.push_back({start + a, start + b, start + c});
          corners.erase(corners.begin() + i);
          found = true;
          break;
        }
        // Degenerate or self-intersecting: what is left as a fan, as RTX Remix
        // triangulates every polygon. One such face must not lose the mesh.
        if (!found) {
          for (size_t i = 1; i + 2 < corners.size(); ++i)
            triangles.push_back({start + corners[0], start + corners[i], start + corners[i + 1]});
          corners.erase(corners.begin() + 1, corners.end() - 2);
        }
      }
      triangles.push_back({start + corners[0], start + corners[1], start + corners[2]});
      return triangles;
    }
    Json light_json(const UsdPrim &prim, const GfMatrix4d &world, Json &warnings) {
      const auto path = prim.GetPath().GetString();
      const auto lightValue = [&](const char *name, auto fallback) {
        const auto attr = light_attribute(prim, name);
        if (attr)
          attr.Get(&fallback);
        return fallback;
      };
      auto color = lightValue("color", GfVec3f(1));
      const auto cookie_up = attribute(prim, "inputs:remix:cookie:up", GfVec3f(0, 0, 1));
      if (lightValue("enableColorTemperature", false))
        color = GfCompMult(color, UsdLuxBlackbodyTemperatureAsRgb(lightValue("colorTemperature", 6500.f)));
      return {{"id", path},
              {"source_path", source_path(prim)},
              {"type", prim.GetTypeName().GetString()},
              {"transform", matrix_json(world)},
              {"color", {color[0], color[1], color[2]}},
              {"intensity", lightValue("intensity", 1.f) * std::pow(2.f, lightValue("exposure", 0.f))},
              {"radius", lightValue("radius", 0.5f)},
              {"width", lightValue("width", 1.f)},
              {"height", lightValue("height", 1.f)},
              {"length", lightValue("length", 1.f)},
              {"angle", lightValue("angle", 0.53f)},
              {"cone_angle", lightValue("shaping:cone:angle", 180.f)},
              {"cone_softness", lightValue("shaping:cone:softness", 0.f)},
              {"focus", lightValue("shaping:focus", 0.f)},
              {"texture", texture(prim, "inputs:texture:file", warnings)},
              // UsdLuxShapingAPI's IES profile, and OpenRemix's light cookie
              // (usd/capture_writer.cpp; remixapi_LightInfoCookieEXT).
              {"ies", texture(prim, "inputs:shaping:ies:file", warnings)},
              {"cookie", texture(prim, "inputs:remix:cookie:texture", warnings)},
              {"cookie_up", {cookie_up[0], cookie_up[1], cookie_up[2]}},
              {"cookie_fov", attribute(prim, "inputs:remix:cookie:fov", 0.f)}};
    }

  } // namespace

  UsdAttribute light_attribute(const UsdPrim &prim, const char *name) {
    const auto current = prim.GetAttribute(TfToken(std::string("inputs:") + name));
    return current.IsAuthored() ? current : prim.GetAttribute(TfToken(name));
  }
  std::string resolved_texture_path(const UsdPrim &prim, const char *name) {
    Json warnings = Json::array();
    return texture(prim, name, warnings);
  }
  Json compose_material(const UsdPrim &prim) {
    Json warnings = Json::array();
    auto result = material_json(prim, warnings);
    result["warnings"] = warnings;
    return result;
  }
  // Remix mods author replacements as `over "mesh_<hash>"` with defined
  // children (lights, meshes). The default predicate requires every ancestor
  // to be defined and would prune those subtrees; typeless overs compose as
  // plain transforms.
  Usd_PrimFlagsPredicate traversal() {
    return UsdTraverseInstanceProxies(UsdPrimIsActive && UsdPrimIsLoaded && !UsdPrimIsAbstract);
  }
  namespace {
    // An emitter of the runtime's fire, smoke or steam (docs/features/usd-mods.md):
    // an Xform that authors openremix:flow:kind. Null: this prim is none.
    Json emitter_json(const UsdPrim &prim, const GfMatrix4d &world, Json &warnings) {
      const auto kind = attribute(prim, "openremix:flow:kind", TfToken()).GetString();
      if (kind.empty() || !attribute(prim, "openremix:flow:enabled", true))
        return nullptr;
      if (kind != "fire" && kind != "smoke" && kind != "steam") {
        warnings.push_back(prim.GetPath().GetString() + ": openremix:flow:kind \"" + kind +
                           "\" is not fire, smoke or steam");
        return nullptr;
      }
      const auto number = [&](const char *name, float fallback, float low, float high) {
        const float value = attribute(prim, name, fallback);
        return std::isfinite(value) ? std::clamp(value, low, high) : fallback;
      };
      const auto velocity = attribute(prim, "openremix:flow:velocity", GfVec3f(0));
      return {{"id", prim.GetPath().GetString()},
              {"transform", matrix_json(world)},
              {"kind", kind},
              {"radius", number("openremix:flow:radius", 10, 1e-4f, 1e6f)},
              {"strength", number("openremix:flow:strength", 1, 0, 4)},
              {"shade", number("openremix:flow:shade", kind == "smoke" ? .3f : 1.f, 0, 1)},
              {"distance", number("openremix:flow:distance", 40, 1, 1000)},
              {"velocity", {velocity[0], velocity[1], velocity[2]}}};
    }
  } // namespace
  Json compose_lights(const UsdStageRefPtr &stage, uint64_t revision) {
    Json result{{"revision", revision}, {"lights", Json::array()}, {"warnings", Json::array()}};
    UsdGeomXformCache transforms(UsdTimeCode::EarliestTime());
    for (auto prim : UsdPrimRange::Stage(stage, traversal())) {
      // Mesh emitters take the geometry branch in compose_scene as well.
      if (!UsdLuxLightAPI(prim) || prim.IsA<UsdGeomMesh>() ||
          UsdGeomImageable(prim).ComputeVisibility() == UsdGeomTokens->invisible)
        continue;
      result["lights"].push_back(light_json(prim, transforms.GetLocalToWorldTransform(prim), result["warnings"]));
    }
    return result;
  }
  namespace {
    Json mesh_json(const ComposedMesh &mesh) {
      Json parts = Json::array();
      for (const auto &surface : mesh.surfaces) {
        Json part{{"material", surface.material},
                  {"category_flags", surface.categoryFlags},
                  {"vertices", Json::array()},
                  {"indices", Json::array()}};
        const size_t corners = surface.vertices.size() / 8;
        auto &vertices = part["vertices"];
        auto &indices = part["indices"];
        for (size_t i = 0; i < corners; ++i) {
          const float *v = surface.vertices.data() + i * 8;
          vertices.push_back({v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]});
          indices.push_back(i);
        }
        if (surface.influences) {
          part["influences"] = surface.influences;
          part["joint_indices"] = surface.jointIndices;
          part["joint_weights"] = surface.jointWeights;
        }
        if (!surface.colors.empty())
          part["colors"] = surface.colors;
        parts.push_back(std::move(part));
      }
      Json transform = Json::array();
      for (const double value : mesh.transform)
        transform.push_back(value);
      return {{"id", mesh.id},
              {"source_path", mesh.sourcePath},
              {"transform", std::move(transform)},
              {"surfaces", std::move(parts)},
              {"skinned", mesh.skinned},
              {"skeleton", mesh.skeleton},
              {"double_sided", mesh.doubleSided},
              {"alpha_state", mesh.alphaState},
              {"ignore_alpha", mesh.ignoreAlpha},
              {"alpha_blend_to_cutout", mesh.alphaBlendToCutout}};
    }
  } // namespace
  Json compose_scene(const UsdStageRefPtr &stage, uint64_t revision, const ComposeScope &scope) {
    Json result{{"revision", revision},
                {"meshes", Json::array()},
                {"materials", Json::array()},
                {"lights", Json::array()},
                {"emitters", Json::array()},
                {"cameras", Json::array()},
                {"warnings", Json::array()},
                {"up_axis", UsdGeomGetStageUpAxis(stage).GetString()},
                {"meters_per_unit", UsdGeomGetStageMetersPerUnit(stage)}};
    const auto time = UsdTimeCode::EarliestTime();
    UsdGeomXformCache transforms(time);
    SceneSkinning skinning(transforms);
    CaptureCategories categories(stage, result["warnings"]);
    result["category_sources"] = categories.sources();
    std::set<std::string> materials;
    // Guards the JSON below while meshes compose in parallel (ComposeScope::meshSink).
    std::mutex shared;
    const auto warn = [&](const std::string &text) {
      std::lock_guard lock(shared);
      result["warnings"].push_back(text);
    };
    // copies: none, the mesh once at `world`; else a PointInstancer's
    // prototype mesh (world: its place in its prototype), composed once and
    // emitted at world * each copy, as instances of the same geometry.
    const auto compose_mesh = [&](const UsdPrim &prim, const GfMatrix4d &world,
                                  const std::vector<GfMatrix4d> &copies = {},
                                  const std::vector<float> &distances = {}) {
      const auto path = prim.GetPath().GetString();
      const UsdGeomMesh mesh(prim);
      try {
        VtVec3fArray points, normals;
        VtIntArray indices, counts, holes;
        mesh.GetPointsAttr().Get(&points, time);
        mesh.GetFaceVertexIndicesAttr().Get(&indices, time);
        mesh.GetFaceVertexCountsAttr().Get(&counts, time);
        mesh.GetNormalsAttr().Get(&normals, time);
        mesh.GetHoleIndicesAttr().Get(&holes, time);
        std::string reason;
        if (!UsdGeomMesh::ValidateTopology(indices, counts, points.size(), &reason))
          throw std::runtime_error(reason);
        auto normal_interpolation = mesh.GetNormalsInterpolation();
        auto normal_primvar = UsdGeomPrimvarsAPI(mesh).GetPrimvar(TfToken("normals"));
        if (normal_primvar && normal_primvar.ComputeFlattened(&normals, time))
          normal_interpolation = normal_primvar.GetInterpolation();
        std::string skeleton;
        // A replacement's joint indices name the bones of the draw it
        // replaces, whatever its skeleton (dxvk-remix UsdMeshImporter).
        VtIntArray joints;
        VtFloatArray jointWeights;
        int influences = 0;
        bool everyVertex = true;
        if (scope.hostBones) {
          const UsdSkelBindingAPI binding(prim);
          const auto jointPrimvar = binding.GetJointIndicesPrimvar();
          const auto weightPrimvar = binding.GetJointWeightsPrimvar();
          if (jointPrimvar.HasValue() && weightPrimvar.HasValue() && jointPrimvar.ComputeFlattened(&joints, time) &&
              weightPrimvar.ComputeFlattened(&jointWeights, time)) {
            influences = jointPrimvar.GetElementSize();
            everyVertex = jointPrimvar.GetInterpolation() != UsdGeomTokens->constant;
            if (influences < 1 || joints.size() != jointWeights.size() ||
                joints.size() != size_t(influences) * (everyVertex ? points.size() : 1)) {
              warn(path + ": joint influences do not match its points; not skinned");
              influences = 0;
            }
          }
        } else {
          try {
            skeleton = skinning.deform(mesh, points, normals, normal_interpolation, indices, counts);
          } catch (const std::exception &error) {
            warn(path + ": " + error.what() + "; showing undeformed geometry");
          }
        }
        VtVec2fArray uv;
        auto st = UsdGeomPrimvarsAPI(mesh).GetPrimvar(TfToken("st"));
        if (st)
          st.ComputeFlattened(&uv, time);
        const auto color_primvar = UsdGeomPrimvarsAPI(mesh).FindPrimvarWithInheritance(TfToken("displayColor"));
        const auto opacity_primvar = UsdGeomPrimvarsAPI(mesh).FindPrimvarWithInheritance(TfToken("displayOpacity"));
        VtVec3fArray colors;
        VtFloatArray opacities;
        if (color_primvar)
          color_primvar.ComputeFlattened(&colors, time);
        if (opacity_primvar)
          opacity_primvar.ComputeFlattened(&opacities);
        auto binding = UsdShadeMaterialBindingAPI(prim).ComputeBoundMaterial();
        std::map<int, UsdShadeMaterial> face_materials;
        for (auto subset : UsdGeomSubset::GetGeomSubsets(mesh, UsdGeomTokens->face, TfToken("materialBind"))) {
          VtIntArray faces;
          subset.GetIndicesAttr().Get(&faces, time);
          auto bound = UsdShadeMaterialBindingAPI(subset.GetPrim()).ComputeBoundMaterial();
          for (int face : faces)
            face_materials[face] = bound;
        }
        std::map<std::string, ComposedSurface> surfaces;
        auto surface_of = [&](const UsdShadeMaterial &material) -> ComposedSurface & {
          std::string material_id = material ? material.GetPath().GetString() : "default";
          auto found = surfaces.find(material_id);
          if (found != surfaces.end())
            return found->second;
          auto &added = surfaces[material_id];
          added.material = material_id;
          std::lock_guard lock(shared);
          if (material && materials.insert(material_id).second)
            result["materials"].push_back(material_json(material.GetPrim(), result["warnings"]));
          added.categoryFlags = categories.flags(prim, material);
          return added;
        };
        const bool leftHanded = attribute(prim, "orientation", UsdGeomTokens->rightHanded) == UsdGeomTokens->leftHanded;
        // Read once: this runs per corner of millions, where asking USD for an
        // interpolation, or a non-const VtArray for an element, is what costs.
        const auto uv_interpolation = st ? st.GetInterpolation() : TfToken();
        const auto color_interpolation = color_primvar ? color_primvar.GetInterpolation() : TfToken();
        const auto opacity_interpolation = opacity_primvar ? opacity_primvar.GetInterpolation() : TfToken();
        const GfVec3f *point_values = points.cdata(), *normal_values = normals.cdata(), *color_values = colors.cdata();
        const GfVec2f *uv_values = uv.cdata();
        const int *index_values = indices.cdata(), *joint_values = joints.cdata();
        const float *weight_values = jointWeights.cdata(), *opacity_values = opacities.cdata();
        const bool painted = !colors.empty() || !opacities.empty();
        const auto emit = [&](ComposedSurface &surface, size_t face, std::array<int, 3> triangle) {
          if (leftHanded)
            std::swap(triangle[1], triangle[2]);
          GfVec3f geometric(0);
          bool computed = false;
          for (int c : triangle) {
            const int vertex = index_values[c];
            const auto &point = point_values[vertex];
            GfVec3f normal;
            const auto n = element_index(normal_interpolation, face, c, vertex);
            if (n >= 0 && size_t(n) < normals.size()) {
              normal = normal_values[n];
            } else {
              if (!computed) {
                geometric = GfCross(point_values[index_values[triangle[1]]] - point_values[index_values[triangle[0]]],
                                    point_values[index_values[triangle[2]]] - point_values[index_values[triangle[0]]])
                                .GetNormalized();
                computed = true;
              }
              normal = geometric;
            }
            GfVec2f texcoord(0);
            const int u = element_index(uv_interpolation, face, c, vertex);
            if (u >= 0 && size_t(u) < uv.size())
              texcoord = uv_values[u];
            surface.vertices.insert(surface.vertices.end(), {point[0], point[1], point[2], normal[0], normal[1],
                                                             normal[2], texcoord[0], texcoord[1]});
            if (influences) {
              surface.influences = uint32_t(influences);
              const size_t first = everyVertex ? size_t(vertex) * influences : 0;
              for (int k = 0; k < influences; ++k) {
                surface.jointIndices.push_back(uint32_t(std::max(joint_values[first + k], 0)));
                surface.jointWeights.push_back(weight_values[first + k]);
              }
            }
            if (painted) {
              auto color = GfVec3f(1);
              float opacity = 1;
              const int ci = color_primvar ? element_index(color_interpolation, face, c, vertex) : -1;
              const int ai = opacity_primvar ? element_index(opacity_interpolation, face, c, vertex) : -1;
              if (ci >= 0 && size_t(ci) < colors.size())
                color = color_values[ci];
              if (ai >= 0 && size_t(ai) < opacities.size())
                opacity = opacity_values[ai];
              surface.colors.push_back(packed_color(color, opacity));
            }
          }
        };
        ComposedSurface *whole = nullptr; // Every face's, without subsets.
        int corner = 0;
        for (size_t face = 0; face < counts.size(); ++face) {
          const int count = counts[face], first = corner;
          corner += count;
          if (!holes.empty() && std::find(holes.begin(), holes.end(), int(face)) != holes.end())
            continue;
          if (!whole && face_materials.empty()) {
            whole = &surface_of(binding);
            whole->vertices.reserve(indices.size() * 8);
          }
          auto &surface = whole ? *whole : surface_of(face_materials.count(face) ? face_materials.at(face) : binding);
          if (count == 3)
            emit(surface, face, {first, first + 1, first + 2});
          else
            for (const auto &triangle : triangulate(points, indices, first, count))
              emit(surface, face, triangle);
        }
        ComposedMesh composed;
        composed.id = path;
        composed.sourcePath = source_path(prim);
        composed.skeleton = skeleton;
        for (int row = 0; row < 4; ++row)
          for (int col = 0; col < 4; ++col)
            composed.transform[row * 4 + col] = world[row][col];
        for (auto &entry : surfaces)
          composed.surfaces.push_back(std::move(entry.second));
        composed.skinned = !skeleton.empty() || influences > 0;
        composed.doubleSided = attribute(prim, "doubleSided", false);
        composed.alphaState = capture_alpha(prim);
        composed.ignoreAlpha = attribute(prim, "remix_category:ignore_alpha_channel", false);
        composed.alphaBlendToCutout = attribute(prim, "remix_category:alpha_blend_to_cutout", false);
        const auto emit_mesh = [&](ComposedMesh &&mesh) {
          if (scope.meshSink) {
            scope.meshSink(std::move(mesh));
          } else {
            std::lock_guard lock(shared);
            result["meshes"].push_back(mesh_json(mesh));
          }
        };
        if (copies.empty()) {
          emit_mesh(std::move(composed));
        } else {
          // Each copy its own id (an instance identity of its own), after the
          // mesh's path so it stays in the mesh's replacement.
          for (size_t k = 0; k < copies.size(); ++k) {
            ComposedMesh copy = k + 1 < copies.size() ? composed : std::move(composed);
            copy.id = path + ":instance" + std::to_string(k);
            copy.drawDistance = k < distances.size() ? distances[k] : 0;
            const GfMatrix4d placed = world * copies[k];
            for (int row = 0; row < 4; ++row)
              for (int col = 0; col < 4; ++col)
                copy.transform[row * 4 + col] = placed[row][col];
            emit_mesh(std::move(copy));
          }
        }
      } catch (const std::exception &error) {
        warn(path + ": " + error.what());
      }
    };
    struct Deferred {
      UsdPrim prim;
      GfMatrix4d world;
      std::vector<GfMatrix4d> copies;
      std::vector<float> distances;
    };
    std::vector<Deferred> deferred;
    const auto add_mesh = [&](const UsdPrim &prim, const GfMatrix4d &world, std::vector<GfMatrix4d> copies,
                              std::vector<float> distances = {}) {
      if (scope.meshSink)
        deferred.push_back({prim, world, std::move(copies), std::move(distances)});
      else
        compose_mesh(prim, world, copies, distances);
    };
    // A PointInstancer's meshes, at each of its points (remix mods scatter
    // grass and debris with them). Its prototypes are drawn only there.
    const auto add_instancer = [&](const UsdGeomPointInstancer &instancer, const GfMatrix4d &world) {
      const auto path = instancer.GetPath().GetString();
      SdfPathVector prototypes;
      instancer.GetPrototypesRel().GetForwardedTargets(&prototypes);
      VtIntArray protoIndices;
      instancer.GetProtoIndicesAttr().Get(&protoIndices, time);
      VtMatrix4dArray placements;
      if (prototypes.empty() || protoIndices.empty() ||
          !instancer.ComputeInstanceTransformsAtTime(&placements, time, time, UsdGeomPointInstancer::IncludeProtoXform,
                                                     UsdGeomPointInstancer::IgnoreMask) ||
          placements.size() != protoIndices.size()) {
        if (!protoIndices.empty())
          warn(path + ": point instancer's transforms could not be computed; not drawn");
        return;
      }
      const auto mask = instancer.ComputeMaskAtTime(time);
      std::vector<std::vector<GfMatrix4d>> copies(prototypes.size());
      // As Remix Plus: copies past remix:cullingRadius are not drawn (0 or not
      // authored: never culled), and from remix:fadeStartRadius on they thin
      // out, each copy leaving at a distance of its own between the two.
      float radius = 0, fade = 0;
      if (const auto authored = instancer.GetPrim().GetAttribute(TfToken("remix:cullingRadius")))
        authored.Get(&radius, time);
      if (const auto authored = instancer.GetPrim().GetAttribute(TfToken("remix:fadeStartRadius")))
        authored.Get(&fade, time);
      if (!(fade > 0) || fade > radius)
        fade = radius;
      std::vector<std::vector<float>> distances(prototypes.size());
      for (size_t i = 0; i < protoIndices.size(); ++i) {
        const int proto = protoIndices[i];
        if (proto < 0 || size_t(proto) >= prototypes.size() || (!mask.empty() && !mask[i]))
          continue;
        copies[size_t(proto)].push_back(placements[i] * world);
        const float spread = float((uint32_t(i) * 2654435769u) >> 8) / 16777216.f;
        distances[size_t(proto)].push_back(radius > 0 ? fade + (radius - fade) * spread : 0);
      }
      for (size_t p = 0; p < prototypes.size(); ++p) {
        if (copies[p].empty())
          continue;
        const auto prototype = stage->GetPrimAtPath(prototypes[p]);
        if (!prototype) {
          warn(path + ": point instancer prototype " + prototypes[p].GetString() + " not found");
          continue;
        }
        // Its meshes' places in the prototype (whose own transform the
        // placements include).
        const auto inverse = transforms.GetLocalToWorldTransform(prototype).GetInverse();
        for (auto mesh : UsdPrimRange(prototype, traversal()))
          if (UsdGeomMesh(mesh) && !UsdSkelBindingAPI(mesh).GetSkeletonRel().HasAuthoredTargets())
            add_mesh(mesh, transforms.GetLocalToWorldTransform(mesh) * inverse, copies[p], distances[p]);
      }
    };
    const auto range = UsdPrimRange::Stage(stage, traversal());
    for (auto it = range.begin(); it != range.end(); ++it) {
      const UsdPrim prim = *it;
      auto imageable = UsdGeomImageable(prim);
      if (imageable && imageable.ComputeVisibility() == UsdGeomTokens->invisible)
        continue;
      const auto path = prim.GetPath().GetString();
      const auto world = transforms.GetLocalToWorldTransform(prim);
      if (const UsdGeomPointInstancer instancer{prim}) {
        it.PruneChildren();
        add_instancer(instancer, world);
      } else if (UsdGeomMesh(prim)) {
        add_mesh(prim, world, {});
      } else if (auto light = UsdLuxLightAPI(prim)) {
        result["lights"].push_back(light_json(prim, world, result["warnings"]));
      } else if (auto camera = UsdGeomCamera(prim)) {
        result["cameras"].push_back({{"id", path},
                                     {"transform", matrix_json(world)},
                                     {"focal_length", attribute(prim, "focalLength", 50.f)},
                                     {"horizontal_aperture", attribute(prim, "horizontalAperture", 20.955f)}});
      } else if (auto emitter = emitter_json(prim, world, result["warnings"]); !emitter.is_null()) {
        result["emitters"].push_back(std::move(emitter));
      }
    }
    if (!deferred.empty()) {
      if (scope.progress)
        scope.progress->enter(LoadStage::Meshes, uint32_t(deferred.size()));
      std::atomic<size_t> next{0};
      const auto work = [&] {
        for (size_t i; (i = next++) < deferred.size();) {
          try {
            compose_mesh(deferred[i].prim, deferred[i].world, deferred[i].copies, deferred[i].distances);
          } catch (...) {
            // The sink's to report. Exceptions stay on their thread.
          }
          if (scope.progress)
            ++scope.progress->done;
        }
      };
      const unsigned threads = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 8u);
      std::vector<std::thread> pool;
      for (unsigned t = 1; t < threads && t < deferred.size(); ++t)
        pool.emplace_back(work);
      work();
      for (auto &thread : pool)
        thread.join();
    }
    result["skeletons"] = skinning.skeletons();
    return result;
  }
} // namespace remix::usd

#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// The optics behind the lens flares (postfx/lens_flare.h), on the CPU and
// without Vulkan: lens prescriptions, the ghosts a lens makes (light reflected
// back by one surface and forward again by another before it), and the tables
// the GPU traces them with. Lengths are millimetres. The optical axis is z,
// light travels toward +z, and the first surface's vertex is at z = 0.
namespace remix::postfx::optics {
  inline constexpr uint32_t maxSurfaces = 64, maxGhosts = 128, maxWavelengths = 7, angleCount = 16;
  // The frame is taken for a full-frame sensor: its larger side spans this.
  inline constexpr float sensorWidth = 36;

  // One row of a prescription: a spherical (or, with radius 0, flat) surface
  // and the medium behind it. The aperture stop is a row too: flat, in air.
  struct Surface {
    float radius = 0;    // positive: centred behind the surface
    float thickness = 0; // to the next surface; the last one's is not used (the sensor is at the focus)
    float index = 1;     // of the medium behind it, at 587.6 nm
    float abbe = 0;      // that medium's Abbe number; 0: no dispersion
    float semi = 0;      // clear radius
    bool stop = false;
  };
  struct Prescription {
    std::string name;
    float focal = 0; // the published focal length, 0 unknown
    std::vector<Surface> surfaces;
  };
  inline constexpr uint32_t builtinCount = 3;
  const Prescription &builtin(uint32_t index);
  // A prescription as text: a line per surface from the front, "radius
  // thickness index abbe diameter", the stop as "stop thickness diameter";
  // "name ..." and "#" comments are optional. False with `error` set if it
  // cannot be one.
  bool parse(std::string_view text, Prescription &result, std::string &error);

  // What a Model depends on besides its prescription.
  struct Settings {
    float coating = 1;             // 0: bare glass, 1: quarter-wave coatings, between: partly effective ones
    float coatingWavelength = 550; // nm, where they reflect least
    float coatingVariation = .15f; // surface to surface, a fraction of that wavelength
    float dispersion = 1;          // 1: the glasses' own
    float stop = 4;                // f-number; never wider than the lens opens
    uint32_t ghosts = 48;          // the brightest ones kept
    uint32_t wavelengths = 3;
    bool operator==(const Settings &) const = default;
  };
  // Where first-order (paraxial) optics puts the lens's focus.
  struct Paraxial {
    float focal = 0;     // focal length
    float backFocus = 0; // from the last surface to the focus
    float openStop = 0;  // the f-number with the stop fully open
  };
  Paraxial paraxial(const Prescription &lens);

  // A medium's index at a wavelength (nm): Cauchy's equation through its index
  // and Abbe number.
  double refractiveIndex(double index, double abbe, double wavelength, double dispersion = 1);
  // The reflectance between two media for unpolarized light arriving at
  // cosine `cosine`, behind a quarter-wave coating made for `coating` nm (0:
  // none) and as effective as `strength`. 1 past total reflection.
  double reflectance(double from, double to, double cosine, double wavelength, double coating, double strength = 1);

  // A ghost: light reflected back at surface `second`, then forward at `first`
  // (first < second).
  struct Ghost {
    uint32_t first = 0, second = 0;
    float energy = 0; // what it was ranked by
    // The share that every other surface lets through, per wavelength.
    std::array<float, maxWavelengths> transmission{};
    // The part of the entrance plane (z = 0) its light comes in by, for light
    // from angleCount directions evenly spaced in tangent from the axis to
    // Model::maxTangent: least and greatest x, greatest |y|. Empty: x1 <= x0.
    struct Bounds {
      float x0 = 0, x1 = 0, y = 0;
    };
    std::array<Bounds, angleCount> bounds{};
  };
  // Every two-reflection pair of a lens with `surfaces` refracting surfaces.
  constexpr uint32_t pairCount(uint32_t surfaces) { return surfaces * (surfaces - 1) / 2; }

  struct Model {
    struct Interface {
      float z = 0, radius = 0, semi = 0;
      float coating = 0; // nm; 0: none (a cemented surface, or the stop)
    };
    std::vector<Interface> surfaces;
    uint32_t stop = 0;
    float sensor = 0, focal = 0, maxTangent = 0;
    float coating = 0; // Settings::coating
    uint32_t wavelengths = 0;
    std::array<float, maxWavelengths> nanometres{};
    // Linear BT.709 weights of the wavelengths; each channel's sum to 1.
    std::array<std::array<float, 3>, maxWavelengths> colour{};
    // indices[k][i]: the medium in front of surface i; [surfaces.size()]: behind the last.
    std::array<std::array<float, maxSurfaces + 1>, maxWavelengths> indices{};
    std::vector<Ghost> ghosts; // brightest first
    uint32_t pairs = 0;        // how many there were to choose from
    // 1 / (the open pupil's area x the lens's transmission), per wavelength:
    // from a light's flux in its direct image to a ghost's irradiance.
    // The stop as a circle; the blades' smaller area is the GPU pass's.
    std::array<float, maxWavelengths> normalization{};
  };
  struct Ray {
    bool valid = false;    // false: it missed a surface or was totally reflected
    double x = 0, y = 0;   // on the sensor
    double clip = 0;       // the greatest distance from the axis as a fraction of a surface's clear radius
    double stop[3][2]{};   // on the stop at each pass, in its radii (one pass: the same thrice)
    double reflection = 0; // the product of its two reflectances
  };
  // Light with direction (tangent, 0, 1) entering the plane z = 0 at (x, y).
  // Mirrored by shaders/lens.glsl.
  Ray trace(const Model &model, uint32_t first, uint32_t second, uint32_t wavelength, double x, double y,
            double tangent);
  // Empty surfaces and an `error` if the prescription forms no image.
  Model build(const Prescription &lens, const Settings &settings, std::string &error);
} // namespace remix::postfx::optics

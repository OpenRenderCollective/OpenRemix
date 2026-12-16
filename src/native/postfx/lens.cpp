#include "postfx/lens.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <locale>
#include <sstream>

namespace remix::postfx::optics {
  namespace {
    constexpr double pi = 3.14159265358979;
    constexpr double lineD = 587.56, lineF = 486.13, lineC = 656.27; // nm
    Surface glass(float radius, float thickness, float index, float abbe, float diameter) {
      return {radius, thickness, index, abbe, diameter / 2, false};
    }
    Surface air(float radius, float thickness, float diameter) {
      return {radius, thickness, 1, 0, diameter / 2, false};
    }
    Surface stop(float thickness, float diameter) { return {0, thickness, 1, 0, diameter / 2, true}; }

    // The CIE 1931 colour matching functions (cmf.glsl's fit), in linear BT.709.
    std::array<double, 3> colourOf(double nm) {
      const auto lobe = [nm](double mean, double below, double above) {
        const double t = (nm - mean) / (nm < mean ? below : above);
        return std::exp(-.5 * t * t);
      };
      const double x =
          1.056 * lobe(599.8, 37.9, 31.0) + .362 * lobe(442.0, 16.0, 26.7) - .065 * lobe(501.1, 20.4, 26.2);
      const double y = .821 * lobe(568.8, 46.9, 40.5) + .286 * lobe(530.9, 16.3, 31.1);
      const double z = 1.217 * lobe(437.0, 11.8, 36.0) + .681 * lobe(459.0, 26.0, 13.8);
      return {3.2406 * x - 1.5372 * y - .4986 * z, -.9689 * x + 1.8758 * y + .0415 * z,
              .0557 * x - .2040 * y + 1.0570 * z};
    }
    // Traces a paraxial ray at height 1, parallel to the axis: its slope
    // behind the last surface, and its heights at the surfaces.
    struct ParaxialRay {
      double slope = 0, height = 0;
      std::vector<double> heights;
    };
    ParaxialRay paraxialRay(const std::vector<Surface> &surfaces) {
      ParaxialRay ray{0, 1, {}};
      double index = 1;
      for (size_t i = 0; i < surfaces.size(); ++i) {
        const auto &s = surfaces[i];
        ray.heights.push_back(ray.height);
        const double curvature = s.radius != 0 ? 1. / s.radius : 0;
        ray.slope = (index * ray.slope - ray.height * (s.index - index) * curvature) / s.index;
        index = s.index;
        if (i + 1 < surfaces.size())
          ray.height += ray.slope * s.thickness;
      }
      return ray;
    }
    // A fixed value in -1..1 per surface, so that its coating differs from its neighbours'.
    double variation(size_t surface) {
      const double t = double(surface + 1) * .61803398875;
      return 2 * (t - std::floor(t)) - 1;
    }
  } // namespace

  // Designs from W. J. Smith's Modern Lens Design (1992), as scaled in the pbrt
  // renderer's lens files (pbrt-v4-scenes/lenses). Those give indices only: the
  // Abbe numbers are the nearest catalogue glasses'.
  const Prescription &builtin(uint32_t index) {
    static const std::array<Prescription, builtinCount> lenses = {{
        // Tronnier, US patent 2,673,491; p. 312.
        {"Double Gauss 50 mm f/2",
         50,
         {glass(29.475f, 3.76f, 1.67f, 47.1f, 25.2f), air(84.83f, .12f, 25.2f),
          glass(19.275f, 4.025f, 1.67f, 47.1f, 23), glass(40.77f, 3.275f, 1.699f, 30.1f, 23), air(12.75f, 5.705f, 18),
          stop(4.5f, 17.1f), glass(-14.495f, 1.18f, 1.603f, 38, 17), glass(40.77f, 6.065f, 1.658f, 57.3f, 20),
          air(-20.385f, .19f, 20), glass(437.065f, 3.22f, 1.717f, 48, 20), air(-39.73f, 0, 20)}},
        // Nakamura; p. 360.
        {"Wide angle 22 mm",
         22,
         {glass(35.98738f, 1.21638f, 1.54f, 59.7f, 23.716f), air(11.69718f, 9.9957f, 17.996f),
          glass(13.08714f, 5.12622f, 1.772f, 49.6f, 12.364f), glass(-22.63294f, 1.76924f, 1.617f, 36.6f, 9.812f),
          air(71.05802f, .8184f, 9.152f), stop(2.27766f, 8.756f), glass(-9.58584f, 2.43254f, 1.617f, 36.6f, 8.184f),
          air(-11.28864f, .11506f, 9.152f), glass(-166.7765f, 3.09606f, 1.713f, 53.8f, 10.648f),
          glass(-7.5911f, 1.32682f, 1.805f, 25.4f, 11.44f), air(-16.7662f, 3.98068f, 12.276f),
          glass(-7.70286f, 1.21638f, 1.617f, 36.6f, 13.42f), air(-11.97328f, 0, 17.996f)}},
        // Sigler's super achromat telephoto; p. 175.
        {"Telephoto 250 mm f/5.6",
         250,
         {glass(54.6275f, 12.52f, 1.529f, 77, 47.5f), glass(-86.365f, 3.755f, 1.599f, 39.2f, 44.5f),
          air(271.7625f, 2.8175f, 41.5f), stop(67.4125f, 40.5f), glass(-32.13f, 3.755f, 1.613f, 44.3f, 31.5f),
          glass(49.5325f, 12.52f, 1.603f, 38, 33.5f), air(-50.945f, 0, 37)}},
    }};
    return lenses[std::min(index, builtinCount - 1)];
  }

  bool parse(std::string_view text, Prescription &result, std::string &error) {
    Prescription lens;
    std::istringstream lines{std::string(text)};
    std::string line;
    unsigned number = 0, stops = 0;
    const auto fail = [&](const std::string &what) {
      error = "line " + std::to_string(number) + ": " + what;
      return false;
    };
    while (std::getline(lines, line)) {
      ++number;
      if (const auto comment = line.find('#'); comment != std::string::npos)
        line.resize(comment);
      std::istringstream words(line);
      words.imbue(std::locale::classic());
      std::string first;
      if (!(words >> first))
        continue;
      if (first == "name") {
        std::getline(words >> std::ws, lens.name);
        while (!lens.name.empty() && std::isspace(static_cast<unsigned char>(lens.name.back())))
          lens.name.pop_back();
        continue;
      }
      Surface s;
      float diameter = 0;
      if (first == "stop") {
        s.stop = true;
        ++stops;
        if (!(words >> s.thickness >> diameter))
          return fail("expected \"stop thickness diameter\"");
      } else {
        std::istringstream radius(first);
        radius.imbue(std::locale::classic());
        if (!(radius >> s.radius) || !radius.eof() || !(words >> s.thickness >> s.index >> s.abbe >> diameter))
          return fail("expected \"radius thickness index abbe diameter\"");
      }
      std::string extra;
      if (words >> extra)
        return fail("more values than expected");
      s.semi = diameter / 2;
      if (!std::isfinite(s.radius) || !std::isfinite(s.thickness) || !std::isfinite(s.semi) || s.thickness < 0 ||
          !(s.semi > 0))
        return fail("a thickness is negative or a diameter is not positive");
      if (!(s.index >= 1 && s.index <= 4) || !(s.abbe >= 0 && s.abbe < 1000))
        return fail("the index must be 1 to 4 and the Abbe number 0 to 1000");
      if (s.radius != 0 && s.semi > std::abs(s.radius))
        return fail("the diameter is wider than the surface's sphere");
      if (s.stop && !lens.surfaces.empty() && lens.surfaces.back().index != 1)
        return fail("the stop must be in air");
      lens.surfaces.push_back(s);
      if (lens.surfaces.size() > maxSurfaces)
        return fail("more than " + std::to_string(maxSurfaces) + " surfaces");
    }
    if (stops != 1) {
      error = "a lens has exactly one stop";
      return false;
    }
    if (lens.surfaces.size() < 3 || lens.surfaces.back().index != 1) {
      error = "a lens has at least two surfaces besides its stop, and air behind the last";
      return false;
    }
    result = std::move(lens);
    return true;
  }

  Paraxial paraxial(const Prescription &lens) {
    if (lens.surfaces.empty())
      return {};
    const auto ray = paraxialRay(lens.surfaces);
    if (!(ray.slope < 0))
      return {}; // diverging: no image
    double pupil = INFINITY;
    for (size_t i = 0; i < lens.surfaces.size(); ++i)
      if (lens.surfaces[i].stop)
        pupil = lens.surfaces[i].semi / std::abs(ray.heights[i]);
    const double focal = -1 / ray.slope;
    return {float(focal), float(-ray.height / ray.slope), float(focal / (2 * pupil))};
  }

  double refractiveIndex(double index, double abbe, double wavelength, double dispersion) {
    if (index <= 1 || abbe <= 0)
      return index;
    const double b = (index - 1) / (abbe * (1 / (lineF * lineF) - 1 / (lineC * lineC)));
    return index + dispersion * b * (1 / (wavelength * wavelength) - 1 / (lineD * lineD));
  }

  double reflectance(double from, double to, double cosine, double wavelength, double coating, double strength) {
    cosine = std::clamp(cosine, 0., 1.);
    const double sine = from * std::sqrt(1 - cosine * cosine); // times the index: the same in every layer
    if (sine >= to)
      return 1;
    const double inside = std::sqrt(1 - sine * sine / (to * to));
    const auto amplitude = [](double n0, double c0, double n1, double c1, bool parallel) {
      return parallel ? (n1 * c0 - n0 * c1) / (n1 * c0 + n0 * c1) : (n0 * c0 - n1 * c1) / (n0 * c0 + n1 * c1);
    };
    // A quarter-wave layer of the ideal index, or magnesium fluoride's: the
    // lowest there is in practice.
    const double layer = std::max(std::sqrt(from * to), 1.38);
    const double s = amplitude(from, cosine, to, inside, false), p = amplitude(from, cosine, to, inside, true);
    const double bare = .5 * (s * s + p * p);
    if (coating <= 0 || sine >= layer)
      return bare;
    const double within = std::sqrt(1 - sine * sine / (layer * layer));
    const double phase = std::cos(pi * coating / wavelength * within); // twice the layer's phase: a half turn at best
    double sum = 0;
    for (const bool parallel : {false, true}) {
      const double a = amplitude(from, cosine, layer, within, parallel);
      const double b = amplitude(layer, within, to, inside, parallel);
      const double cross = 2 * a * b * phase, both = a * a * b * b;
      sum += .5 * (a * a + b * b + cross) / (1 + both + cross);
    }
    return std::lerp(bare, sum, strength);
  }

  Ray trace(const Model &m, uint32_t first, uint32_t second, uint32_t wavelength, double x, double y, double tangent) {
    Ray ray;
    ray.reflection = 1;
    const auto &index = m.indices[wavelength];
    const double length = std::sqrt(1 + tangent * tangent);
    double px = x, py = y, pz = 0, dx = tangent / length, dy = 0, dz = 1 / length;
    int step = 1, passes = 0;
    bool back = false, forward = false; // reflected at `second`; and at `first`
    for (int i = 0; i < int(m.surfaces.size()); i += step) {
      const auto &s = m.surfaces[size_t(i)];
      double nx = 0, ny = 0, nz = -1;
      if (s.radius == 0) {
        const double t = (s.z - pz) / dz;
        px += t * dx;
        py += t * dy;
        pz = s.z;
      } else {
        // The sphere's crossing nearest its vertex.
        const double cz = pz - s.z - s.radius;
        const double b = px * dx + py * dy + cz * dz;
        const double c = px * px + py * py + cz * cz - double(s.radius) * s.radius;
        const double root = b * b - c;
        if (root < 0)
          return ray;
        const double t = -b + (s.radius * dz > 0 ? -1 : 1) * std::sqrt(root);
        px += t * dx;
        py += t * dy;
        pz += t * dz;
        nx = px / s.radius;
        ny = py / s.radius;
        nz = (pz - s.z - s.radius) / s.radius;
      }
      const double height = std::sqrt(px * px + py * py) / s.semi;
      if (uint32_t(i) == m.stop) {
        // The blades clip here: their shape is tested on these positions.
        for (int k = passes; k < 3; ++k) {
          ray.stop[k][0] = px / s.semi;
          ray.stop[k][1] = py / s.semi;
        }
        ++passes;
        continue;
      }
      ray.clip = std::max(ray.clip, height);
      double cosine = -(dx * nx + dy * ny + dz * nz);
      if (cosine < 0) {
        nx = -nx, ny = -ny, nz = -nz;
        cosine = -cosine;
      }
      const double from = dz > 0 ? index[size_t(i)] : index[size_t(i) + 1];
      const double to = dz > 0 ? index[size_t(i) + 1] : index[size_t(i)];
      if ((!back && uint32_t(i) == second) || (back && !forward && uint32_t(i) == first)) {
        ray.reflection *= reflectance(from, to, cosine, m.nanometres[wavelength], s.coating, m.coating);
        dx += 2 * cosine * nx;
        dy += 2 * cosine * ny;
        dz += 2 * cosine * nz;
        if (back)
          forward = true;
        else
          back = true;
        step = -step;
        if (dz * step <= 0)
          return ray;
        continue;
      }
      const double eta = from / to, k = 1 - eta * eta * (1 - cosine * cosine);
      if (k < 0)
        return ray;
      const double along = eta * cosine - std::sqrt(k);
      dx = eta * dx + along * nx;
      dy = eta * dy + along * ny;
      dz = eta * dz + along * nz;
      if (dz * step <= 0)
        return ray;
    }
    const double t = (m.sensor - pz) / dz;
    ray.x = px + t * dx;
    ray.y = py + t * dy;
    ray.valid = true;
    return ray;
  }

  Model build(const Prescription &lens, const Settings &settings, std::string &error) {
    Model m;
    const auto focus = paraxial(lens);
    if (!(focus.focal > 0) || !(focus.backFocus > 0) || !std::isfinite(focus.focal) ||
        lens.surfaces.size() > maxSurfaces) {
      error = "the lens forms no image behind it";
      return m;
    }
    m.focal = focus.focal;
    m.coating = std::clamp(settings.coating, 0.f, 1.f);
    m.wavelengths = std::clamp(settings.wavelengths, 1u, maxWavelengths);
    std::array<double, 3> sums{};
    for (uint32_t k = 0; k < m.wavelengths; ++k) {
      m.nanometres[k] = m.wavelengths == 1 ? 550.f : 420 + 260 * (float(k) + .5f) / float(m.wavelengths);
      const auto colour = colourOf(m.nanometres[k]);
      for (size_t c = 0; c < 3; ++c) {
        // One wavelength stands for white.
        m.colour[k][c] = m.wavelengths == 1 ? 1.f : float(std::max(colour[c], 0.));
        sums[c] += m.colour[k][c];
      }
    }
    for (uint32_t k = 0; k < m.wavelengths; ++k)
      for (size_t c = 0; c < 3; ++c)
        m.colour[k][c] = sums[c] > 0 ? float(m.colour[k][c] / sums[c]) : 1.f / float(m.wavelengths);

    double z = 0;
    float before = 1;
    for (uint32_t k = 0; k < m.wavelengths; ++k)
      m.indices[k][0] = 1;
    for (size_t i = 0; i < lens.surfaces.size(); ++i) {
      const auto &s = lens.surfaces[i];
      float semi = s.semi;
      if (s.stop) {
        m.stop = uint32_t(i);
        semi *= std::min(1.f, focus.openStop / std::max(settings.stop, .1f));
      }
      // Cemented surfaces are not coated.
      const bool coated = !s.stop && settings.coating > 0 && (before == 1) != (s.index == 1);
      const double nm = settings.coatingWavelength * (1 + settings.coatingVariation * variation(i));
      m.surfaces.push_back({float(z), s.radius, semi, coated ? float(nm) : 0.f});
      for (uint32_t k = 0; k < m.wavelengths; ++k)
        m.indices[k][i + 1] = float(refractiveIndex(s.index, s.abbe, m.nanometres[k], settings.dispersion));
      before = s.index;
      z += s.thickness;
    }
    const double lastZ = m.surfaces.back().z;
    m.sensor = float(lastZ + focus.backFocus);
    // A square frame's corner; narrower frames use less of the table.
    const double corner = sensorWidth * .5 * std::sqrt(2.);
    m.maxTangent = float(corner / m.focal);

    // Each surface's straight-on reflectance: what transmission loses.
    std::array<std::vector<double>, maxWavelengths> straight;
    for (uint32_t k = 0; k < m.wavelengths; ++k) {
      double through = 1;
      for (size_t i = 0; i < m.surfaces.size(); ++i) {
        straight[k].push_back(
            reflectance(m.indices[k][i], m.indices[k][i + 1], 1, m.nanometres[k], m.surfaces[i].coating, m.coating));
        through *= 1 - straight[k].back();
      }
      const double heightAtStop = std::abs(paraxialRay(lens.surfaces).heights[m.stop]);
      const double pupil = m.surfaces[m.stop].semi / heightAtStop;
      m.normalization[k] = float(1 / (pi * pupil * pupil * through));
    }

    const uint32_t middle = m.wavelengths / 2;
    const double reach = 1.4 * m.surfaces[0].semi, visible = 1.1 * corner;
    const auto enters = [&](const Ray &ray) {
      if (!ray.valid || ray.clip > 1 || ray.x * ray.x + ray.y * ray.y > visible * visible)
        return false;
      for (const auto &at : ray.stop)
        if (at[0] * at[0] + at[1] * at[1] > 1)
          return false;
      return true;
    };
    // The entering rays' extent over a grid of rays, widened by a cell; the
    // light they carry goes to `energy`.
    const auto search = [&](const Ghost &ghost, double tangent, Ghost::Bounds within, int columns, int rows,
                            double *energy) {
      Ghost::Bounds found{INFINITY, -INFINITY, 0};
      const double stepX = (within.x1 - within.x0) / (columns - 1), stepY = within.y / (rows - 1);
      for (int j = 0; j < rows; ++j)
        for (int i = 0; i < columns; ++i) {
          const double x = within.x0 + stepX * i, y = stepY * j;
          const auto ray = trace(m, ghost.first, ghost.second, middle, x, y, tangent);
          if (!enters(ray))
            continue;
          found.x0 = std::min(found.x0, float(x - stepX));
          found.x1 = std::max(found.x1, float(x + stepX));
          found.y = std::max(found.y, float(y + stepY));
          if (energy)
            *energy += ray.reflection * stepX * stepY * (j ? 2 : 1);
        }
      return found.x1 > found.x0 ? found : Ghost::Bounds{};
    };
    const Ghost::Bounds whole{float(-reach), float(reach), float(reach)};

    for (uint32_t second = 1; second < m.surfaces.size(); ++second)
      for (uint32_t first = 0; first < second; ++first) {
        if (first == m.stop || second == m.stop)
          continue;
        ++m.pairs;
        Ghost ghost{first, second};
        double energy = 0;
        for (const double angle : {0., .25, .5, .75})
          search(ghost, angle * m.maxTangent, whole, 17, 9, &energy);
        for (uint32_t k = 0; k < m.wavelengths; ++k) {
          // Every surface is crossed once, those between the two reflecting
          // ones three times.
          double through = 1;
          for (uint32_t i = 0; i < m.surfaces.size(); ++i) {
            const double t = 1 - straight[k][i];
            through *= i > first && i < second ? t * t * t : t;
          }
          ghost.transmission[k] = float(through);
        }
        ghost.energy = float(energy * ghost.transmission[middle]);
        if (ghost.energy > 0)
          m.ghosts.push_back(ghost);
      }
    std::stable_sort(m.ghosts.begin(), m.ghosts.end(),
                     [](const Ghost &a, const Ghost &b) { return a.energy > b.energy; });
    m.ghosts.resize(std::min<size_t>(m.ghosts.size(), std::clamp(settings.ghosts, 1u, maxGhosts)));
    for (auto &ghost : m.ghosts)
      for (uint32_t a = 0; a < angleCount; ++a) {
        const double tangent = m.maxTangent * a / (angleCount - 1);
        const auto coarse = search(ghost, tangent, whole, 25, 13, nullptr);
        if (coarse.x1 > coarse.x0)
          ghost.bounds[a] = search(ghost, tangent, coarse, 17, 9, nullptr);
        if (ghost.bounds[a].x1 <= ghost.bounds[a].x0)
          ghost.bounds[a] = coarse;
      }
    return m;
  }
} // namespace remix::postfx::optics

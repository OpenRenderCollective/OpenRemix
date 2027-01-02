#pragma once
#include <remix/remix_c.h>
#include "scene/types.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

// Dev aid for comparing settings in motion: the host's world camera follows a
// recorded path, one line a frame however long the frames take, and every Nth
// frame is kept. The same request twice gives the same views, so two pictures
// of one step differ by noise alone (with the host's world at rest). For hosts
// that give their camera as matrices.
//   OPENREMIX_CAMERA_LOG=<file>  the host's camera, a line a frame:
//                                seconds and its view matrix
//   path.request                 "<path file> <every> <hold>": a view matrix a
//                                line; the camera stands at the first for
//                                <hold> frames before it sets off.
//                                Pictures to path/NNNN.png, then path/done.txt.
namespace remix::api {
  // Everything under the API mutex.
  class CameraPath {
  public:
    struct Step {
      float v[16];
    };
    bool begin(const std::string &request) {
      m_playing = false;
      std::istringstream words(request);
      std::string file;
      if (!(words >> file >> m_every >> m_hold) || m_every < 1 || m_hold < 0)
        return false;
      std::ifstream in(file);
      m_steps.clear();
      for (Step s; in;) {
        for (float &v : s.v)
          in >> v;
        if (in)
          m_steps.push_back(s);
      }
      m_at = -m_hold;
      m_playing = !m_steps.empty();
      return m_playing;
    }
    bool playing() const { return m_playing; }
    // The step of the frame that is being presented, while it is to be kept; -1 else.
    int kept() const { return m_playing && m_at >= 0 && m_at % m_every == 0 ? m_at : -1; }
    // After each present. False when that was the last one.
    bool advance() {
      if (m_playing && ++m_at >= int(m_steps.size()))
        m_playing = false;
      return m_playing;
    }
    // The camera to use in place of the host's, in the given storage.
    const remixapi_CameraInfo *camera(const remixapi_CameraInfo *info, remixapi_CameraInfo &out) const {
      if (info->type != REMIXAPI_CAMERA_TYPE_WORLD ||
          scene::extension(info->pNext, REMIXAPI_STRUCT_TYPE_CAMERA_INFO_PARAMETERIZED_EXT))
        return info;
      static std::FILE *const log = [] {
        const char *path = std::getenv("OPENREMIX_CAMERA_LOG");
        return path && *path ? std::fopen(path, "w") : nullptr;
      }();
      const auto *view = reinterpret_cast<const float *>(info->view);
      if (log) {
        std::fprintf(log, "%.5f",
                     std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count());
        for (int i = 0; i < 16; ++i)
          std::fprintf(log, " %.6f", view[i]);
        std::fputc('\n', log);
        std::fflush(log);
      }
      if (!m_playing)
        return info;
      out = *info;
      std::memcpy(out.view, m_steps[size_t(m_at < 0 ? 0 : m_at)].v, sizeof(out.view));
      return &out;
    }

  private:
    std::vector<Step> m_steps;
    int m_at = 0, m_every = 8, m_hold = 0;
    bool m_playing = false;
  };
  inline CameraPath g_cameraPath;
} // namespace remix::api

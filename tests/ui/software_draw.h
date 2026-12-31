#pragma once
// Draws a Dear ImGui frame into memory, with no window and no GPU: what the panel looks like, for
// pictures from a test program. Blends as the renderers do on an 8-bit swapchain.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>
#include <imgui.h>

namespace software {
  struct Picture {
    int width = 0, height = 0;
    std::vector<uint8_t> rgb;
    Picture(int w, int h) : width(w), height(h), rgb(size_t(w) * size_t(h) * 3) {}
    uint8_t *at(int x, int y) { return &rgb[(size_t(y) * size_t(width) + size_t(x)) * 3]; }
  };

  // After ImGui::CreateContext(): glyphs are made as text needs them, at its size.
  inline void begin() {
    auto &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures | ImGuiBackendFlags_RendererHasVtxOffset;
  }

  // The font atlas is read where ImGui keeps it: its textures need no upload.
  inline void textures() {
    for (auto *texture : ImGui::GetPlatformIO().Textures) {
      if (texture->Status == ImTextureStatus_WantDestroy)
        texture->SetStatus(ImTextureStatus_Destroyed);
      else if (texture->Status != ImTextureStatus_Destroyed) {
        texture->SetTexID(ImTextureID(intptr_t(texture)));
        texture->SetStatus(ImTextureStatus_OK);
      }
    }
  }

  inline void triangle(Picture &picture, const ImTextureData &texture, const ImDrawVert *const v[3], ImVec2 offset,
                       ImVec2 scale, const int clip[4]) {
    float x[3], y[3];
    for (int i = 0; i < 3; ++i) {
      x[i] = (v[i]->pos.x - offset.x) * scale.x;
      y[i] = (v[i]->pos.y - offset.y) * scale.y;
    }
    float area = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
    if (area == 0)
      return;
    int order[3] = {0, 1, 2};
    if (area < 0) {
      std::swap(order[1], order[2]);
      area = -area;
    }
    const auto px = [&](int i) { return x[order[i]]; };
    const auto py = [&](int i) { return y[order[i]]; };
    const int left = std::max(clip[0], int(std::floor(std::min({x[0], x[1], x[2]})))),
              right = std::min(clip[2], int(std::ceil(std::max({x[0], x[1], x[2]})))),
              top = std::max(clip[1], int(std::floor(std::min({y[0], y[1], y[2]})))),
              bottom = std::min(clip[3], int(std::ceil(std::max({y[0], y[1], y[2]}))));
    float color[3][4];
    for (int i = 0; i < 3; ++i)
      for (int c = 0; c < 4; ++c)
        color[i][c] = float((v[order[i]]->col >> (c * 8)) & 255) / 255;
    // A shared edge belongs to one of its two triangles (the top-left rule).
    bool inclusive[3];
    for (int i = 0; i < 3; ++i) {
      const int a = (i + 1) % 3, b = (i + 2) % 3;
      const float dx = px(b) - px(a), dy = py(b) - py(a);
      inclusive[i] = dy < 0 || (dy == 0 && dx > 0);
    }
    for (int row = top; row < bottom; ++row)
      for (int column = left; column < right; ++column) {
        const float cx = float(column) + .5f, cy = float(row) + .5f;
        float w[3];
        bool inside = true;
        for (int i = 0; i < 3 && inside; ++i) {
          const int a = (i + 1) % 3, b = (i + 2) % 3;
          w[i] = (px(b) - px(a)) * (cy - py(a)) - (py(b) - py(a)) * (cx - px(a));
          inside = w[i] > 0 || (w[i] == 0 && inclusive[i]);
          w[i] /= area;
        }
        if (!inside)
          continue;
        float source[4] = {}, u = 0, t = 0;
        for (int i = 0; i < 3; ++i) {
          for (int c = 0; c < 4; ++c)
            source[c] += w[i] * color[i][c];
          u += w[i] * v[order[i]]->uv.x;
          t += w[i] * v[order[i]]->uv.y;
        }
        // Bilinear, clamped to the edge.
        const float tx = u * float(texture.Width) - .5f, ty = t * float(texture.Height) - .5f;
        const int x0 = int(std::floor(tx)), y0 = int(std::floor(ty));
        const float fx = tx - float(x0), fy = ty - float(y0);
        float sample[4] = {};
        for (int corner = 0; corner < 4; ++corner) {
          const int sx = std::clamp(x0 + (corner & 1), 0, texture.Width - 1),
                    sy = std::clamp(y0 + (corner >> 1), 0, texture.Height - 1);
          const float weight = (corner & 1 ? fx : 1 - fx) * (corner >> 1 ? fy : 1 - fy);
          const auto *texel = texture.Pixels + (sy * texture.Width + sx) * texture.BytesPerPixel;
          for (int c = 0; c < 4; ++c)
            sample[c] += weight * (texture.BytesPerPixel == 4 ? float(texel[c]) / 255
                                   : c == 3                   ? float(*texel) / 255
                                                              : 1);
        }
        const float alpha = source[3] * sample[3];
        auto *pixel = picture.at(column, row);
        for (int c = 0; c < 3; ++c)
          pixel[c] = uint8_t(
              std::lround(std::clamp(source[c] * sample[c] * alpha * 255 + float(pixel[c]) * (1 - alpha), 0.f, 255.f)));
      }
  }

  // After ImGui::Render(): the frame, over what the picture holds.
  inline void draw(Picture &picture) {
    textures();
    const auto *data = ImGui::GetDrawData();
    const ImVec2 scale(float(picture.width) / data->DisplaySize.x, float(picture.height) / data->DisplaySize.y);
    for (const auto *list : data->CmdLists)
      for (const auto &command : list->CmdBuffer) {
        if (command.UserCallback)
          continue;
        const auto *texture = reinterpret_cast<const ImTextureData *>(intptr_t(command.GetTexID()));
        if (!texture || !texture->Pixels)
          continue;
        const int clip[4] = {std::max(0, int((command.ClipRect.x - data->DisplayPos.x) * scale.x)),
                             std::max(0, int((command.ClipRect.y - data->DisplayPos.y) * scale.y)),
                             std::min(picture.width, int((command.ClipRect.z - data->DisplayPos.x) * scale.x)),
                             std::min(picture.height, int((command.ClipRect.w - data->DisplayPos.y) * scale.y))};
        for (unsigned i = 0; i + 2 < command.ElemCount; i += 3) {
          const ImDrawVert *corners[3];
          for (unsigned c = 0; c < 3; ++c)
            corners[c] = &list->VtxBuffer[int(command.VtxOffset + list->IdxBuffer[int(command.IdxOffset + i + c)])];
          triangle(picture, *texture, corners, data->DisplayPos, scale, clip);
        }
      }
  }

  // Something like a game's picture: a bright sky over dark ground, or the reverse on the right.
  inline void scenery(Picture &picture) {
    for (int y = 0; y < picture.height; ++y)
      for (int x = 0; x < picture.width; ++x) {
        const float u = float(x) / float(picture.width), v = float(y) / float(picture.height);
        const float hills = .52f + .06f * std::sin(u * 9) + .03f * std::sin(u * 31 + 1);
        const bool bright = (v < hills) == (u < .5f);
        const float texture = .5f + .5f * std::sin(float(x) * .11f) * std::sin(float(y) * .13f + float(x) * .02f);
        const float sky[3] = {.80f + .18f * v, .88f + .1f * v, .97f}, ground[3] = {.05f, .06f, .04f};
        auto *pixel = picture.at(x, y);
        for (int c = 0; c < 3; ++c)
          pixel[c] =
              uint8_t(255 * std::clamp((bright ? sky[c] : ground[c]) + (bright ? -.05f : .07f) * texture, 0.f, 1.f));
      }
  }
} // namespace software

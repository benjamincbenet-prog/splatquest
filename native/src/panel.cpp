#include "panel.h"

#include <algorithm>
#include <cmath>

#include "font_atlas.h"

namespace {
// Packed as r | g << 8 | b << 16 | a << 24 (RGBA8 bytes on a little-endian CPU).
constexpr uint32_t BG = 0xf0201910;
constexpr uint32_t ROW_SEL = 0xff5a3f26;
constexpr uint32_t ACCENT = 0xffffa86a;  // #6aa8ff
constexpr uint32_t TEXT = 0xf0eae8;
constexpr uint32_t MUTED = 0xb2a19a;
constexpr uint32_t HEAD = 0xffa86a;
}  // namespace

void Canvas::fill(int x0, int y0, int x1, int y1, uint32_t rgba) {
  x0 = std::max(0, x0); y0 = std::max(0, y0); x1 = std::min(w_, x1); y1 = std::min(h_, y1);
  for (int y = y0; y < y1; y++) {
    uint32_t* row = reinterpret_cast<uint32_t*>(px_.data()) + size_t(y) * w_;
    std::fill(row + x0, row + x1, rgba);
  }
}

int Canvas::text(const std::string& s, int x, int baseline, float scale, uint32_t rgb, bool draw, int maxW) {
  float cx = float(x);
  const float r = float(rgb & 0xff), g = float((rgb >> 8) & 0xff), b = float((rgb >> 16) & 0xff);
  for (unsigned char ch : s) {
    if (ch < 32 || ch > 126) ch = '?';
    const BakedGlyph& gl = kFontGlyphs[ch - 32];
    if (cx + gl.xadvance * scale - float(x) > float(maxW)) break;
    if (draw) {
      int gw = gl.x1 - gl.x0, gh = gl.y1 - gl.y0;
      int ox = int(std::lround(cx + gl.xoff * scale)), oy = int(std::lround(float(baseline) + gl.yoff * scale));
      int dw = int(std::ceil(float(gw) * scale)), dh = int(std::ceil(float(gh) * scale));
      for (int yy = 0; yy < dh; yy++) {
        int py = oy + yy;
        if (py < 0 || py >= h_) continue;
        int sy = gl.y0 + std::min(gh - 1, int(float(yy) / scale));
        for (int xx = 0; xx < dw; xx++) {
          int pxx = ox + xx;
          if (pxx < 0 || pxx >= w_) continue;
          int sx = gl.x0 + std::min(gw - 1, int(float(xx) / scale));
          float a = kFontAtlas[sy * kFontAtlasW + sx] / 255.f;
          if (a <= 0) continue;
          uint8_t* d = &px_[(size_t(py) * w_ + pxx) * 4];
          d[0] = uint8_t(d[0] + (r - d[0]) * a);
          d[1] = uint8_t(d[1] + (g - d[1]) * a);
          d[2] = uint8_t(d[2] + (b - d[2]) * a);
          d[3] = uint8_t(std::max(float(d[3]), 255.f * a));
        }
      }
    }
    cx += gl.xadvance * scale;
  }
  return int(cx) - x;
}

const std::vector<uint8_t>& Panel::draw(const std::string& title, const std::string& status,
                                        const std::vector<PanelRow>& rows, int selected, int scroll,
                                        const std::string& footer) {
  std::fill(px_.begin(), px_.end(), 0);
  fill(0, 0, W, H, BG);
  fill(0, 0, W, 6, ACCENT);
  text(title, 40, 70, 1.3f, TEXT);
  text(status, 40, 120, 0.8f, MUTED, true, W - 80);
  int y = TOP;
  int end = std::min<int>(int(rows.size()), scroll + VISIBLE_ROWS);
  for (int i = scroll; i < end; i++, y += ROW_H) {
    const PanelRow& r = rows[i];
    if (r.heading) {
      text(r.label, 40, y + 38, 0.7f, HEAD);
      continue;
    }
    if (i == selected) fill(24, y + 2, W - 24, y + ROW_H - 2, ROW_SEL);
    int vw = r.value.empty() ? 0 : text(r.value, 0, 0, 0.8f, 0, false);
    text(r.value, W - 48 - vw, y + 35, 0.8f, i == selected ? TEXT : MUTED);
    text(r.label, 48, y + 35, 0.8f, TEXT, true, W - 140 - vw);
  }
  if (scroll > 0) text("^", W / 2 - 8, TOP - 6, 0.8f, MUTED);
  if (end < int(rows.size())) text("v", W / 2 - 8, TOP + VISIBLE_ROWS * ROW_H + 24, 0.8f, MUTED);
  text(footer, 40, H - 30, 0.62f, MUTED, true, W - 80);
  return px_;
}

int Panel::rowAt(float u, float v, int scroll, int rowCount) {
  if (u < 0 || u > 1 || v < 0 || v > 1) return -1;
  int y = int(v * H) - TOP;
  if (y < 0) return -1;
  int i = scroll + y / ROW_H;
  if (y / ROW_H >= VISIBLE_ROWS || i >= rowCount) return -1;
  return i;
}

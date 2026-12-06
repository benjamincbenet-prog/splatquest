#pragma once
#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

// The in-VR menu, drawn on the CPU into an RGBA texture.
struct PanelRow {
  std::string label;
  std::string value;     // right-aligned (file size, setting value)
  bool heading = false;  // not selectable
};

// RGBA8 drawing surface with text (DejaVu Sans, baked into font_atlas.h).
class Canvas {
 public:
  Canvas(int w, int h) : w_(w), h_(h), px_(size_t(w) * h * 4) {}
  void clear() { std::fill(px_.begin(), px_.end(), 0); }
  void fill(int x0, int y0, int x1, int y1, uint32_t rgba);  // rgba = r | g << 8 | b << 16 | a << 24
  // Returns the width in pixels; draws if `draw`.
  int text(const std::string& s, int x, int baseline, float scale, uint32_t rgb, bool draw = true, int maxW = 1 << 30);
  const std::vector<uint8_t>& pixels() const { return px_; }

 protected:
  int w_, h_;
  std::vector<uint8_t> px_;
};

class Panel : public Canvas {
 public:
  Panel() : Canvas(W, H) {}
  static constexpr int W = 1024, H = 1024;
  static constexpr int TOP = 150, ROW_H = 50, VISIBLE_ROWS = 16;

  // Redraws everything; returns the RGBA pixels.
  const std::vector<uint8_t>& draw(const std::string& title, const std::string& status,
                                   const std::vector<PanelRow>& rows, int selected, int scroll, const std::string& footer);

  // Panel-local coordinates (0..1, origin top-left) to a row index, or -1.
  static int rowAt(float u, float v, int scroll, int rowCount);
};

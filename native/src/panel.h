#pragma once
#include <cstdint>
#include <string>
#include <vector>

// The in-VR menu, drawn on the CPU into an RGBA texture.
struct PanelRow {
  std::string label;
  std::string value;     // right-aligned (file size, setting value)
  bool heading = false;  // not selectable
};

class Panel {
 public:
  static constexpr int W = 1024, H = 1024;
  static constexpr int TOP = 150, ROW_H = 50, VISIBLE_ROWS = 16;

  // Redraws everything; returns the RGBA pixels.
  const std::vector<uint8_t>& draw(const std::string& title, const std::string& status,
                                   const std::vector<PanelRow>& rows, int selected, int scroll, const std::string& footer);

  // Panel-local coordinates (0..1, origin top-left) to a row index, or -1.
  static int rowAt(float u, float v, int scroll, int rowCount);

 private:
  void fill(int x0, int y0, int x1, int y1, uint32_t rgba);
  // Returns the width in pixels; draws if `draw`.
  int text(const std::string& s, int x, int baseline, float scale, uint32_t rgb, bool draw = true, int maxW = 1 << 30);
  std::vector<uint8_t> px_ = std::vector<uint8_t>(size_t(W) * H * 4);
};

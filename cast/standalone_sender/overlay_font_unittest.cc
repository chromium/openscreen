// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <cstdint>
#include <string>
#include <vector>

#include "cast/standalone_sender/overlay_font.rs.h"
#include "gtest/gtest.h"

namespace openscreen::cast::overlay_font {
namespace {

constexpr uint8_t kBgLuma = 28;
constexpr uint8_t kFgLuma = 240;

struct LumaCanvas {
  LumaCanvas(size_t w, size_t h, uint8_t init = kBgLuma)
      : width(w), height(h), pixels(w * h, init) {}

  void Draw(OverlayFont& font,
            std::string_view text,
            int32_t x,
            int32_t y,
            uint32_t pixel_size,
            uint8_t fg = kFgLuma) {
    font.draw_text_luma(rust::Str(text.data(), text.size()), x, y, pixel_size,
                        fg, rust::Slice<uint8_t>(pixels.data(), pixels.size()),
                        width, width, height);
  }

  int CountModified() const {
    int count = 0;
    for (uint8_t v : pixels) {
      if (v != kBgLuma) {
        ++count;
      }
    }
    return count;
  }

  size_t width;
  size_t height;
  std::vector<uint8_t> pixels;
};

TEST(OverlayFontTest, BitmapFallbackSupportsAllPrintableAscii) {
  rust::Box<OverlayFont> font = create_bitmap_fallback_font();
  EXPECT_FALSE(font->is_using_truetype());

  const TextMetrics m = font->measure_cell(14);
  EXPECT_GT(m.cell_width, 0u);
  EXPECT_GT(m.line_height, 0u);
  EXPECT_GT(m.ascent, 0u);

  for (char c = '!'; c <= '~'; ++c) {
    LumaCanvas canvas(32, 32);
    const std::string s(1, c);
    canvas.Draw(*font, s, 2, 2, 14);
    EXPECT_GT(canvas.CountModified(), 0) << "glyph '" << c << "'";
  }
}

TEST(OverlayFontTest, BitmapFallbackDistinguishesConfusableGlyphs) {
  rust::Box<OverlayFont> font = create_bitmap_fallback_font();
  const auto render = [&font](char c) {
    LumaCanvas canvas(16, 16);
    const std::string s(1, c);
    canvas.Draw(*font, s, 2, 2, 7);
    return canvas.pixels;
  };

  EXPECT_NE(render('0'), render('O'));
  EXPECT_NE(render('5'), render('S'));
  EXPECT_NE(render('P'), render('F'));
  EXPECT_NE(render('B'), render('R'));
  EXPECT_NE(render('a'), render('A'));
  EXPECT_NE(render('m'), render('M'));
}

TEST(OverlayFontTest, MalformedBytesFallBackToBitmap) {
  const uint8_t garbage[] = {0xDE, 0xAD, 0xBE, 0xEF, 0x00, 0x01};
  rust::Box<OverlayFont> font =
      create_font_from_bytes(rust::Slice<const uint8_t>(garbage, 6));
  EXPECT_FALSE(font->is_using_truetype());

  LumaCanvas canvas(64, 32);
  canvas.Draw(*font, "VP8", 4, 4, 14);
  EXPECT_GT(canvas.CountModified(), 0);
}

TEST(OverlayFontTest, NonexistentPreferredPathFallsBackCleanly) {
  constexpr std::string_view kPath = "/nonexistent/path/to/font.ttf";
  rust::Box<OverlayFont> font = create_system_font(rust::Slice<const uint8_t>(
      reinterpret_cast<const uint8_t*>(kPath.data()), kPath.size()));
  LumaCanvas canvas(96, 32);
  canvas.Draw(*font, "1080p", 4, 4, 16);
  EXPECT_GT(canvas.CountModified(), 0);
}

TEST(OverlayFontTest, InvalidUtf8PreferredPathFallsBackWithoutAborting) {
  const uint8_t invalid_utf8[] = {0xFF, 0xFE, '/', 'n', 'o', 'p', 'e'};
  rust::Box<OverlayFont> font = create_system_font(
      rust::Slice<const uint8_t>(invalid_utf8, sizeof(invalid_utf8)));
  LumaCanvas canvas(64, 32);
  canvas.Draw(*font, "VP8", 4, 4, 14);
  EXPECT_GT(canvas.CountModified(), 0);
}

TEST(OverlayFontTest, ClipsToCanvasBoundsAndIgnoresInvalidBuffers) {
  rust::Box<OverlayFont> font = create_bitmap_fallback_font();
  LumaCanvas canvas(20, 20);
  // Partially off-screen on every side must not panic or overflow.
  canvas.Draw(*font, "WIDE_TEXT", -6, -3, 14);
  canvas.Draw(*font, "WIDE_TEXT", 12, 14, 14);
  EXPECT_GT(canvas.CountModified(), 0);

  // Invalid stride (narrower than width) must be a no-op.
  std::vector<uint8_t> small(20 * 20, kBgLuma);
  font->draw_text_luma("TEST", 0, 0, 14, kFgLuma,
                       rust::Slice<uint8_t>(small.data(), small.size()), 10, 20,
                       20);
  for (uint8_t v : small) {
    EXPECT_EQ(v, kBgLuma);
  }
}

TEST(OverlayFontTest, SystemTrueTypeRendersAntiAliasedDistinctGlyphs) {
  rust::Box<OverlayFont> font =
      create_system_font(rust::Slice<const uint8_t>());
  if (!font->is_using_truetype()) {
    GTEST_SKIP() << "No system monospace TrueType font installed on host.";
  }

  const TextMetrics m = font->measure_cell(18);
  EXPECT_GT(m.cell_width, 5u);
  EXPECT_GT(m.line_height, 14u);

  const auto render = [&font](std::string_view text) {
    LumaCanvas canvas(64, 40);
    canvas.Draw(*font, text, 4, 4, 18);
    return canvas.pixels;
  };

  const std::vector<uint8_t> zero = render("0");
  const std::vector<uint8_t> upper_o = render("O");
  const std::vector<uint8_t> upper_p = render("P");
  const std::vector<uint8_t> upper_f = render("F");
  EXPECT_NE(zero, upper_o);
  EXPECT_NE(upper_p, upper_f);

  // Curved TrueType glyphs rendered via analytic coverage must produce
  // intermediate anti-aliased luma values between background and foreground,
  // and stroke interiors must blend well past the midpoint toward foreground
  // (thin-stroke system fonts such as macOS SFNSMono.ttf at 18 px can straddle
  // pixel columns without reaching exact 100% coverage on a single pixel).
  bool found_antialiased_pixel = false;
  uint8_t max_luma = kBgLuma;
  for (uint8_t v : upper_o) {
    if (v > kBgLuma && v < kFgLuma) {
      found_antialiased_pixel = true;
    }
    if (v > max_luma) {
      max_luma = v;
    }
  }
  EXPECT_TRUE(found_antialiased_pixel);
  EXPECT_GT(max_luma, (kBgLuma + kFgLuma) / 2);
  EXPECT_LE(max_luma, kFgLuma);
}

}  // namespace
}  // namespace openscreen::cast::overlay_font

// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Anti-aliased font renderer for the standalone Cast sender performance
//! overlay, backed by `skrifa` (OpenType/TrueType outline scaling and hinting)
//! with a built-in 5x7 ASCII bitmap fallback when no system font is available.

use std::collections::HashMap;
use std::fs;
use std::path::Path;

use skrifa::instance::{LocationRef, Size};
use skrifa::metrics::{GlyphMetrics, Metrics};
use skrifa::outline::{DrawSettings, HintingInstance, HintingOptions, OutlinePen};
use skrifa::{FontRef, MetadataProvider};

#[cxx::bridge(namespace = "openscreen::cast::overlay_font")]
mod ffi {
    /// Monospace cell dimensions in physical pixels for a given font pixel
    /// size.
    #[derive(Debug, Default, Copy, Clone, PartialEq, Eq)]
    struct TextMetrics {
        cell_width: u32,
        line_height: u32,
        ascent: u32,
    }

    extern "Rust" {
        type OverlayFont;

        /// Loads `preferred_path` (raw OS path bytes) if non-empty, otherwise
        /// probes standard system monospace fonts, and falls back to the
        /// built-in 5x7 ASCII bitmap font if none can be loaded.
        fn create_system_font(preferred_path: &[u8]) -> Box<OverlayFont>;

        /// Creates a deterministic font backed strictly by the built-in 5x7
        /// ASCII bitmap fallback (independent of host-installed fonts).
        fn create_bitmap_fallback_font() -> Box<OverlayFont>;

        /// Parses an in-memory TTF/OTF/TTC font buffer, falling back to the
        /// built-in 5x7 bitmap font if parsing fails.
        fn create_font_from_bytes(bytes: &[u8]) -> Box<OverlayFont>;

        /// Returns whether this instance is backed by a TrueType/OpenType font
        /// via `skrifa` (true) or the built-in 5x7 bitmap fallback (false).
        fn is_using_truetype(self: &OverlayFont) -> bool;

        /// Returns monospace cell metrics for `pixel_size` (clamped to >= 1).
        fn measure_cell(self: &OverlayFont, pixel_size: u32) -> TextMetrics;

        /// Renders `text` into the 8-bit luma buffer `y_plane` starting at
        /// top-left `(x, y)` in pixels, clipped to `[0, width) x [0, height)`.
        /// Anti-aliased coverage is alpha-blended toward `fg_luma`.
        #[allow(clippy::too_many_arguments)]
        fn draw_text_luma(
            self: &mut OverlayFont,
            text: &str,
            x: i32,
            y: i32,
            pixel_size: u32,
            fg_luma: u8,
            y_plane: &mut [u8],
            stride: usize,
            width: usize,
            height: usize,
        );
    }
}

/// Platform search list of standard system monospace fonts.
#[cfg(target_os = "linux")]
const SYSTEM_MONOSPACE_FONT_PATHS: &[&str] = &[
    "/usr/share/fonts/truetype/noto/NotoSansMono-Regular.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
    "/usr/share/fonts/truetype/liberation/LiberationMono-Regular.ttf",
    "/usr/share/fonts/truetype/liberation2/LiberationMono-Regular.ttf",
    "/usr/share/fonts/truetype/ubuntu/UbuntuMono-R.ttf",
    "/usr/share/fonts/truetype/droid/DroidSansMono.ttf",
    "/usr/share/fonts/TTF/DejaVuSansMono.ttf",
    "/usr/share/fonts/dejavu-sans-mono-fonts/DejaVuSansMono.ttf",
    "/usr/share/fonts/liberation-mono/LiberationMono-Regular.ttf",
];

#[cfg(target_os = "macos")]
const SYSTEM_MONOSPACE_FONT_PATHS: &[&str] = &[
    "/System/Library/Fonts/SFNSMono.ttf",
    "/System/Library/Fonts/Menlo.ttc",
    "/System/Library/Fonts/Monaco.ttf",
    "/System/Library/Fonts/Supplemental/Courier New.ttf",
];

#[cfg(target_os = "windows")]
const SYSTEM_MONOSPACE_FONT_PATHS: &[&str] =
    &[r"C:\Windows\Fonts\consola.ttf", r"C:\Windows\Fonts\lucon.ttf"];

#[cfg(not(any(target_os = "linux", target_os = "macos", target_os = "windows")))]
const SYSTEM_MONOSPACE_FONT_PATHS: &[&str] = &[];

const MAX_GLYPH_DIM: usize = 256;
const MAX_CACHED_GLYPHS: usize = 512;

/// Rasterized alpha coverage mask for one glyph at a fixed pixel size.
struct CachedGlyph {
    /// Horizontal offset from the pen position to the bitmap left edge.
    left: i32,
    /// Vertical offset from the baseline to the bitmap top edge (typically <=
    /// 0).
    top: i32,
    width: usize,
    height: usize,
    /// Row-major 8-bit coverage values in `[0, 255]`.
    alpha: Vec<u8>,
}

struct TrueTypeFont {
    bytes: Vec<u8>,
    cache: HashMap<(u32, char), CachedGlyph>,
}

enum FontBackend {
    TrueType(TrueTypeFont),
    BitmapFallback,
}

pub struct OverlayFont {
    backend: FontBackend,
}

#[cfg(unix)]
fn path_from_bytes(bytes: &[u8]) -> Option<&Path> {
    use std::ffi::OsStr;
    use std::os::unix::ffi::OsStrExt;
    (!bytes.is_empty()).then(|| Path::new(OsStr::from_bytes(bytes)))
}

#[cfg(not(unix))]
fn path_from_bytes(bytes: &[u8]) -> Option<&Path> {
    if bytes.is_empty() {
        return None;
    }
    std::str::from_utf8(bytes).ok().map(Path::new)
}

fn create_system_font(preferred_path: &[u8]) -> Box<OverlayFont> {
    if let Some(font) = path_from_bytes(preferred_path).and_then(try_load_font_file) {
        return Box::new(OverlayFont { backend: FontBackend::TrueType(font) });
    }
    for candidate in SYSTEM_MONOSPACE_FONT_PATHS {
        if let Some(font) = try_load_font_file(Path::new(candidate)) {
            return Box::new(OverlayFont { backend: FontBackend::TrueType(font) });
        }
    }
    create_bitmap_fallback_font()
}

fn create_bitmap_fallback_font() -> Box<OverlayFont> {
    Box::new(OverlayFont { backend: FontBackend::BitmapFallback })
}

fn create_font_from_bytes(bytes: &[u8]) -> Box<OverlayFont> {
    if is_valid_font_bytes(bytes) {
        Box::new(OverlayFont {
            backend: FontBackend::TrueType(TrueTypeFont {
                bytes: bytes.to_vec(),
                cache: HashMap::new(),
            }),
        })
    } else {
        create_bitmap_fallback_font()
    }
}

fn try_load_font_file(path: &Path) -> Option<TrueTypeFont> {
    let bytes = fs::read(path).ok()?;
    if !is_valid_font_bytes(&bytes) {
        return None;
    }
    Some(TrueTypeFont { bytes, cache: HashMap::new() })
}

fn is_valid_font_bytes(bytes: &[u8]) -> bool {
    let Ok(font) = FontRef::from_index(bytes, 0) else {
        return false;
    };
    let metrics = Metrics::new(&font, Size::new(16.0), LocationRef::default());
    if metrics.units_per_em == 0 {
        return false;
    }
    let charmap = font.charmap();
    let outlines = font.outline_glyphs();
    ['0', 'A', 'M']
        .into_iter()
        .all(|ch| charmap.map(ch).and_then(|gid| outlines.get(gid)).is_some())
}

impl OverlayFont {
    fn is_using_truetype(&self) -> bool {
        matches!(self.backend, FontBackend::TrueType(_))
    }

    fn measure_cell(&self, pixel_size: u32) -> ffi::TextMetrics {
        let px = pixel_size.max(1);
        match &self.backend {
            FontBackend::TrueType(ttf) => measure_truetype_cell(&ttf.bytes, px),
            FontBackend::BitmapFallback => measure_bitmap_cell(px),
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn draw_text_luma(
        &mut self,
        text: &str,
        x: i32,
        y: i32,
        pixel_size: u32,
        fg_luma: u8,
        y_plane: &mut [u8],
        stride: usize,
        width: usize,
        height: usize,
    ) {
        if text.is_empty() || width == 0 || height == 0 || stride < width {
            return;
        }
        let required = stride.saturating_mul(height - 1).saturating_add(width);
        if y_plane.len() < required {
            return;
        }

        let px = pixel_size.max(1);
        match &mut self.backend {
            FontBackend::TrueType(ttf) => {
                draw_truetype_text(ttf, text, x, y, px, fg_luma, y_plane, stride, width, height);
            }
            FontBackend::BitmapFallback => {
                draw_bitmap_text(text, x, y, px, fg_luma, y_plane, stride, width, height);
            }
        }
    }
}

fn measure_truetype_cell(bytes: &[u8], px: u32) -> ffi::TextMetrics {
    let Ok(font) = FontRef::from_index(bytes, 0) else {
        return measure_bitmap_cell(px);
    };
    let size = Size::new(px as f32);
    let metrics = Metrics::new(&font, size, LocationRef::default());
    let glyph_metrics = GlyphMetrics::new(&font, size, LocationRef::default());
    let advance = font
        .charmap()
        .map('0')
        .and_then(|gid| glyph_metrics.advance_width(gid))
        .unwrap_or(px as f32 * 0.6);

    let ascent = metrics.ascent.ceil().max(1.0) as u32;
    let descent = (-metrics.descent).ceil().max(0.0) as u32;
    let leading = metrics.leading.ceil().max(0.0) as u32;
    let cell_width = advance.round().max(1.0) as u32;
    let line_height = (ascent + descent + leading).max(px);
    ffi::TextMetrics { cell_width, line_height, ascent }
}

#[allow(clippy::too_many_arguments)]
fn draw_truetype_text(
    ttf: &mut TrueTypeFont,
    text: &str,
    x: i32,
    y: i32,
    px: u32,
    fg_luma: u8,
    y_plane: &mut [u8],
    stride: usize,
    width: usize,
    height: usize,
) {
    let cell = measure_truetype_cell(&ttf.bytes, px);
    let cell_advance = cell.cell_width as i32;
    let baseline_y = y.saturating_add(cell.ascent as i32);

    if ttf.cache.len() > MAX_CACHED_GLYPHS {
        ttf.cache.clear();
    }

    let mut pen_x = x;
    for ch in text.chars() {
        if !ch.is_control() && ch != ' ' {
            let glyph = ttf
                .cache
                .entry((px, ch))
                .or_insert_with(|| rasterize_truetype_glyph(&ttf.bytes, px, ch));
            blit_alpha_mask(
                glyph,
                pen_x.saturating_add(glyph.left),
                baseline_y.saturating_add(glyph.top),
                fg_luma,
                y_plane,
                stride,
                width,
                height,
            );
        }
        pen_x = pen_x.saturating_add(cell_advance);
    }
}

fn rasterize_truetype_glyph(bytes: &[u8], px: u32, ch: char) -> CachedGlyph {
    let empty = CachedGlyph { left: 0, top: 0, width: 0, height: 0, alpha: Vec::new() };
    let Ok(font) = FontRef::from_index(bytes, 0) else {
        return empty;
    };
    let Some(glyph_id) = font.charmap().map(ch) else {
        return empty;
    };
    let outlines = font.outline_glyphs();
    let Some(outline) = outlines.get(glyph_id) else {
        return empty;
    };

    let size = Size::new(px as f32);
    let mut pen = SegmentCollector::default();
    let draw_ok = match HintingInstance::new(
        &outlines,
        size,
        LocationRef::default(),
        HintingOptions::default(),
    ) {
        Ok(hinter) => outline.draw(DrawSettings::hinted(&hinter, false), &mut pen).is_ok(),
        Err(_) => {
            outline.draw(DrawSettings::unhinted(size, LocationRef::default()), &mut pen).is_ok()
        }
    };
    if !draw_ok {
        return empty;
    }
    pen.finish();
    pen.rasterize()
}

/// Collects glyph outline contours as flattened line segments in Y-down pixel
/// coordinates (baseline at y = 0), then computes exact analytic pixel area
/// coverage using the non-zero winding rule.
#[derive(Default)]
struct SegmentCollector {
    segments: Vec<(f32, f32, f32, f32)>,
    contour_start: Option<(f32, f32)>,
    current: (f32, f32),
}

impl SegmentCollector {
    fn push_segment(&mut self, x0: f32, y0: f32, x1: f32, y1: f32) {
        if x0.is_finite() && y0.is_finite() && x1.is_finite() && y1.is_finite() {
            self.segments.push((x0, y0, x1, y1));
        }
    }

    fn finish(&mut self) {
        if let Some((sx, sy)) = self.contour_start.take() {
            let (cx, cy) = self.current;
            if (cx - sx).abs() > 1e-6 || (cy - sy).abs() > 1e-6 {
                self.push_segment(cx, cy, sx, sy);
            }
        }
    }

    fn rasterize(&self) -> CachedGlyph {
        if self.segments.is_empty() {
            return CachedGlyph { left: 0, top: 0, width: 0, height: 0, alpha: Vec::new() };
        }

        let mut min_x = f32::INFINITY;
        let mut max_x = f32::NEG_INFINITY;
        let mut min_y = f32::INFINITY;
        let mut max_y = f32::NEG_INFINITY;
        for &(x0, y0, x1, y1) in &self.segments {
            min_x = min_x.min(x0).min(x1);
            max_x = max_x.max(x0).max(x1);
            min_y = min_y.min(y0).min(y1);
            max_y = max_y.max(y0).max(y1);
        }

        let left = min_x.floor() as i32;
        let top = min_y.floor() as i32;
        let right = max_x.ceil() as i32;
        let bottom = max_y.ceil() as i32;
        let width = (right - left).clamp(0, MAX_GLYPH_DIM as i32) as usize;
        let height = (bottom - top).clamp(0, MAX_GLYPH_DIM as i32) as usize;
        if width == 0 || height == 0 {
            return CachedGlyph { left, top, width: 0, height: 0, alpha: Vec::new() };
        }

        // One extra column per row receives trailing prefix-sum carry.
        let row_stride = width + 1;
        let mut deltas = vec![0.0f32; row_stride * height];
        let ox = left as f32;
        let oy = top as f32;
        let width_f = width as f32;
        let height_f = height as f32;

        for &(rx0, ry0, rx1, ry1) in &self.segments {
            let mut x0 = rx0 - ox;
            let mut y0 = ry0 - oy;
            let mut x1 = rx1 - ox;
            let mut y1 = ry1 - oy;

            let dy_total = y1 - y0;
            if dy_total.abs() < 1e-6 {
                continue;
            }
            let dir = if dy_total > 0.0 {
                1.0f32
            } else {
                std::mem::swap(&mut x0, &mut x1);
                std::mem::swap(&mut y0, &mut y1);
                -1.0f32
            };

            if y1 <= 0.0 || y0 >= height_f {
                continue;
            }
            let inv_dy = 1.0 / (y1 - y0);
            let row_start = y0.max(0.0).floor() as usize;
            let row_end = (y1.min(height_f).ceil() as usize).min(height);

            for row in row_start..row_end {
                let sy0 = y0.max(row as f32);
                let sy1 = y1.min((row + 1) as f32);
                let dy = sy1 - sy0;
                if dy <= 0.0 {
                    continue;
                }

                let t0 = (sy0 - y0) * inv_dy;
                let t1 = (sy1 - y0) * inv_dy;
                let sx0 = x0 + (x1 - x0) * t0;
                let sx1 = x0 + (x1 - x0) * t1;
                let left_x = sx0.min(sx1);
                let right_x = sx0.max(sx1);
                let row_buf = &mut deltas[row * row_stride..(row + 1) * row_stride];

                let dx = right_x - left_x;
                if dx < 1e-6 {
                    let x_mid = 0.5 * (sx0 + sx1);
                    let signed_dy = dy * dir;
                    if x_mid <= 0.0 {
                        row_buf[0] += signed_dy;
                    } else if x_mid < width_f {
                        let col = x_mid.floor() as usize;
                        if col < width {
                            let area = ((col + 1) as f32 - x_mid) * signed_dy;
                            row_buf[col] += area;
                            row_buf[col + 1] += signed_dy - area;
                        }
                    }
                    continue;
                }

                let inv_dx = 1.0 / dx;
                if left_x < 0.0 {
                    let clipped_right = right_x.min(0.0);
                    let cdy = dy * (clipped_right - left_x) * inv_dx;
                    row_buf[0] += cdy * dir;
                }

                let mut x_cur = left_x.max(0.0);
                let x_end = right_x.min(width_f);
                while x_cur < x_end {
                    let col = x_cur.floor() as usize;
                    if col >= width {
                        break;
                    }
                    let x_next = ((col + 1) as f32).min(x_end);
                    let cdy = dy * (x_next - x_cur) * inv_dx;
                    let signed_cdy = cdy * dir;
                    let x_mid = 0.5 * (x_cur + x_next);
                    let area = ((col + 1) as f32 - x_mid) * signed_cdy;
                    row_buf[col] += area;
                    row_buf[col + 1] += signed_cdy - area;
                    x_cur = x_next;
                }
            }
        }

        let mut alpha = vec![0u8; width * height];
        for row in 0..height {
            let row_buf = &deltas[row * row_stride..row * row_stride + width];
            let out_row = &mut alpha[row * width..(row + 1) * width];
            let mut acc = 0.0f32;
            for (&delta, out) in row_buf.iter().zip(out_row.iter_mut()) {
                acc += delta;
                let coverage = acc.abs().min(1.0);
                *out = (coverage * 255.0 + 0.5) as u8;
            }
        }

        CachedGlyph { left, top, width, height, alpha }
    }
}

impl OutlinePen for SegmentCollector {
    fn move_to(&mut self, x: f32, y: f32) {
        self.finish();
        // Flip Y from OpenType Y-up to image Y-down.
        let pt = (x, -y);
        self.contour_start = Some(pt);
        self.current = pt;
    }

    fn line_to(&mut self, x: f32, y: f32) {
        let next = (x, -y);
        self.push_segment(self.current.0, self.current.1, next.0, next.1);
        self.current = next;
    }

    fn quad_to(&mut self, cx0: f32, cy0: f32, x: f32, y: f32) {
        let (x0, y0) = self.current;
        let (cx, cy) = (cx0, -cy0);
        let (x1, y1) = (x, -y);
        // Wang's flatness bound at 0.25 px tolerance.
        let dev_x = x0 - 2.0 * cx + x1;
        let dev_y = y0 - 2.0 * cy + y1;
        let steps = (dev_x.hypot(dev_y)).sqrt().ceil().clamp(1.0, 32.0) as usize;
        let mut prev = (x0, y0);
        for i in 1..=steps {
            let t = i as f32 / steps as f32;
            let mt = 1.0 - t;
            let px = mt * mt * x0 + 2.0 * mt * t * cx + t * t * x1;
            let py = mt * mt * y0 + 2.0 * mt * t * cy + t * t * y1;
            self.push_segment(prev.0, prev.1, px, py);
            prev = (px, py);
        }
        self.current = (x1, y1);
    }

    fn curve_to(&mut self, cx0: f32, cy0: f32, cx1: f32, cy1: f32, x: f32, y: f32) {
        let (x0, y0) = self.current;
        let (c0x, c0y) = (cx0, -cy0);
        let (c1x, c1y) = (cx1, -cy1);
        let (x1, y1) = (x, -y);
        // Wang's cubic flatness bound at 0.25 px tolerance.
        let d0 = (x0 - 2.0 * c0x + c1x).hypot(y0 - 2.0 * c0y + c1y);
        let d1 = (c0x - 2.0 * c1x + x1).hypot(c0y - 2.0 * c1y + y1);
        let steps = (3.0 * d0.max(d1)).sqrt().ceil().clamp(1.0, 32.0) as usize;
        let mut prev = (x0, y0);
        for i in 1..=steps {
            let t = i as f32 / steps as f32;
            let mt = 1.0 - t;
            let mt2 = mt * mt;
            let t2 = t * t;
            let px = mt2 * mt * x0 + 3.0 * mt2 * t * c0x + 3.0 * mt * t2 * c1x + t2 * t * x1;
            let py = mt2 * mt * y0 + 3.0 * mt2 * t * c0y + 3.0 * mt * t2 * c1y + t2 * t * y1;
            self.push_segment(prev.0, prev.1, px, py);
            prev = (px, py);
        }
        self.current = (x1, y1);
    }

    fn close(&mut self) {
        self.finish();
    }
}

#[allow(clippy::too_many_arguments)]
fn blit_alpha_mask(
    glyph: &CachedGlyph,
    dst_x: i32,
    dst_y: i32,
    fg_luma: u8,
    y_plane: &mut [u8],
    stride: usize,
    width: usize,
    height: usize,
) {
    if glyph.width == 0 || glyph.height == 0 {
        return;
    }
    let width_i = width as i32;
    let height_i = height as i32;
    let x0 = dst_x.max(0);
    let y0 = dst_y.max(0);
    let x1 = dst_x.saturating_add(glyph.width as i32).min(width_i);
    let y1 = dst_y.saturating_add(glyph.height as i32).min(height_i);
    if x1 <= x0 || y1 <= y0 {
        return;
    }

    let fg = fg_luma as i32;
    for py in y0..y1 {
        let gy = (py - dst_y) as usize;
        let dst_row = (py as usize) * stride;
        let src_row = gy * glyph.width;
        for px in x0..x1 {
            let gx = (px - dst_x) as usize;
            let a = glyph.alpha[src_row + gx] as i32;
            if a == 0 {
                continue;
            }
            let idx = dst_row + (px as usize);
            if a == 255 {
                y_plane[idx] = fg_luma;
            } else {
                let bg = y_plane[idx] as i32;
                let blended = bg + ((fg - bg) * a + 127) / 255;
                y_plane[idx] = blended.clamp(0, 255) as u8;
            }
        }
    }
}

// ============================================================================
// Built-in 5x7 ASCII Bitmap Fallback (0x20..=0x7E)
// ============================================================================

const BITMAP_W: u32 = 5;
const BITMAP_H: u32 = 7;
const BITMAP_H_SPACING: u32 = 1;
const BITMAP_V_SPACING: u32 = 2;

fn bitmap_scale(pixel_size: u32) -> u32 {
    (pixel_size / BITMAP_H).max(1)
}

fn measure_bitmap_cell(pixel_size: u32) -> ffi::TextMetrics {
    let s = bitmap_scale(pixel_size);
    ffi::TextMetrics {
        cell_width: (BITMAP_W + BITMAP_H_SPACING) * s,
        line_height: (BITMAP_H + BITMAP_V_SPACING) * s,
        ascent: BITMAP_H * s,
    }
}

#[allow(clippy::too_many_arguments)]
fn draw_bitmap_text(
    text: &str,
    x: i32,
    y: i32,
    pixel_size: u32,
    fg_luma: u8,
    y_plane: &mut [u8],
    stride: usize,
    width: usize,
    height: usize,
) {
    let s = bitmap_scale(pixel_size) as i32;
    let advance = ((BITMAP_W + BITMAP_H_SPACING) as i32) * s;
    let width_i = width as i32;
    let height_i = height as i32;

    let mut pen_x = x;
    for ch in text.chars() {
        let code = ch as u32;
        if (0x20..=0x7E).contains(&code) {
            let rows = &BITMAP_5X7[(code - 0x20) as usize];
            for (r, &bits) in rows.iter().enumerate() {
                if bits == 0 {
                    continue;
                }
                let py0 = y.saturating_add((r as i32) * s);
                let py1 = py0.saturating_add(s).min(height_i);
                let cy0 = py0.max(0);
                if py1 <= cy0 {
                    continue;
                }
                for c in 0..(BITMAP_W as i32) {
                    if ((bits >> (4 - c)) & 1) == 0 {
                        continue;
                    }
                    let px0 = pen_x.saturating_add(c * s);
                    let px1 = px0.saturating_add(s).min(width_i);
                    let cx0 = px0.max(0);
                    if px1 <= cx0 {
                        continue;
                    }
                    for py in cy0..py1 {
                        let row_start = (py as usize) * stride;
                        y_plane[row_start + (cx0 as usize)..row_start + (px1 as usize)]
                            .fill(fg_luma);
                    }
                }
            }
        }
        pen_x = pen_x.saturating_add(advance);
    }
}

/// 5x7 printable ASCII glyphs (MSB = leftmost of 5 bits, `0x20`..'~').
/// Includes distinct slashed '0' vs 'O', crisp '5' vs 'S', and full lowercase.
#[rustfmt::skip]
const BITMAP_5X7: [[u8; 7]; 95] = [
    [0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00], // ' '
    [0x04, 0x04, 0x04, 0x04, 0x04, 0x00, 0x04], // '!'
    [0x0A, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x00], // '"'
    [0x0A, 0x1F, 0x0A, 0x0A, 0x1F, 0x0A, 0x00], // '#'
    [0x04, 0x0F, 0x14, 0x0E, 0x05, 0x1E, 0x04], // '$'
    [0x19, 0x19, 0x02, 0x04, 0x08, 0x13, 0x13], // '%'
    [0x0C, 0x12, 0x14, 0x08, 0x15, 0x12, 0x0D], // '&'
    [0x04, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00], // '\''
    [0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02], // '('
    [0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08], // ')'
    [0x00, 0x04, 0x15, 0x0E, 0x15, 0x04, 0x00], // '*'
    [0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00], // '+'
    [0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x08], // ','
    [0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00], // '-'
    [0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04], // '.'
    [0x01, 0x01, 0x02, 0x04, 0x08, 0x10, 0x10], // '/'
    [0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E], // '0' (slashed)
    [0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E], // '1'
    [0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F], // '2'
    [0x0E, 0x11, 0x01, 0x06, 0x01, 0x11, 0x0E], // '3'
    [0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02], // '4'
    [0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E], // '5'
    [0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E], // '6'
    [0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08], // '7'
    [0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E], // '8'
    [0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C], // '9'
    [0x00, 0x00, 0x04, 0x00, 0x04, 0x00, 0x00], // ':'
    [0x00, 0x00, 0x04, 0x00, 0x04, 0x04, 0x08], // ';'
    [0x02, 0x04, 0x08, 0x10, 0x08, 0x04, 0x02], // '<'
    [0x00, 0x00, 0x1F, 0x00, 0x1F, 0x00, 0x00], // '='
    [0x08, 0x04, 0x02, 0x01, 0x02, 0x04, 0x08], // '>'
    [0x0E, 0x11, 0x02, 0x04, 0x04, 0x00, 0x04], // '?'
    [0x0E, 0x11, 0x17, 0x15, 0x17, 0x10, 0x0E], // '@'
    [0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11], // 'A'
    [0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E], // 'B'
    [0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E], // 'C'
    [0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C], // 'D'
    [0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F], // 'E'
    [0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10], // 'F'
    [0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F], // 'G'
    [0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11], // 'H'
    [0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E], // 'I'
    [0x07, 0x02, 0x02, 0x02, 0x12, 0x12, 0x0C], // 'J'
    [0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11], // 'K'
    [0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F], // 'L'
    [0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11], // 'M'
    [0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11], // 'N'
    [0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E], // 'O'
    [0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10], // 'P'
    [0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D], // 'Q'
    [0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11], // 'R'
    [0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E], // 'S'
    [0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04], // 'T'
    [0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E], // 'U'
    [0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04], // 'V'
    [0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11], // 'W'
    [0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11], // 'X'
    [0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04], // 'Y'
    [0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F], // 'Z'
    [0x0E, 0x08, 0x08, 0x08, 0x08, 0x08, 0x0E], // '['
    [0x10, 0x10, 0x08, 0x04, 0x02, 0x01, 0x01], // '\\'
    [0x0E, 0x02, 0x02, 0x02, 0x02, 0x02, 0x0E], // ']'
    [0x04, 0x0A, 0x11, 0x00, 0x00, 0x00, 0x00], // '^'
    [0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F], // '_'
    [0x08, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00], // '`'
    [0x00, 0x00, 0x0E, 0x01, 0x0F, 0x11, 0x0F], // 'a'
    [0x10, 0x10, 0x1E, 0x11, 0x11, 0x11, 0x1E], // 'b'
    [0x00, 0x00, 0x0E, 0x10, 0x10, 0x11, 0x0E], // 'c'
    [0x01, 0x01, 0x0F, 0x11, 0x11, 0x11, 0x0F], // 'd'
    [0x00, 0x00, 0x0E, 0x11, 0x1F, 0x10, 0x0E], // 'e'
    [0x06, 0x08, 0x1C, 0x08, 0x08, 0x08, 0x08], // 'f'
    [0x00, 0x00, 0x0F, 0x11, 0x0F, 0x01, 0x0E], // 'g'
    [0x10, 0x10, 0x1E, 0x11, 0x11, 0x11, 0x11], // 'h'
    [0x04, 0x00, 0x0C, 0x04, 0x04, 0x04, 0x0E], // 'i'
    [0x02, 0x00, 0x06, 0x02, 0x02, 0x12, 0x0C], // 'j'
    [0x10, 0x10, 0x12, 0x14, 0x18, 0x14, 0x12], // 'k'
    [0x0C, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E], // 'l'
    [0x00, 0x00, 0x1A, 0x15, 0x15, 0x15, 0x15], // 'm'
    [0x00, 0x00, 0x1E, 0x11, 0x11, 0x11, 0x11], // 'n'
    [0x00, 0x00, 0x0E, 0x11, 0x11, 0x11, 0x0E], // 'o'
    [0x00, 0x00, 0x1E, 0x11, 0x1E, 0x10, 0x10], // 'p'
    [0x00, 0x00, 0x0F, 0x11, 0x0F, 0x01, 0x01], // 'q'
    [0x00, 0x00, 0x16, 0x19, 0x10, 0x10, 0x10], // 'r'
    [0x00, 0x00, 0x0F, 0x10, 0x0E, 0x01, 0x1E], // 's'
    [0x08, 0x08, 0x1C, 0x08, 0x08, 0x09, 0x06], // 't'
    [0x00, 0x00, 0x11, 0x11, 0x11, 0x13, 0x0D], // 'u'
    [0x00, 0x00, 0x11, 0x11, 0x11, 0x0A, 0x04], // 'v'
    [0x00, 0x00, 0x11, 0x11, 0x15, 0x15, 0x0A], // 'w'
    [0x00, 0x00, 0x11, 0x0A, 0x04, 0x0A, 0x11], // 'x'
    [0x00, 0x00, 0x11, 0x11, 0x0F, 0x01, 0x0E], // 'y'
    [0x00, 0x00, 0x1F, 0x02, 0x04, 0x08, 0x1F], // 'z'
    [0x02, 0x04, 0x04, 0x08, 0x04, 0x04, 0x02], // '{'
    [0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04], // '|'
    [0x08, 0x04, 0x04, 0x02, 0x04, 0x04, 0x08], // '}'
    [0x00, 0x00, 0x08, 0x15, 0x02, 0x00, 0x00], // '~'
];

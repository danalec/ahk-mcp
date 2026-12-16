// SPDX-License-Identifier: Apache-2.0

//! Pure `#![no_std]` + `alloc` software rasterizer for VST hardware patchbay UI.
//!
//! Draws straight `0xAARRGGBB` into an in-memory pixel buffer with integer
//! source-over blending, soft outer drop shadows, brushed-metal gradients,
//! 4x4 supersampled rounded corners, antialiased SDF circles & capsule Bezier
//! patch cables, oscilloscope sparklines, radial LED bloom, 3-lamp traffic-light
//! semaphores, metallic jacks, and segmented VU level meters.

use alloc::{vec, vec::Vec};

use crate::font::{draw_text, measure_text};
use crate::model::{Rect, SemaphoreState};
use crate::theme::{Palette, with_alpha};

pub const SCALE_PERCENT: u32 = 100;

/// Convert model units into device pixels at `scale` (percent, 100 = 1x).
#[inline]
pub fn device_pixels(units: u32, scale: u32) -> u32 {
    (units * scale + SCALE_PERCENT / 2) / SCALE_PERCENT
}

/// Convert device pixels back into model units at `scale`.
#[inline]
pub fn model_pixels(px: i32, scale: u32) -> i32 {
    if scale == 0 {
        return px;
    }
    let abs = px.unsigned_abs();
    let m = ((abs * SCALE_PERCENT + scale / 2) / scale) as i32;
    if px < 0 { -m } else { m }
}

/// Fast `#![no_std]` Newton-Raphson square root for `f32`.
#[inline]
fn sqrt_f32(x: f32) -> f32 {
    if x <= 0.0 {
        return 0.0;
    }
    let mut g = x * 0.5 + 0.5;
    for _ in 0..6 {
        g = 0.5 * (g + x / g);
    }
    g
}

#[derive(Debug, Clone)]
pub struct Surface {
    pub width: u32,
    pub height: u32,
    pub pixels: Vec<u32>,
    pub scale: u32,
    origin_x: i32,
    origin_y: i32,
    clip_px: Option<(i32, i32, i32, i32)>,
}

impl Surface {
    pub fn new(width: u32, height: u32, scale: u32) -> Self {
        let len = (width as usize).saturating_mul(height as usize);
        Self {
            width,
            height,
            pixels: vec![0u32; len],
            scale: scale.max(50),
            origin_x: 0,
            origin_y: 0,
            clip_px: None,
        }
    }

    pub fn resize(&mut self, width: u32, height: u32, scale: u32) {
        self.width = width;
        self.height = height;
        self.scale = scale.max(50);
        let len = (width as usize).saturating_mul(height as usize);
        self.pixels.clear();
        self.pixels.resize(len, 0);
        self.clip_px = None;
    }

    pub fn set_origin(&mut self, ox: i32, oy: i32) {
        self.origin_x = ox;
        self.origin_y = oy;
    }

    #[inline]
    pub fn px(&self, units: i32) -> i32 {
        let s = device_pixels(units.unsigned_abs(), self.scale) as i32;
        if units < 0 { -s } else { s }
    }

    #[inline]
    fn px_x(&self, units: i32) -> i32 {
        self.px(units + self.origin_x)
    }

    #[inline]
    fn px_y(&self, units: i32) -> i32 {
        self.px(units + self.origin_y)
    }

    pub fn clear(&mut self, argb: u32) {
        self.pixels.fill(argb);
    }

    /// Set clip rectangle in model units (relative to current origin).
    pub fn set_clip(&mut self, rect: Rect) {
        let x0 = self.px_x(rect.x).max(0);
        let y0 = self.px_y(rect.y).max(0);
        let x1 = self.px_x(rect.x + rect.w).min(self.width as i32);
        let y1 = self.px_y(rect.y + rect.h).min(self.height as i32);
        self.clip_px = Some((x0, y0, x1, y1));
    }

    pub fn clear_clip(&mut self) {
        self.clip_px = None;
    }

    #[inline]
    fn bounds(&self) -> (i32, i32, i32, i32) {
        match self.clip_px {
            Some(c) => c,
            None => (0, 0, self.width as i32, self.height as i32),
        }
    }

    #[inline]
    fn visible(&self, x: i32, y: i32, w: i32, h: i32) -> Option<(i32, i32, i32, i32)> {
        if w <= 0 || h <= 0 {
            return None;
        }
        let (bx0, by0, bx1, by1) = self.bounds();
        let x0 = x.max(bx0);
        let y0 = y.max(by0);
        let x1 = (x + w).min(bx1);
        let y1 = (y + h).min(by1);
        if x0 < x1 && y0 < y1 {
            Some((x0, y0, x1, y1))
        } else {
            None
        }
    }

    #[inline]
    pub fn blend_px(&mut self, x: i32, y: i32, argb: u32) {
        let (bx0, by0, bx1, by1) = self.bounds();
        if x < bx0 || y < by0 || x >= bx1 || y >= by1 {
            return;
        }
        let idx = y as usize * self.width as usize + x as usize;
        self.pixels[idx] = blend_pixel(self.pixels[idx], argb);
    }

    #[inline]
    fn blend_coverage(&mut self, x: i32, y: i32, argb: u32, cov: u32) {
        if cov == 0 {
            return;
        }
        let sa = (argb >> 24) & 0xFF;
        let eff_a = (sa * cov.min(255) + 127) / 255;
        if eff_a == 0 {
            return;
        }
        self.blend_px(x, y, (argb & 0x00FF_FFFF) | (eff_a << 24));
    }

    pub fn fill_rect(&mut self, x: i32, y: i32, w: i32, h: i32, argb: u32) {
        let x0 = self.px_x(x);
        let y0 = self.px_y(y);
        let x1 = self.px_x(x + w);
        let y1 = self.px_y(y + h);
        self.fill_rect_px(x0, y0, x1 - x0, y1 - y0, argb);
    }

    pub fn fill_rect_px(&mut self, x: i32, y: i32, w: i32, h: i32, argb: u32) {
        let Some((vx0, vy0, vx1, vy1)) = self.visible(x, y, w, h) else {
            return;
        };
        let sa = (argb >> 24) & 0xFF;
        if sa == 0 {
            return;
        }
        for py in vy0..vy1 {
            let row = py as usize * self.width as usize;
            if sa == 255 {
                self.pixels[row + vx0 as usize..row + vx1 as usize].fill(argb);
            } else {
                for px in vx0..vx1 {
                    self.pixels[row + px as usize] =
                        blend_pixel(self.pixels[row + px as usize], argb);
                }
            }
        }
    }

    pub fn hline(&mut self, x0: i32, x1: i32, y: i32, argb: u32) {
        let a = x0.min(x1);
        let b = x0.max(x1);
        self.fill_rect(a, y, b - a + 1, 1, argb);
    }

    pub fn vline(&mut self, x: i32, y0: i32, y1: i32, argb: u32) {
        let a = y0.min(y1);
        let b = y0.max(y1);
        self.fill_rect(x, a, 1, b - a + 1, argb);
    }

    pub fn fill_round_rect(&mut self, x: i32, y: i32, w: i32, h: i32, radius: u32, argb: u32) {
        let x0 = self.px_x(x);
        let y0 = self.px_y(y);
        let x1 = self.px_x(x + w);
        let y1 = self.px_y(y + h);
        let (dw, dh) = (x1 - x0, y1 - y0);
        let r = self.px(radius as i32).min(dw.min(dh) / 2);
        if r <= 0 {
            self.fill_rect_px(x0, y0, dw, dh, argb);
            return;
        }
        let Some((vx0, vy0, vx1, vy1)) = self.visible(x0, y0, dw, dh) else {
            return;
        };
        for py in vy0..vy1 {
            for px in vx0..vx1 {
                let cov = round_rect_coverage(px, py, x0, y0, dw, dh, r);
                self.blend_coverage(px, py, argb, cov);
            }
        }
    }

    /// Rounded rectangle filled with a vertical gradient + subtle brushed aluminum grain.
    #[allow(clippy::too_many_arguments)]
    pub fn fill_round_rect_brushed(
        &mut self,
        x: i32,
        y: i32,
        w: i32,
        h: i32,
        radius: u32,
        top_argb: u32,
        bot_argb: u32,
        alpha_override: u8,
    ) {
        let x0 = self.px_x(x);
        let y0 = self.px_y(y);
        let x1 = self.px_x(x + w);
        let y1 = self.px_y(y + h);
        let (dw, dh) = (x1 - x0, y1 - y0);
        let r = self.px(radius as i32).min(dw.min(dh) / 2);
        let Some((vx0, vy0, vx1, vy1)) = self.visible(x0, y0, dw, dh) else {
            return;
        };
        let span = (dh - 1).max(1) as u32;
        for py in vy0..vy1 {
            let t = ((py - y0).max(0) as u32 * 255) / span;
            let mut row_col = lerp_argb(top_argb, bot_argb, t);
            // Subtle brushed horizontal grain every other scanline
            let grain = if (py & 1) == 0 { 2i32 } else { -2i32 };
            let rr = (((row_col >> 16) & 0xFF) as i32 + grain).clamp(0, 255) as u32;
            let gg = (((row_col >> 8) & 0xFF) as i32 + grain).clamp(0, 255) as u32;
            let bb = ((row_col & 0xFF) as i32 + grain).clamp(0, 255) as u32;
            row_col = ((alpha_override as u32) << 24) | (rr << 16) | (gg << 8) | bb;

            for px in vx0..vx1 {
                let cov = if r > 0 {
                    round_rect_coverage(px, py, x0, y0, dw, dh, r)
                } else {
                    255
                };
                self.blend_coverage(px, py, row_col, cov);
            }
        }
    }

    /// Soft outer drop shadow around the floating chassis (`spread` in model units).
    #[allow(clippy::too_many_arguments)]
    pub fn draw_drop_shadow(
        &mut self,
        x: i32,
        y: i32,
        w: i32,
        h: i32,
        radius: u32,
        spread: i32,
        max_alpha: u8,
    ) {
        let sp = spread.max(2);
        for layer in (1..=sp).rev() {
            let t = (sp - layer + 1) as u32;
            let a = (t * t * (max_alpha as u32)) / ((sp as u32) * (sp as u32) * 3);
            if a == 0 {
                continue;
            }
            let expand = layer;
            let y_shift = (layer / 3).max(1);
            self.fill_round_rect(
                x - expand,
                y - expand / 2 + y_shift,
                w + expand * 2,
                h + expand + y_shift,
                radius + (expand as u32 / 2),
                (a.min(255)) << 24,
            );
        }
    }

    #[allow(clippy::too_many_arguments)]
    pub fn stroke_round_rect(
        &mut self,
        x: i32,
        y: i32,
        w: i32,
        h: i32,
        radius: u32,
        thickness: u32,
        argb: u32,
    ) {
        let x0 = self.px_x(x);
        let y0 = self.px_y(y);
        let x1 = self.px_x(x + w);
        let y1 = self.px_y(y + h);
        let (dw, dh) = (x1 - x0, y1 - y0);
        let t = self.px(thickness as i32).max(1);
        if dw <= 0 || dh <= 0 {
            return;
        }
        if t * 2 >= dw.min(dh) {
            self.fill_round_rect(x, y, w, h, radius, argb);
            return;
        }
        let Some((vx0, vy0, vx1, vy1)) = self.visible(x0, y0, dw, dh) else {
            return;
        };
        let r = self.px(radius as i32).min(dw.min(dh) / 2);
        let (iw, ih) = (dw - 2 * t, dh - 2 * t);
        let ir = (r - t).max(0).min(iw.min(ih) / 2);
        for py in vy0..vy1 {
            for px in vx0..vx1 {
                let outer = round_rect_coverage(px, py, x0, y0, dw, dh, r);
                let inner = round_rect_coverage(px, py, x0 + t, y0 + t, iw, ih, ir);
                self.blend_coverage(px, py, argb, outer.saturating_sub(inner));
            }
        }
    }

    /// Antialiased filled circle centered at model `(cx, cy)` with model radius `r`.
    pub fn fill_circle(&mut self, cx: i32, cy: i32, r_units: i32, argb: u32) {
        let cx_p = self.px_x(cx) as f32 + 0.5;
        let cy_p = self.px_y(cy) as f32 + 0.5;
        let r = self.px(r_units).max(1) as f32;
        let box_r = (r + 2.0) as i32;
        let Some((vx0, vy0, vx1, vy1)) = self.visible(
            cx_p as i32 - box_r,
            cy_p as i32 - box_r,
            box_r * 2 + 1,
            box_r * 2 + 1,
        ) else {
            return;
        };
        for py in vy0..vy1 {
            let dy = (py as f32 + 0.5) - cy_p;
            for px in vx0..vx1 {
                let dx = (px as f32 + 0.5) - cx_p;
                let dist = sqrt_f32(dx * dx + dy * dy);
                let edge = (r + 0.5 - dist).clamp(0.0, 1.0);
                let cov = (edge * 255.0 + 0.5) as u32;
                self.blend_coverage(px, py, argb, cov);
            }
        }
    }

    /// Antialiased stroked circle centered at model `(cx, cy)`.
    pub fn stroke_circle(&mut self, cx: i32, cy: i32, r_units: i32, thickness: i32, argb: u32) {
        let cx_p = self.px_x(cx) as f32 + 0.5;
        let cy_p = self.px_y(cy) as f32 + 0.5;
        let r = self.px(r_units).max(1) as f32;
        let half_t = (self.px(thickness).max(1) as f32) * 0.5;
        let box_r = (r + half_t + 2.0) as i32;
        let Some((vx0, vy0, vx1, vy1)) = self.visible(
            cx_p as i32 - box_r,
            cy_p as i32 - box_r,
            box_r * 2 + 1,
            box_r * 2 + 1,
        ) else {
            return;
        };
        for py in vy0..vy1 {
            let dy = (py as f32 + 0.5) - cy_p;
            for px in vx0..vx1 {
                let dx = (px as f32 + 0.5) - cx_p;
                let dist = sqrt_f32(dx * dx + dy * dy);
                let d_ring = (dist - r).abs();
                let cov = ((half_t + 0.5 - d_ring).clamp(0.0, 1.0) * 255.0 + 0.5) as u32;
                self.blend_coverage(px, py, argb, cov);
            }
        }
    }

    /// Soft radial LED bloom centered at `(cx, cy)`.
    pub fn draw_radial_glow(&mut self, cx: i32, cy: i32, r_units: i32, rgb: u32, max_alpha: u8) {
        let cx_p = self.px_x(cx) as f32 + 0.5;
        let cy_p = self.px_y(cy) as f32 + 0.5;
        let r = self.px(r_units).max(1) as f32;
        let box_r = r as i32 + 1;
        let Some((vx0, vy0, vx1, vy1)) = self.visible(
            cx_p as i32 - box_r,
            cy_p as i32 - box_r,
            box_r * 2 + 1,
            box_r * 2 + 1,
        ) else {
            return;
        };
        for py in vy0..vy1 {
            let dy = (py as f32 + 0.5) - cy_p;
            for px in vx0..vx1 {
                let dx = (px as f32 + 0.5) - cx_p;
                let d = sqrt_f32(dx * dx + dy * dy);
                if d < r {
                    let t = 1.0 - (d / r);
                    let falloff = t * t;
                    let a = (falloff * max_alpha as f32) as u32;
                    if a > 0 {
                        self.blend_px(px, py, (rgb & 0x00FF_FFFF) | (a << 24));
                    }
                }
            }
        }
    }

    /// Draw a VST 3-lamp vertical traffic-light semaphore at `(x, y)` (`16 x 38`).
    pub fn draw_semaphore(
        &mut self,
        x: i32,
        y: i32,
        state: SemaphoreState,
        pal: &Palette,
        tick: u32,
    ) {
        self.fill_round_rect(x, y, 16, 38, 4, pal.sem_housing);
        self.stroke_round_rect(x, y, 16, 38, 4, 1, pal.sem_housing_border);

        let phase = (tick % 30) as i32;
        let tri = if phase < 15 { phase } else { 30 - phase };
        let pulse_alpha = 140 + (tri * 110 / 15) as u8;

        let cx = x + 8;
        let lamps = [
            (
                y + 8,
                pal.sem_red,
                pal.sem_red_dim,
                matches!(state, SemaphoreState::Error),
            ),
            (
                y + 19,
                pal.sem_amber,
                pal.sem_amber_dim,
                matches!(state, SemaphoreState::Degraded | SemaphoreState::Probing),
            ),
            (
                y + 30,
                pal.sem_green,
                pal.sem_green_dim,
                matches!(state, SemaphoreState::Ok),
            ),
        ];

        for (cy, lit_col, dim_col, is_lit) in lamps {
            if is_lit {
                let glow_a = if matches!(state, SemaphoreState::Probing) {
                    (pulse_alpha / 2).max(55)
                } else {
                    115
                };
                self.draw_radial_glow(cx, cy, 11, lit_col, glow_a);
                let lamp_col = if matches!(state, SemaphoreState::Probing) {
                    with_alpha(lit_col, pulse_alpha)
                } else {
                    lit_col
                };
                self.fill_circle(cx, cy, 4, lamp_col);
                self.fill_circle(cx - 1, cy - 1, 1, 0xCC_FF_FF_FF);
            } else {
                let c = if matches!(state, SemaphoreState::Disabled) {
                    pal.sem_off_dim
                } else {
                    dim_col
                };
                self.fill_circle(cx, cy, 4, c);
            }
        }
    }

    /// Draw a single VST hardware jewel LED with metallic bezel, radial bloom, and specular dot.
    #[allow(clippy::too_many_arguments)]
    pub fn draw_led_jewel(
        &mut self,
        cx: i32,
        cy: i32,
        radius: i32,
        color: u32,
        lit: bool,
        pulsing: bool,
        pal: &Palette,
        tick: u32,
    ) {
        let r = radius.max(2);
        self.fill_circle(cx, cy, r + 2, pal.sem_housing);
        self.stroke_circle(cx, cy, r + 2, 1, pal.sem_housing_border);

        if lit {
            let phase = (tick % 30) as i32;
            let tri = if phase < 15 { phase } else { 30 - phase };
            let pulse_a = 150 + (tri * 105 / 15) as u8;
            let glow_a = if pulsing { (pulse_a / 2).max(55) } else { 115 };
            self.draw_radial_glow(cx, cy, r * 2 + 4, color, glow_a);
            let dome = if pulsing {
                with_alpha(color, pulse_a)
            } else {
                color
            };
            self.fill_circle(cx, cy, r, dome);
            let spec_off = (r / 3).max(1);
            self.fill_circle(cx - spec_off, cy - spec_off, 1, 0xD8_FF_FF_FF);
        } else {
            self.fill_circle(cx, cy, r, pal.sem_off_dim);
        }
    }

    /// Draw a 1/4" VST hardware audio jack centered at `(cx, cy)`.
    pub fn draw_jack(
        &mut self,
        cx: i32,
        cy: i32,
        state: SemaphoreState,
        is_input: bool,
        pal: &Palette,
    ) {
        let ring = if is_input {
            pal.jack_steel
        } else {
            pal.jack_brass
        };
        let accent = state.color_in(pal);
        self.fill_circle(cx, cy, 6, 0xFF_2A_2F_3A);
        self.stroke_circle(cx, cy, 5, 1, ring);
        self.fill_circle(cx, cy, 3, pal.jack_hole);
        if !matches!(state, SemaphoreState::Disabled | SemaphoreState::Idle) {
            self.draw_radial_glow(cx, cy, 7, accent, 70);
            self.fill_circle(cx, cy, 2, with_alpha(accent, 210));
        }
    }

    /// Draw a segmented LED VU level bargraph.
    pub fn draw_vu_meter(&mut self, x: i32, y: i32, segments: usize, lit: usize, pal: &Palette) {
        let seg_w = 5;
        let seg_h = 6;
        let gap = 2;
        for i in 0..segments {
            let sx = x + (i as i32) * (seg_w + gap);
            let col = if i < lit {
                if i * 10 >= segments * 8 {
                    pal.vu_red
                } else if i * 10 >= segments * 5 {
                    pal.vu_amber
                } else {
                    pal.vu_green
                }
            } else {
                pal.vu_off
            };
            self.fill_rect(sx, y, seg_w, seg_h, col);
        }
    }

    /// Draw an oscilloscope-style RTT sparkline chart inside `(x, y, w, h)`.
    #[allow(clippy::too_many_arguments)]
    pub fn draw_sparkline(
        &mut self,
        x: i32,
        y: i32,
        w: i32,
        h: i32,
        samples: &[u32],
        line_col: u32,
        fill_col: u32,
        bg_col: u32,
        grid_col: u32,
    ) {
        self.fill_round_rect(x, y, w, h, 4, bg_col);
        self.stroke_round_rect(x, y, w, h, 4, 1, grid_col);

        let mid_y = y + h / 2;
        self.hline(x + 2, x + w - 3, mid_y, with_alpha(grid_col, 90));

        if samples.is_empty() {
            return;
        }
        let max_v = samples.iter().copied().max().unwrap_or(1).max(10);
        let inner_w = (w - 8).max(4);
        let inner_h = (h - 8).max(4);
        let base_y = y + h - 4;

        let n = samples.len();
        let mut pts = Vec::with_capacity(n);
        for (i, &val) in samples.iter().enumerate() {
            let px_m = if n == 1 {
                x + 4 + inner_w / 2
            } else {
                x + 4 + (i as i32 * inner_w) / (n as i32 - 1)
            };
            let py_m = base_y - ((val as i32 * inner_h) / max_v as i32).clamp(1, inner_h);
            pts.push((px_m, py_m));
        }

        // Subtle area fill under bars/curve
        for &(px_m, py_m) in &pts {
            let bar_h = (base_y - py_m).max(1);
            self.fill_rect(px_m, py_m, 2, bar_h, fill_col);
        }

        // Antialiased line segments connecting points
        for i in 0..pts.len().saturating_sub(1) {
            let ax = self.px_x(pts[i].0) as f32 + 0.5;
            let ay = self.px_y(pts[i].1) as f32 + 0.5;
            let bx = self.px_x(pts[i + 1].0) as f32 + 0.5;
            let by = self.px_y(pts[i + 1].1) as f32 + 0.5;
            let rad = (self.px(1) as f32 * 0.85).max(0.9);
            self.draw_capsule(ax, ay, bx, by, rad, line_col);
        }

        if let Some(&(lx, ly)) = pts.last() {
            self.draw_radial_glow(lx, ly, 5, line_col, 130);
            self.fill_circle(lx, ly, 2, 0xFF_FF_FF_FF);
        }
    }

    /// Draw an antialiased cubic Bezier catenary patch cable and return its midpoint in model coordinates.
    #[allow(clippy::too_many_arguments)]
    pub fn draw_patch_cable(
        &mut self,
        x0: i32,
        y0: i32,
        x1: i32,
        y1: i32,
        color: u32,
        dashed: bool,
        emphasized: bool,
        animated: bool,
        bidirectional: bool,
        tick: u32,
    ) -> (i32, i32) {
        let p0x = self.px_x(x0) as f32 + 0.5;
        let p0y = self.px_y(y0) as f32 + 0.5;
        let p3x = self.px_x(x1) as f32 + 0.5;
        let p3y = self.px_y(y1) as f32 + 0.5;

        let dx = (p3x - p0x).abs();
        let handle = (dx * 0.45).max(self.px(32) as f32);
        let sag = self.px(12) as f32 + (dx * 0.04);

        let p1x = p0x + handle;
        let p1y = p0y + sag;
        let p2x = p3x - handle;
        let p2y = p3y + sag;

        let steps = 44usize;
        let mut pts = Vec::with_capacity(steps + 1);
        for i in 0..=steps {
            let t = i as f32 / steps as f32;
            pts.push(eval_bezier(p0x, p0y, p1x, p1y, p2x, p2y, p3x, p3y, t));
        }

        let base_r = self.px(if emphasized { 3 } else { 2 }).max(2) as f32 * 0.65;
        let body_alpha = if emphasized { 245 } else { 185 };

        for i in 0..steps {
            if dashed && (i % 4 >= 2) {
                continue;
            }
            let (ax, ay) = pts[i];
            let (bx, by) = pts[i + 1];
            self.draw_capsule(ax, ay + 2.0, bx, by + 2.0, base_r + 1.0, 0x55_00_00_00);
        }

        let jacket_col = with_alpha(color, body_alpha);
        let core_col = with_alpha(0xFF_FF_FF_FF, if emphasized { 125 } else { 70 });
        for i in 0..steps {
            if dashed && (i % 4 >= 2) {
                continue;
            }
            let (ax, ay) = pts[i];
            let (bx, by) = pts[i + 1];
            self.draw_capsule(ax, ay, bx, by, base_r, jacket_col);
            self.draw_capsule(
                ax,
                ay - 0.5,
                bx,
                by - 0.5,
                (base_r * 0.35).max(0.6),
                core_col,
            );
        }

        if animated && !dashed {
            let t1 = ((tick % 60) as f32) / 60.0;
            let (px1, py1) = eval_bezier(p0x, p0y, p1x, p1y, p2x, p2y, p3x, p3y, t1);
            self.draw_pulse_dot_px(px1, py1, color);
            if bidirectional {
                let t2 = 1.0 - t1;
                let (px2, py2) = eval_bezier(p0x, p0y, p1x, p1y, p2x, p2y, p3x, p3y, t2);
                self.draw_pulse_dot_px(px2, py2, color);
            }
        }

        let (mx_p, my_p) = pts[steps / 2];
        (
            model_pixels(mx_p as i32, self.scale) - self.origin_x,
            model_pixels(my_p as i32, self.scale) - self.origin_y,
        )
    }

    /// Floating tooltip pill clamped inside `[0..max_w, 0..max_h]` (origin-relative).
    pub fn draw_tooltip(
        &mut self,
        ax: i32,
        ay: i32,
        max_w: i32,
        max_h: i32,
        text: &str,
        pal: &Palette,
    ) {
        let tw = measure_text(text, 1);
        let w = tw + 14;
        let h = 18;
        let tx = (ax + 12).clamp(8, (max_w - w - 8).max(8));
        let ty = if ay + 24 + h < max_h {
            ay + 18
        } else {
            (ay - h - 8).max(8)
        };
        self.fill_round_rect(tx + 1, ty + 2, w, h, 4, 0x88_00_00_00);
        self.fill_round_rect(tx, ty, w, h, 4, pal.oled_bg);
        self.stroke_round_rect(tx, ty, w, h, 4, 1, pal.card_selected);
        draw_text(self, tx + 7, ty + 6, text, pal.text_primary, 1);
    }

    /// Fill rectangle `(x, y, w, h)` with crisp 45-degree alternating hazard stripes.
    #[allow(clippy::too_many_arguments)]
    pub fn draw_hazard_stripes(
        &mut self,
        x: i32,
        y: i32,
        w: i32,
        h: i32,
        col_a: u32,
        col_b: u32,
        pitch: i32,
    ) {
        let x0 = self.px_x(x);
        let y0 = self.px_y(y);
        let x1 = self.px_x(x + w);
        let y1 = self.px_y(y + h);
        let Some((vx0, vy0, vx1, vy1)) = self.visible(x0, y0, x1 - x0, y1 - y0) else {
            return;
        };
        let p = self.px(pitch).max(2);
        for py in vy0..vy1 {
            let row_off = (py as usize) * (self.width as usize);
            for px in vx0..vx1 {
                let stripe = (((px - x0) + (py - y0)).rem_euclid(p * 2)) < p;
                self.pixels[row_off + px as usize] = if stripe { col_a } else { col_b };
            }
        }
    }

    /// Subtle alternating 1px CRT scanline overlay across `(x, y, w, h)`.
    pub fn draw_scanlines(&mut self, x: i32, y: i32, w: i32, h: i32, tint_argb: u32) {
        let x0 = self.px_x(x);
        let y0 = self.px_y(y);
        let x1 = self.px_x(x + w);
        let y1 = self.px_y(y + h);
        let Some((vx0, vy0, vx1, vy1)) = self.visible(x0, y0, x1 - x0, y1 - y0) else {
            return;
        };
        for py in (vy0..vy1).step_by(2) {
            for px in vx0..vx1 {
                self.blend_px(px, py, tint_argb);
            }
        }
    }

    fn draw_pulse_dot_px(&mut self, cx: f32, cy: f32, rgb: u32) {
        let r = self.px(6).max(4) as f32;
        let box_r = r as i32 + 1;
        let Some((vx0, vy0, vx1, vy1)) = self.visible(
            cx as i32 - box_r,
            cy as i32 - box_r,
            box_r * 2 + 1,
            box_r * 2 + 1,
        ) else {
            return;
        };
        for py in vy0..vy1 {
            let dy = (py as f32 + 0.5) - cy;
            for px in vx0..vx1 {
                let dx = (px as f32 + 0.5) - cx;
                let d = sqrt_f32(dx * dx + dy * dy);
                if d < r {
                    let t = 1.0 - (d / r);
                    let a = (t * t * 180.0) as u32;
                    self.blend_px(px, py, (rgb & 0x00FF_FFFF) | (a << 24));
                }
                if d < 2.1 {
                    let core = ((2.1 - d).clamp(0.0, 1.0) * 240.0) as u32;
                    self.blend_px(px, py, 0x00FF_FFFF | (core << 24));
                }
            }
        }
    }

    fn draw_capsule(&mut self, ax: f32, ay: f32, bx: f32, by: f32, radius: f32, argb: u32) {
        let min_x = ax.min(bx) - radius - 1.5;
        let min_y = ay.min(by) - radius - 1.5;
        let max_x = ax.max(bx) + radius + 1.5;
        let max_y = ay.max(by) + radius + 1.5;
        let Some((vx0, vy0, vx1, vy1)) = self.visible(
            min_x as i32,
            min_y as i32,
            (max_x - min_x) as i32 + 2,
            (max_y - min_y) as i32 + 2,
        ) else {
            return;
        };
        let abx = bx - ax;
        let aby = by - ay;
        let ab_len2 = abx * abx + aby * aby;
        for py in vy0..vy1 {
            let ppy = py as f32 + 0.5;
            for px in vx0..vx1 {
                let ppx = px as f32 + 0.5;
                let t = if ab_len2 > 0.0001 {
                    (((ppx - ax) * abx + (ppy - ay) * aby) / ab_len2).clamp(0.0, 1.0)
                } else {
                    0.0
                };
                let cx = ax + t * abx;
                let cy = ay + t * aby;
                let d = sqrt_f32((ppx - cx) * (ppx - cx) + (ppy - cy) * (ppy - cy));
                let cov = ((radius + 0.6 - d).clamp(0.0, 1.0) * 255.0 + 0.5) as u32;
                self.blend_coverage(px, py, argb, cov);
            }
        }
    }

    /// Write premultiplied BGRA pixels (`0xAARRGGBB` little-endian `[B, G, R, A]`) for Win32 `UpdateLayeredWindow`.
    pub fn to_premultiplied_bgra(&self, out: &mut [u32]) {
        for (dst, &p) in out.iter_mut().zip(self.pixels.iter()) {
            let a = (p >> 24) & 0xFF;
            if a == 0 {
                *dst = 0;
            } else if a == 255 {
                *dst = p;
            } else {
                let r = (((p >> 16) & 0xFF) * a + 127) / 255;
                let g = (((p >> 8) & 0xFF) * a + 127) / 255;
                let b = ((p & 0xFF) * a + 127) / 255;
                *dst = (a << 24) | (r << 16) | (g << 8) | b;
            }
        }
    }

    /// Composite pixels onto solid `bg_rgb` for X11 24/32-bit `XPutImage`.
    pub fn composite_opaque(&self, out: &mut [u32], bg_rgb: u32) {
        let bg = 0xFF00_0000 | (bg_rgb & 0x00FF_FFFF);
        for (dst, &p) in out.iter_mut().zip(self.pixels.iter()) {
            *dst = blend_pixel(bg, p);
        }
    }

    /// Encode the rendered surface over a solid `bg_rgb` backdrop into a standard 24-bit BMP.
    pub fn encode_bmp_24(&self, bg_rgb: u32) -> Vec<u8> {
        let w = self.width as usize;
        let h = self.height as usize;
        let row_bytes = w * 3;
        let pad = (4 - (row_bytes % 4)) % 4;
        let stride = row_bytes + pad;
        let pixel_bytes = stride * h;
        let file_size = 54 + pixel_bytes;

        let mut out = Vec::with_capacity(file_size);
        out.extend_from_slice(b"BM");
        out.extend_from_slice(&(file_size as u32).to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&54u32.to_le_bytes());
        out.extend_from_slice(&40u32.to_le_bytes());
        out.extend_from_slice(&(w as i32).to_le_bytes());
        out.extend_from_slice(&(h as i32).to_le_bytes());
        out.extend_from_slice(&1u16.to_le_bytes());
        out.extend_from_slice(&24u16.to_le_bytes());
        out.extend_from_slice(&0u32.to_le_bytes());
        out.extend_from_slice(&(pixel_bytes as u32).to_le_bytes());
        out.extend_from_slice(&2835i32.to_le_bytes());
        out.extend_from_slice(&2835i32.to_le_bytes());
        out.extend_from_slice(&0u32.to_le_bytes());
        out.extend_from_slice(&0u32.to_le_bytes());

        let bg = 0xFF00_0000 | (bg_rgb & 0x00FF_FFFF);
        for row in (0..h).rev() {
            let row_start = row * w;
            for col in 0..w {
                let comp = blend_pixel(bg, self.pixels[row_start + col]);
                out.push((comp & 0xFF) as u8);
                out.push(((comp >> 8) & 0xFF) as u8);
                out.push(((comp >> 16) & 0xFF) as u8);
            }
            out.resize(out.len() + pad, 0);
        }
        out
    }
}

#[inline]
fn lerp_argb(a: u32, b: u32, t: u32) -> u32 {
    let t = t.min(255);
    let inv = 255 - t;
    let aa = (((a >> 24) & 0xFF) * inv + ((b >> 24) & 0xFF) * t + 127) / 255;
    let rr = (((a >> 16) & 0xFF) * inv + ((b >> 16) & 0xFF) * t + 127) / 255;
    let gg = (((a >> 8) & 0xFF) * inv + ((b >> 8) & 0xFF) * t + 127) / 255;
    let bb = ((a & 0xFF) * inv + (b & 0xFF) * t + 127) / 255;
    (aa << 24) | (rr << 16) | (gg << 8) | bb
}

#[inline]
#[allow(clippy::too_many_arguments)]
fn eval_bezier(
    p0x: f32,
    p0y: f32,
    p1x: f32,
    p1y: f32,
    p2x: f32,
    p2y: f32,
    p3x: f32,
    p3y: f32,
    t: f32,
) -> (f32, f32) {
    let u = 1.0 - t;
    let tt = t * t;
    let uu = u * u;
    let uuu = uu * u;
    let ttt = tt * t;
    (
        uuu * p0x + 3.0 * uu * t * p1x + 3.0 * u * tt * p2x + ttt * p3x,
        uuu * p0y + 3.0 * uu * t * p1y + 3.0 * u * tt * p2y + ttt * p3y,
    )
}

/// Integer source-over blending (`0xAARRGGBB`).
#[inline]
pub fn blend_pixel(dst: u32, src: u32) -> u32 {
    let sa = (src >> 24) & 0xFF;
    if sa == 0 {
        return dst;
    }
    if sa == 255 {
        return src;
    }
    let da = (dst >> 24) & 0xFF;
    let inv = 255 - sa;
    let out_a = sa + (da * inv + 127) / 255;
    if out_a == 0 {
        return 0;
    }
    let sr = (src >> 16) & 0xFF;
    let sg = (src >> 8) & 0xFF;
    let sb = src & 0xFF;
    let dr = (dst >> 16) & 0xFF;
    let dg = (dst >> 8) & 0xFF;
    let db = dst & 0xFF;

    let r = (sr * sa + dr * da * inv / 255) / out_a;
    let g = (sg * sa + dg * da * inv / 255) / out_a;
    let b = (sb * sa + db * da * inv / 255) / out_a;
    (out_a << 24) | (r.min(255) << 16) | (g.min(255) << 8) | b.min(255)
}

/// 4x4 supersampled rounded-rectangle coverage matching `rgy-launcher-x11/src/raster.rs`.
fn round_rect_coverage(px: i32, py: i32, x0: i32, y0: i32, w: i32, h: i32, r: i32) -> u32 {
    if px < x0 || py < y0 || px >= x0 + w || py >= y0 + h {
        return 0;
    }
    let rx0 = x0 + r;
    let rx1 = x0 + w - r;
    let ry0 = y0 + r;
    let ry1 = y0 + h - r;
    if (px >= rx0 && px < rx1) || (py >= ry0 && py < ry1) {
        return 255;
    }
    let cx = if px < rx0 { rx0 * 8 } else { rx1 * 8 };
    let cy = if py < ry0 { ry0 * 8 } else { ry1 * 8 };
    let r2 = (r as i64 * 8) * (r as i64 * 8);
    let mut hits = 0u32;
    for sy in 0..4 {
        let y = (py * 8 + sy * 2 + 1) as i64;
        let dy = y - cy as i64;
        for sx in 0..4 {
            let x = (px * 8 + sx * 2 + 1) as i64;
            let dx = x - cx as i64;
            if dx * dx + dy * dy <= r2 {
                hits += 1;
            }
        }
    }
    hits * 255 / 16
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::theme;

    #[test]
    fn draws_round_rect_semaphore_and_cable_in_no_std() {
        let pal = &theme::PALETTE_OBSIDIAN;
        let mut s = Surface::new(240, 140, 100);
        s.fill_round_rect(8, 8, 224, 124, 10, theme::CHASSIS_BG);
        s.draw_semaphore(20, 20, SemaphoreState::Ok, pal, 5);
        s.draw_jack(60, 40, SemaphoreState::Ok, false, pal);
        s.draw_jack(180, 90, SemaphoreState::Ok, true, pal);
        s.draw_patch_cable(
            60,
            40,
            180,
            90,
            theme::SEM_GREEN,
            false,
            true,
            true,
            false,
            10,
        );
        s.draw_sparkline(
            20,
            80,
            100,
            30,
            &[12, 24, 18, 35, 16],
            pal.signal_cyan,
            0x33_38_C8_FF,
            pal.oled_bg,
            pal.well_border,
        );

        assert_eq!(s.pixels[0] >> 24, 0);
        assert_ne!(s.pixels[70 * 240 + 120], 0);

        let mut premul = vec![0u32; 240 * 140];
        s.to_premultiplied_bgra(&mut premul);
        assert_eq!(premul[0], 0);

        let bmp = s.encode_bmp_24(0x00101216);
        assert_eq!(&bmp[0..2], b"BM");
        assert!(bmp.len() > 54);
    }
}

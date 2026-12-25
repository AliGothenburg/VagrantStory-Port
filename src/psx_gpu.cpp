#include <cmath>
#include <cstdio>
#include <cstdlib>
#include "vsport/psx_gpu.hpp"

// Lambdas in the drawing loops that compilers must not leave as calls (MSVC did)
#if defined(_MSC_VER)
#define VSPORT_LAMBDA_INLINE [[msvc::forceinline]]
#else
#define VSPORT_LAMBDA_INLINE __attribute__((always_inline))
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>
#include <utility>
namespace vsport {

namespace {

// A vertex counts as 3D when the GTE produced its screen position within this many frames
// (geometry is drawn a frame or two after it was computed). Short, so that a HUD vertex rarely
// lands by chance on a pixel some 3D vertex used.
constexpr u32 FLAT_GTE_AGE = 2;

// Diagnostics (VSPORT_SHOW_FLAT=1): 2D primitives are drawn magenta in the upscaled picture
const bool g_show_flat = [] { const char* e = std::getenv("VSPORT_SHOW_FLAT"); return e && *e == '1'; }();

constexpr s32 sign_extend_11(u32 v) noexcept {
    v &= 0x7FFu;
    return (v & 0x400u) ? static_cast<s32>(v | ~0x7FFu) : static_cast<s32>(v);
}

u16 blend_psx_abr(u16 bg555, u8 fr, u8 fg, u8 fb, u32 abr) noexcept {
    const s32 br = static_cast<s32>((bg555 & 0x1Fu) << 3);
    const s32 bg = static_cast<s32>(((bg555 >> 5) & 0x1Fu) << 3);
    const s32 bb = static_cast<s32>(((bg555 >> 10) & 0x1Fu) << 3);
    s32 r = fr, g = fg, b = fb;
    switch (abr & 3u) {
        case 0: r = (br + fr) >> 1; g = (bg + fg) >> 1; b = (bb + fb) >> 1; break;
        case 1: r = std::min<s32>(255, br + fr); g = std::min<s32>(255, bg + fg); b = std::min<s32>(255, bb + fb); break;
        case 2: r = std::max<s32>(0, br - fr);   g = std::max<s32>(0, bg - fg);   b = std::max<s32>(0, bb - fb);   break;
        case 3: r = std::min<s32>(255, br + (fr >> 2)); g = std::min<s32>(255, bg + (fg >> 2)); b = std::min<s32>(255, bb + (fb >> 2)); break;
    }
    return static_cast<u16>(((r >> 3) & 0x1F) | (((g >> 3) & 0x1F) << 5) | (((b >> 3) & 0x1F) << 10));
}


u32 gp0_command_length(u8 op) noexcept {
    if (op >= 0x20 && op <= 0x3F) {
        // Polygons
        const bool quad     = (op & 0x08u) != 0;
        const bool shaded   = (op & 0x10u) != 0;
        const bool textured = (op & 0x04u) != 0;
        const u32 verts     = quad ? 4u : 3u;
        u32 words = 1u + verts; // cmd+col0 + N vertex XY words
        if (shaded)   words += (verts - 1u);
        if (textured) words += verts;
        return words;
    }
    if (op >= 0x40 && op <= 0x5F) {
        // Lines
        const bool shaded = (op & 0x10u) != 0;
        return shaded ? 4u : 3u;
    }
    if (op >= 0x60 && op <= 0x7F) {
        // Rectangles / Sprites
        const bool textured = (op & 0x04u) != 0;
        const u8 size_code  = (op >> 3) & 0x03u;
        u32 words = 2u; // cmd+col, XY
        if (textured) ++words; // UV+CLUT
        if (size_code == 0) ++words; // Variable WH
        return words;
    }
    switch (op) {
        case 0x02: return 3; // Fill VRAM rectangle
        case 0x80: return 4; // VRAM -> VRAM copy
        case 0xA0: return 3; // CPU -> VRAM transfer header
        case 0xC0: return 3; // VRAM -> CPU transfer header
        default:   return 1; // NOP, Env commands (E1..E6), Clear cache (01), IRQ (1F)
    }
}

} // namespace

PsxGpu::PsxGpu() : vram_(VRAM_WIDTH * VRAM_HEIGHT, 0) {
    reset();
}

void PsxGpu::reset() {
    std::fill(vram_.begin(), vram_.end(), static_cast<u16>(0));
    if (hr_) hr_->clear();
    hr_batch_.clear();
    hr_batch_offs_.clear();
    interp_clear();
    fifo_.clear();
    expected_words_   = 0;
    mode_             = Gp0Mode::Command;
    in_polyline_      = false;
    poly_valid_       = false;
    stat_set(0x1C802000u); // Ready to receive cmd, VRAM->CPU ready, DMA block ready
    texpage_          = 0;
    texwin_           = 0;
    mask_set_         = false;
    mask_check_       = false;
    clip_x1_          = 0;
    clip_y1_          = 0;
    clip_x2_          = 1023;
    clip_y2_          = 511;
    draw_off_x_       = 0;
    draw_off_y_       = 0;
    disp_vram_x_      = 0;
    disp_vram_y_      = 0;
    disp_width_       = 320;
    disp_height_      = 240;
    primitives_drawn_ = 0;
}

u32 PsxGpu::read_gpustat() const noexcept {
    // Toggle bit 31 interlaced even/odd line so VSync / GPU poll loops never hang!
    stat_toggle_ ^= 0x80000000u; // Per machine, so a second one (cover capture) does not disturb it
    return (stat() & 0x7FFFFFFFu) | 0x1C000000u | stat_toggle_;
}

u32 PsxGpu::read_gpuread() {
    if (mode_ != Gp0Mode::VramToCpuRead) {
        return gpuread_latch_;
    }

    auto next_halfword = [&]() -> u16 {
        const u16 px = read_vram_pixel(xfer_x_ + xfer_cx_, xfer_y_ + xfer_cy_);
        if (++xfer_cx_ >= xfer_w_) {
            xfer_cx_ = 0;
            if (++xfer_cy_ >= xfer_h_) {
                mode_ = Gp0Mode::Command;
            }
        }
        return px;
    };

    const u16 lo = next_halfword();
    const u16 hi = (mode_ == Gp0Mode::VramToCpuRead) ? next_halfword() : 0u;
    gpuread_latch_ = static_cast<u32>(lo) | (static_cast<u32>(hi) << 16);
    return gpuread_latch_;
}

void PsxGpu::write_gp1(u32 word) {
    const u8 cmd = static_cast<u8>((word >> 24) & 0x3Fu);
    const u32 param = word & 0x00FFFFFFu;

    switch (cmd) {
        case 0x00: // Reset GPU
            reset();
            break;
        case 0x01: // Reset Command Buffer
            fifo_.clear();
            expected_words_ = 0;
            mode_           = Gp0Mode::Command;
            in_polyline_    = false;
            poly_valid_     = false;
            break;
        case 0x02: // Ack GPU IRQ
            stat_set(stat() & ~(1u << 24));
            break;
        case 0x03: // Display Enable (0 = on, 1 = off)
            if (param & 1u) stat_set(stat() | (1u << 23));
            else            stat_set(stat() & ~(1u << 23));
            break;
        case 0x04: // DMA Direction
            stat_set((stat() & ~(3u << 29)) | ((param & 3u) << 29));
            break;
        case 0x05: { // Start of Display Area in VRAM
            const u32 nx = param & 0x3FEu, ny = (param >> 10) & 0x1FFu;
            const bool changed = nx != disp_vram_x_ || ny != disp_vram_y_;
            disp_vram_x_ = nx;
            disp_vram_y_ = ny;
            if (changed) {
                ++display_swaps_;
                interp_on_swap();
            }
            break;
        }
        case 0x07: { // Vertical Display Range on Screen (Y1..Y2)
            const u32 y1 = param & 0x3FFu;
            const u32 y2 = (param >> 10) & 0x3FFu;
            if (y2 > y1) {
                const u32 lines   = std::clamp<u32>(y2 - y1, 16u, 288u);
                const bool is_480 = ((stat() & (1u << 19)) != 0) && ((stat() & (1u << 22)) != 0);
                disp_height_      = is_480 ? (lines * 2u) : lines;
            }
            break;
        }
        case 0x08: { // Display Mode
            constexpr std::array<u32, 4> HRES = {256, 320, 512, 640};
            const bool old_is_480 = ((stat() & (1u << 19)) != 0) && ((stat() & (1u << 22)) != 0);
            const bool new_is_480 = ((param & 0x04u) != 0) && ((param & 0x20u) != 0);
            disp_width_ = (param & 0x40u) ? 368u : HRES[param & 3u];
            if (new_is_480 && !old_is_480) {
                disp_height_ *= 2u;
            } else if (!new_is_480 && old_is_480) {
                disp_height_ = std::max<u32>(16u, disp_height_ / 2u);
            }
            stat_set(stat() & ~(0x7Fu << 16));
            stat_set(stat() | ((param & 0x3Fu) << 17) | (((param >> 6) & 1u) << 16));
            break;
        }
        case 0x10: { // Read internal GPU info into GPUREAD
            switch (param & 7u) {
                case 2: gpuread_latch_ = texwin_; break;
                case 3: gpuread_latch_ = static_cast<u32>((clip_x1_ & 0x3FF) | ((clip_y1_ & 0x3FF) << 10)); break;
                case 4: gpuread_latch_ = static_cast<u32>((clip_x2_ & 0x3FF) | ((clip_y2_ & 0x3FF) << 10)); break;
                case 5: gpuread_latch_ = static_cast<u32>((draw_off_x_ & 0x7FF) | ((draw_off_y_ & 0x7FF) << 11)); break;
                case 7: gpuread_latch_ = 2; break; // GPU version 2
                default: break;
            }
            break;
        }
        default:
            break;
    }
}

void PsxGpu::write_gp0(u32 word) {
    if (mode_ == Gp0Mode::CpuToVramCopy) {
#ifdef VSPORT_PROFILE
        const auto t0 = std::chrono::steady_clock::now();
        struct Done {
            PsxGpu& g; std::chrono::steady_clock::time_point t;
            ~Done() { g.prof_.ns[5] += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t).count()); }
        } done{*this, t0};
#endif
        for (int half = 0; half < 2 && mode_ == Gp0Mode::CpuToVramCopy; ++half) {
            const u16 px = static_cast<u16>((word >> (half * 16)) & 0xFFFFu);
            plot_vram_pixel(xfer_x_ + xfer_cx_, xfer_y_ + xfer_cy_, px);
            if (++xfer_cx_ >= xfer_w_) {
                xfer_cx_ = 0;
                if (++xfer_cy_ >= xfer_h_) {
                    mode_ = Gp0Mode::Command;
                    hr_sync_rect(xfer_x_, xfer_y_, xfer_w_, xfer_h_); // Uploaded image -> upscaled copy
                    track_upload(xfer_x_, xfer_y_, xfer_w_, xfer_h_);
                    if (interp_on_) interp_write(static_cast<s32>(xfer_x_), static_cast<s32>(xfer_y_), static_cast<s32>(xfer_x_ + xfer_w_ - 1), static_cast<s32>(xfer_y_ + xfer_h_ - 1));
                }
            }
        }
        return;
    }

    if (in_polyline_) {
        // Each further point: its colour first when shaded, then its position. The end marker
        // comes where the next point would start.
        const bool point_start = !poly_shaded_ || !poly_color_waiting_;
        if (point_start && (word & 0xF000F000u) == 0x50005000u) {
            in_polyline_ = false;
            poly_valid_  = false;
            fifo_.clear();
            return;
        }
        if (poly_shaded_ && !poly_color_waiting_) {
            poly_color_         = word;
            poly_color_waiting_ = true;
            return;
        }
        poly_color_waiting_ = false;
        const Vertex v = line_vertex(poly_color_, word);
        if (poly_valid_) draw_line(poly_last_, v, poly_shaded_, poly_semi_);
        poly_last_  = v;
        poly_valid_ = true;
        return;
    }

    if (fifo_.empty()) {
        const u8 op = static_cast<u8>((word >> 24) & 0xFFu);
        expected_words_ = gp0_command_length(op);
    }

    fifo_.push_back(word);
    if (fifo_.size() >= expected_words_) {
        dispatch_gp0_packet();
        fifo_.clear();
        expected_words_ = 0;
    }
}

u16 PsxGpu::sample_texture(u8 u, u8 v, u16 clut_word, u16 texpage_word) const noexcept {
    // GP0(E2h) texture window: Texcoord = (Texcoord AND NOT(Mask*8)) OR ((Offset AND Mask)*8)
    const u32 mask_x = (texwin_ & 0x1Fu) * 8u;
    const u32 mask_y = ((texwin_ >> 5) & 0x1Fu) * 8u;
    const u32 off_x  = ((texwin_ >> 10) & 0x1Fu) * 8u;
    const u32 off_y  = ((texwin_ >> 15) & 0x1Fu) * 8u;
    u = static_cast<u8>((u & ~mask_x) | (off_x & mask_x));
    v = static_cast<u8>((v & ~mask_y) | (off_y & mask_y));

    const u32 tp_x  = (texpage_word & 0x0Fu) * 64u;
    const u32 tp_y  = ((texpage_word >> 4) & 0x01u) * 256u;
    const u32 depth = (texpage_word >> 7) & 0x03u;

    const u32 clut_x = (clut_word & 0x3Fu) * 16u;
    const u32 clut_y = (clut_word >> 6) & 0x1FFu;

    if (depth == 0) {
        // 4bpp indexed
        const u16 texel_word = read_vram_pixel(tp_x + (u / 4u), tp_y + v);
        const u8 idx = static_cast<u8>((texel_word >> ((u & 3u) * 4u)) & 0x0Fu);
        return read_vram_pixel(clut_x + idx, clut_y);
    }
    if (depth == 1) {
        // 8bpp indexed
        const u16 texel_word = read_vram_pixel(tp_x + (u / 2u), tp_y + v);
        const u8 idx = static_cast<u8>((texel_word >> ((u & 1u) * 8u)) & 0xFFu);
        return read_vram_pixel(clut_x + idx, clut_y);
    }
    // 15bpp direct RGB555
    return read_vram_pixel(tp_x + u, tp_y + v);
}

// Internal resolution upscaling: the native 1024x512 VRAM stays authoritative (CPU reads, DMA,
// texture sampling). A display-only N x copy is drawn by an HrBackend (hr_backend.hpp) from the
// queue of primitives built here.


PsxGpu::~PsxGpu() = default;

namespace {
struct TexRects { s32 tx1, ty1, tx2, ty2, cx1, cy1, cx2, cy2; bool has_clut; };
// VRAM areas a textured primitive reads: its texture page and (paletted modes) its CLUT row
TexRects tex_rects(u16 texpage, u16 clut) noexcept {
    const u32 depth = (texpage >> 7) & 3u;
    TexRects r{};
    r.tx1 = static_cast<s32>((texpage & 0x0Fu) * 64u);
    r.ty1 = static_cast<s32>(((texpage >> 4) & 1u) * 256u);
    r.tx2 = r.tx1 + (depth == 0 ? 64 : depth == 1 ? 128 : 256) - 1;
    r.ty2 = r.ty1 + 255;
    r.has_clut = depth < 2u;
    r.cx1 = static_cast<s32>((clut & 0x3Fu) * 16u);
    r.cy1 = r.cy2 = static_cast<s32>((clut >> 6) & 0x1FFu);
    r.cx2 = r.cx1 + (depth == 0 ? 15 : 255);
    return r;
}
bool rects_overlap(s32 ax1, s32 ay1, s32 ax2, s32 ay2, s32 bx1, s32 by1, s32 bx2, s32 by2) noexcept {
    return ax1 <= bx2 && ax2 >= bx1 && ay1 <= by2 && ay2 >= by1;
}
} // namespace

namespace {
// VRAM split into 64x16 cells: row = y / 16 (32 rows), bit = x / 64 (16 columns)
u16 cell_cols(s32 x1, s32 x2) noexcept {
    x1 = std::clamp(x1, 0, 1023);
    x2 = std::clamp(x2, 0, 1023);
    const u32 c1 = static_cast<u32>(x1) / 64u, c2 = static_cast<u32>(x2) / 64u;
    return static_cast<u16>(((2u << c2) - 1u) & ~((1u << c1) - 1u));
}
} // namespace

void PsxGpu::hr_mark_tex_cells(s32 x1, s32 y1, s32 x2, s32 y2) {
    const u16 cols = cell_cols(x1, x2);
    const s32 r1 = std::clamp(y1, 0, 511) / 16, r2 = std::clamp(y2, 0, 511) / 16;
    for (s32 r = r1; r <= r2; ++r) tex_cells_[static_cast<std::size_t>(r)] |= cols;
    batch_has_tex_ = true;
}

void PsxGpu::hr_guard_write(s32 x1, s32 y1, s32 x2, s32 y2) {
    // Queued primitives sample textures from the native VRAM only when the queue is drawn, so
    // any native write into an area they read must wait until they have been drawn.
    if (hr_batch_.empty() || !batch_has_tex_) return;
    const u16 cols = cell_cols(x1, x2);
    const s32 r1 = std::clamp(y1, 0, 511) / 16, r2 = std::clamp(y2, 0, 511) / 16;
    for (s32 r = r1; r <= r2; ++r) {
        if ((tex_cells_[static_cast<std::size_t>(r)] & cols) != 0) {
            flush_hr();
            return;
        }
    }
}

void PsxGpu::hr_queue(const HrPrim& prim, s32 bx1, s32 by1, s32 bx2, s32 by2) {
    HrPrim p = prim;
    p.texwin = texwin_;
    p.cx1 = clip_x1_; p.cy1 = clip_y1_; p.cx2 = clip_x2_; p.cy2 = clip_y2_;
    // Native draw area of this primitive (it is drawn natively right after being queued)
    bx1 = std::max(bx1, p.cx1); by1 = std::max(by1, p.cy1);
    bx2 = std::min(bx2, p.cx2); by2 = std::min(by2, p.cy2);
    if (bx1 <= bx2 && by1 <= by2) hr_guard_write(bx1, by1, bx2, by2);
    // (Render to texture needs no flush: the native VRAM already holds what earlier primitives drew.)

    if (hr_batch_.empty()) {
        batch_x1_ = p.cx1; batch_y1_ = p.cy1; batch_x2_ = p.cx2; batch_y2_ = p.cy2;
        batch_has_tex_ = false;
        tex_cells_.fill(0);
        rim_pending_.clear();
    } else {
        batch_x1_ = std::min(batch_x1_, p.cx1); batch_y1_ = std::min(batch_y1_, p.cy1);
        batch_x2_ = std::max(batch_x2_, p.cx2); batch_y2_ = std::max(batch_y2_, p.cy2);
    }
    // Thin rim light: the bright copy is queued first; when the normal polygon with the same
    // texture coordinates follows, move the copy so that its shift (normally ~1 native pixel,
    // i.e. N upscaled pixels) becomes the same number of upscaled pixels.
    if (!p.is_rect && p.textured) {
        const u64 key = (static_cast<u64>(p.texpage) << 48) ^ (static_cast<u64>(p.clut) << 32) ^
                        (static_cast<u64>(p.v[0].u) | (static_cast<u64>(p.v[0].v) << 8) |
                         (static_cast<u64>(p.v[1].u) << 16) | (static_cast<u64>(p.v[1].v) << 24)) ^
                        (static_cast<u64>(p.v[2].u) << 40) ^ (static_cast<u64>(p.v[2].v) << 56);
        if (p.rim) {
            // Until its normal polygon arrives (it may come after a queue flush), use the shift of
            // the most recent matched pair: the light direction is the same for the whole model
            const s32 s = static_cast<s32>(hr_scale_);
            for (int i = 0; i < 3; ++i) {
                p.ox[i] = -static_cast<s32>(std::lround(rim_dx_ * static_cast<float>(s - 1)));
                p.oy[i] = -static_cast<s32>(std::lround(rim_dy_ * static_cast<float>(s - 1)));
            }
            rim_pending_[key] = hr_batch_.size();
        } else if (!rim_pending_.empty()) {
            const auto it = rim_pending_.find(key);
            if (it != rim_pending_.end()) {
                HrPrim& r = hr_batch_[it->second];
                // The shift is not exactly the same at every vertex (rounding), so it is applied per vertex
                bool same = r.texpage == p.texpage && r.clut == p.clut;
                for (int i = 0; i < 3 && same; ++i) {
                    same = r.v[i].u == p.v[i].u && r.v[i].v == p.v[i].v &&
                           std::abs(r.v[i].x - p.v[i].x) <= 4 && std::abs(r.v[i].y - p.v[i].y) <= 4;
                }
                if (same) {
                    const s32 s = static_cast<s32>(hr_scale_);
                    float sx = 0.0f, sy = 0.0f;
                    for (int i = 0; i < 3; ++i) {
                        r.ox[i] = -(r.v[i].x - p.v[i].x) * (s - 1);
                        r.oy[i] = -(r.v[i].y - p.v[i].y) * (s - 1);
                        // Exact model position: the copy follows it (plus the game's shift)
                        if (p.v[i].exact) {
                            r.v[i].exact = true;
                            r.v[i].fx = p.v[i].fx + static_cast<float>(r.v[i].x - p.v[i].x);
                            r.v[i].fy = p.v[i].fy + static_cast<float>(r.v[i].y - p.v[i].y);
                            r.v[i].fz = p.v[i].fz;
                        }
                        sx += static_cast<float>(r.v[i].x - p.v[i].x);
                        sy += static_cast<float>(r.v[i].y - p.v[i].y);
                    }
                    rim_dx_ = sx / 3.0f;
                    rim_dy_ = sy / 3.0f;
                }
                rim_pending_.erase(it);
            }
        }
    }
    p.mset   = mask_set_;
    p.mcheck = mask_check_;
    if (p.textured) {
        const TexRects t = tex_rects(p.texpage, p.clut);
        const bool own_tex = bx1 <= bx2 && by1 <= by2 &&
            (rects_overlap(bx1, by1, bx2, by2, t.tx1, t.ty1, t.tx2, t.ty2) ||
             (t.has_clut && rects_overlap(bx1, by1, bx2, by2, t.cx1, t.cy1, t.cx2, t.cy2)));
        // A 15bpp sprite reading its own draw area (Vagrant Story's cutscene trail effect) sees
        // its own fresh pixels as it goes; the upscaled copy reproduces that from the upscaled picture.
        p.self_tex = own_tex && p.is_rect && ((p.texpage >> 7) & 3u) == 2u && p.texwin == 0;
        if (p.self_tex && !hr_batch_.empty()) {
            // It must be drawn row by row on one thread: draw everything queued before it in
            // parallel first, so that only this sprite is drawn serially
            flush_hr();
            batch_x1_ = p.cx1; batch_y1_ = p.cy1; batch_x2_ = p.cx2; batch_y2_ = p.cy2;
            batch_has_tex_ = false;
            tex_cells_.fill(0);
            rim_pending_.clear();
        }
        hr_batch_.push_back(p);
        hr_batch_offs_.push_back({draw_off_x_, draw_off_y_});
        hr_mark_tex_cells(t.tx1, t.ty1, t.tx2, t.ty2);
        if (t.has_clut) hr_mark_tex_cells(t.cx1, t.cy1, t.cx2, t.cy2);
        if (texrep_ && !p.self_tex && p.texwin == 0 && texrep_->active()) hr_match_replacement(hr_batch_.back());
        // A primitive that draws over its own texture must be drawn before its native draw
        if (own_tex) {
            flush_hr();
            return;
        }
    } else {
        hr_batch_.push_back(p);
        hr_batch_offs_.push_back({draw_off_x_, draw_off_y_});
    }
    if (hr_batch_.size() >= 16384u) flush_hr();
}

void PsxGpu::rebuild_upload_cells() {
    upload_cells_.fill(0);
    for (const TexUpload& u : uploads_) {
        const u16 cols = cell_cols(u.x, u.x + u.w - 1);
        for (s32 r = u.y / 16; r <= (u.y + u.h - 1) / 16; ++r) upload_cells_[static_cast<std::size_t>(r)] |= cols;
    }
}

void PsxGpu::invalidate_uploads(s32 x1, s32 y1, s32 x2, s32 y2) {
    if (uploads_.empty()) return;
    // Quick test on the cells first: drawing mostly happens far from the textures
    const u16 cols = cell_cols(x1, x2);
    bool hit = false;
    for (s32 r = std::clamp(y1, 0, 511) / 16; r <= std::clamp(y2, 0, 511) / 16 && !hit; ++r) {
        hit = (upload_cells_[static_cast<std::size_t>(r)] & cols) != 0;
    }
    if (!hit) return;
    // An upload written over completely is gone; partly written over, the rest is still usable
    const std::size_t before = uploads_.size();
    std::erase_if(uploads_, [&](TexUpload& u) {
        const s32 ux2 = u.x + u.w - 1, uy2 = u.y + u.h - 1;
        if (!rects_overlap(x1, y1, x2, y2, u.x, u.y, ux2, uy2)) return false;
        if (x1 <= u.x && y1 <= u.y && x2 >= ux2 && y2 >= uy2) return true;
        const u16 d[4] = {static_cast<u16>(std::max<s32>(x1, u.x)), static_cast<u16>(std::max<s32>(y1, u.y)),
                          static_cast<u16>(std::min(x2, ux2)), static_cast<u16>(std::min(y2, uy2))};
        for (u32 i = 0; i < u.ndamage; ++i) {
            if (d[0] >= u.dmg[i][0] && d[1] >= u.dmg[i][1] && d[2] <= u.dmg[i][2] && d[3] <= u.dmg[i][3]) return false; // Known
        }
        if (u.ndamage < TexUpload::MAX_DAMAGE) {
            std::copy(d, d + 4, u.dmg[u.ndamage++]);
        } else {
            u16* m = u.dmg[TexUpload::MAX_DAMAGE - 1];
            m[0] = std::min(m[0], d[0]); m[1] = std::min(m[1], d[1]); m[2] = std::max(m[2], d[2]); m[3] = std::max(m[3], d[3]);
        }
        return false;
    });
    if (uploads_.size() != before) rebuild_upload_cells();
}

void PsxGpu::track_upload(u32 x, u32 y, u32 w, u32 h) {
#ifdef VSPORT_PROFILE
    const auto t0 = std::chrono::steady_clock::now();
    struct Done {
        PsxGpu& g; std::chrono::steady_clock::time_point t;
        ~Done() { g.prof_.ns[6] += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t).count()); ++g.prof_.count[6]; }
    } done{*this, t0};
#endif
    // Writes wrapping around the VRAM edge are never treated as textures
    const s32 x2 = static_cast<s32>(std::min(x + w, VRAM_WIDTH)) - 1, y2 = static_cast<s32>(std::min(y + h, VRAM_HEIGHT)) - 1;
    invalidate_uploads(static_cast<s32>(x), static_cast<s32>(y), x2, y2);
    if (x + w > VRAM_WIDTH || y + h > VRAM_HEIGHT) return;
    if (uploads_.size() >= 4096u) uploads_.erase(uploads_.begin());
    TexUpload u;
    u.x = static_cast<u16>(x); u.y = static_cast<u16>(y); u.w = static_cast<u16>(w); u.h = static_cast<u16>(h);
    u.hash = hash_vram_rect(vram_.data(), x, y, w, h);
    uploads_.push_back(u);
    rebuild_upload_cells();
}

void PsxGpu::hr_match_replacement(HrPrim& p) {
    ++repl_considered_;
    s32 umin, umax, vmin, vmax;
    if (p.is_rect) {
        umin = p.bu; umax = p.bu + p.rw - 1;
        vmin = p.bv; vmax = p.bv + p.rh - 1;
        if (umax > 255 || vmax > 255 || p.rw <= 0 || p.rh <= 0) return; // Wraps inside the page
    } else {
        umin = std::min({p.v[0].u, p.v[1].u, p.v[2].u}); umax = std::max({p.v[0].u, p.v[1].u, p.v[2].u});
        vmin = std::min({p.v[0].v, p.v[1].v, p.v[2].v}); vmax = std::max({p.v[0].v, p.v[1].v, p.v[2].v});
    }
    const u32 depth = std::min(2u, (p.texpage >> 7) & 3u);
    const s32 per_word = depth == 0 ? 4 : depth == 1 ? 2 : 1;
    const s32 tpx = static_cast<s32>((p.texpage & 0x0Fu) * 64u), tpy = static_cast<s32>(((p.texpage >> 4) & 1u) * 256u);
    const s32 x1 = tpx + umin / per_word, x2 = tpx + umax / per_word, y1 = tpy + vmin, y2 = tpy + vmax;
    if (x2 > 1023 || y2 > 511) return;
    const TexUpload* up = nullptr;
    for (auto it = uploads_.rbegin(); it != uploads_.rend(); ++it) {
        if (x1 >= it->x && x2 < it->x + it->w && y1 >= it->y && y2 < it->y + it->h) {
            bool damaged = false;
            for (u32 i = 0; i < it->ndamage && !damaged; ++i) {
                damaged = rects_overlap(x1, y1, x2, y2, it->dmg[i][0], it->dmg[i][1], it->dmg[i][2], it->dmg[i][3]);
            }
            if (!damaged) up = &*it;
            break; // The newest upload covering these texels decides
        }
    }
    if (!up) return;
    ++repl_in_upload_;
    u64 pal = 0;
    if (depth < 2u) {
        const u32 cx = (p.clut & 0x3Fu) * 16u, cy = (p.clut >> 6) & 0x1FFu, n = depth == 0 ? 16u : 256u;
        if (cx + n > VRAM_WIDTH) return;
        pal = hash_vram_rect(vram_.data(), cx, cy, n, 1);
    }
    const TexImage* img = texrep_->lookup(*up, depth, pal, vram_.data(), p.clut);
    if (!img) return;
    p.repl   = img;
    p.rep_u0 = static_cast<float>((up->x - tpx) * per_word);
    p.rep_v0 = static_cast<float>(up->y - tpy);
    p.rep_su = static_cast<float>(up->w * per_word);
    p.rep_sv = static_cast<float>(up->h);
}

void PsxGpu::flush_hr() {
    if (hr_batch_.empty()) return;
    if (hr_scale_ > 1u && hr_) {
        HrOptions o;
        o.texture_filter = tex_filter_;
        o.sharp_filter   = tex_filter_sharp_;
        o.depth_buffer   = depth_buffer_;
        o.perspective    = persp_tex_;
        o.soft_rim       = rim_mode_ == RimLight::Soft;
        hr_->set_options(o);
        if (black_sides_pending_) {
            // The picture was rebuilt from the native one (state loaded), where the 2D layer has
            // its 4:3 width: beside the narrowed layer it would stay on screens the game does not
            // redraw there (load screen). Done here, at the first drawing, because a state loaded
            // at start-up comes before the host sets the widening up.
            black_sides_pending_ = false;
            if (hud_squash_on()) {
                black_beside_2d_layer(static_cast<s32>(disp_vram_x_), static_cast<s32>(disp_vram_y_),
                                      static_cast<s32>(disp_vram_x_ + disp_width_) - 1,
                                      static_cast<s32>(disp_vram_y_ + disp_height_) - 1);
                black_beside_2d_layer(clip_x1_, clip_y1_, clip_x2_, clip_y2_);
            }
        }
        if (hide_2d_ && pgxp_ && pgxp_->enabled()) {
            // Screenshot mode: 2D pieces (HUD, text, menus) are not drawn into the upscaled picture
            std::size_t keep = 0;
            for (std::size_t i = 0; i < hr_batch_.size(); ++i) {
                const HrPrim& p = hr_batch_[i];
                if (p.flat && !p.rim && !p.self_tex) continue;
                hr_batch_[keep] = hr_batch_[i];
                hr_batch_offs_[keep] = hr_batch_offs_[i];
                ++keep;
            }
            hr_batch_.resize(keep);
            hr_batch_offs_.resize(keep);
            if (hr_batch_.empty()) return;
        }
        if (hud_squash_on()) squash_flat_prims();
        hr_->draw(hr_batch_, batch_y1_, batch_y2_, vram_.data());
        if (interp_on_) {
            // Frame interpolation: keep the frame's primitives (as drawn, incl. rim-light shifts)
            if (rec_cur_.ops.empty() || rec_cur_.ops.back().fill) {
                rec_cur_.ops.emplace_back();
                rec_cur_.offs.emplace_back();
            }
            HrOp& op = rec_cur_.ops.back();
            op.prims.insert(op.prims.end(), hr_batch_.begin(), hr_batch_.end());
            rec_cur_.offs.back().insert(rec_cur_.offs.back().end(), hr_batch_offs_.begin(), hr_batch_offs_.end());
            for (const HrPrim& p : hr_batch_) rec_cur_.safe = rec_cur_.safe && !p.self_tex;
        }
    }
    hr_batch_.clear();
    hr_batch_offs_.clear();
}

namespace {
// Native bounding box of a primitive
void prim_box(const HrPrim& p, float& x1, float& y1, float& x2, float& y2) noexcept {
    if (p.is_rect) {
        x1 = static_cast<float>(p.rx); y1 = static_cast<float>(p.ry);
        x2 = static_cast<float>(p.rx + p.rw); y2 = static_cast<float>(p.ry + p.rh);
        return;
    }
    x1 = y1 = 1e9f; x2 = y2 = -1e9f;
    for (const GpuVertex& v : p.v) {
        x1 = std::min(x1, static_cast<float>(v.x)); x2 = std::max(x2, static_cast<float>(v.x));
        y1 = std::min(y1, static_cast<float>(v.y)); y2 = std::max(y2, static_cast<float>(v.y));
    }
}
} // namespace

namespace {
// A line in the upscaled picture: a band one native pixel thick from s to e (s left of or above
// e), inclusive of the last pixel, as two triangles. Sets the triangle p.line names.
void set_line_band(HrPrim& p, const GpuVertex& s, const GpuVertex& e) noexcept {
    const auto moved = [](GpuVertex v, s32 dx, s32 dy) {
        v.x += dx;
        v.y += dy;
        v.fx += static_cast<float>(dx);
        v.fy += static_cast<float>(dy);
        return v;
    };
    const bool x_major = (p.line & HrPrim::LINE_X_MAJOR) != 0;
    const GpuVertex c1 = x_major ? moved(e, 1, 0) : moved(s, 1, 0);
    const GpuVertex c2 = x_major ? moved(s, 0, 1) : moved(e, 0, 1);
    if ((p.line & HrPrim::LINE_FIRST) != 0) { p.v[0] = s;  p.v[1] = c1; p.v[2] = c2; }
    else                                    { p.v[0] = c1; p.v[1] = c2; p.v[2] = moved(e, 1, 1); }
}
// The two ends again, from either triangle
void line_ends(const HrPrim& p, GpuVertex& s, GpuVertex& e) noexcept {
    const auto back = [](GpuVertex v, s32 dx, s32 dy) {
        v.x -= dx;
        v.y -= dy;
        v.fx -= static_cast<float>(dx);
        v.fy -= static_cast<float>(dy);
        return v;
    };
    const bool x_major = (p.line & HrPrim::LINE_X_MAJOR) != 0;
    if ((p.line & HrPrim::LINE_FIRST) != 0) {
        s = p.v[0];
        e = x_major ? back(p.v[1], 1, 0) : back(p.v[2], 0, 1);
    } else {
        e = back(p.v[2], 1, 1);
        s = x_major ? back(p.v[1], 0, 1) : back(p.v[0], 1, 0);
    }
}
} // namespace

void PsxGpu::squash_flat_prims() {
    // The 2D layer (HUD, menus, text, menu backgrounds) is narrowed by k around the centre of the
    // drawing area, as one piece: it keeps the original 4:3 layout in the middle of the wider
    // picture while the 3D view around it is widened. (Narrowing each group of pieces around its
    // own centre kept the HUD at the screen edges, but menus made of separate bars fell apart.)
    const float k = hud_squash_;
    const std::size_t n = hr_batch_.size();
    std::vector<HrPrim> out;
    std::vector<std::array<s32, 2>> out_offs;
    out.reserve(n + 16u);
    out_offs.reserve(n + 16u);
    for (std::size_t i = 0; i < n; ++i) {
        HrPrim p = hr_batch_[i];
        bool squash = p.flat && !p.rim && !p.self_tex;
        if (squash && p.line) {
            // Both halves of a line alike, from its ends: an end from the 3D view stays on what it
            // points at, the other goes with the 2D layer, and the band is laid along the new line
            // (its old direction could leave it without any area). Menu lines narrow at any length.
            GpuVertex s, e;
            line_ends(p, s, e);
            const s32 area_x1 = p.cx1, area_x2 = p.cx2;
            if (std::abs(e.x - s.x) <= area_x2 - area_x1 + 1) {
                const float ax = static_cast<float>(area_x1 + area_x2 + 1) * 0.5f;
                for (GpuVertex* v : {&s, &e}) {
                    if (v->gte) continue;
                    v->exact = true;
                    v->fx = ax + (static_cast<float>(v->x) - ax) * k;
                    v->fy = static_cast<float>(v->y);
                    v->fz = 0.0f;
                }
                if (!s.gte && !e.gte) { // What lay outside the screen stays hidden (as below)
                    p.cx1 = static_cast<s32>(std::ceil(ax + (static_cast<float>(area_x1) - ax) * k));
                    p.cx2 = static_cast<s32>(std::floor(ax + (static_cast<float>(area_x2 + 1) - ax) * k)) - 1;
                }
                const auto px = [](const GpuVertex& v) { return v.exact ? v.fx : static_cast<float>(v.x); };
                const auto py = [](const GpuVertex& v) { return v.exact ? v.fy : static_cast<float>(v.y); };
                const bool x_major = std::abs(px(e) - px(s)) >= std::abs(py(e) - py(s));
                p.line = static_cast<u8>((p.line & ~HrPrim::LINE_X_MAJOR) | (x_major ? HrPrim::LINE_X_MAJOR : 0));
                if (x_major ? px(s) > px(e) : py(s) > py(e)) std::swap(s, e);
                set_line_band(p, s, e);
                if (g_show_flat) {
                    p.shaded = false;
                    for (GpuVertex& v : p.v) { v.r = 255; v.g = 0; v.b = 255; }
                }
            }
            out.push_back(p);
            out_offs.push_back(hr_batch_offs_[i]);
            continue;
        }
        if (squash) {
            float x1, y1, x2, y2;
            prim_box(p, x1, y1, x2, y2);
            const float area_w = static_cast<float>(p.cx2 - p.cx1 + 1);
            // A one-colour layer as wide as the screen (fade, darkening behind a menu) must keep
            // covering all of it. Menu bars that run past the side of the screen, or slide in from
            // it, belong to the layer like the rest (left out, they were stretched apart from their
            // own bars); only pieces wider than the screen, or polygons leaving it at the top /
            // bottom, are no 2D layer pieces.
            if (!p.textured && x2 - x1 >= area_w * 0.8f) squash = false;
            // Sprites running past the top or bottom still belong to it (the map screen's background
            // is two sprites 240 high in a 224 high area, and the menu text baked into it was
            // stretched apart from the same text drawn over it)
            if (x2 - x1 > area_w || (!p.is_rect && (y1 < static_cast<float>(p.cy1) || y2 > static_cast<float>(p.cy2 + 1)))) squash = false;
        }
        if (!squash) {
            out.push_back(p);
            out_offs.push_back(hr_batch_offs_[i]);
            continue;
        }
        if (g_show_flat) {
            p.textured = false; p.shaded = false; p.repl = nullptr;
            p.cr = 255; p.cg = 0; p.cb = 255;
            for (GpuVertex& v : p.v) { v.r = 255; v.g = 0; v.b = 255; }
        }
        const float ax = static_cast<float>(p.cx1 + p.cx2 + 1) * 0.5f;
        const auto sx = [&](float x) { return ax + (x - ax) * k; };
        // The drawing area narrows with it: what lay outside the screen (the rest of a menu bar
        // still sliding in) must stay hidden instead of being pulled into view
        const s32 clip_x1 = static_cast<s32>(std::ceil(sx(static_cast<float>(p.cx1))));
        const s32 clip_x2 = static_cast<s32>(std::floor(sx(static_cast<float>(p.cx2 + 1)))) - 1;
        if (!p.is_rect) {
            p.cx1 = clip_x1;
            p.cx2 = clip_x2;
            for (GpuVertex& v : p.v) {
                v.exact = true;
                v.fx = sx(static_cast<float>(v.x));
                v.fy = static_cast<float>(v.y);
                v.fz = 0.0f;
            }
            out.push_back(p);
            out_offs.push_back(hr_batch_offs_[i]);
            continue;
        }
        // A sprite becomes two triangles with exact corners (texels 1:1 along the sprite as before)
        if (p.textured && (p.bu + p.rw > 256 || p.bv + p.rh > 256)) {
            out.push_back(p); // Texture wraps inside the sprite: keep it as it is
            out_offs.push_back(hr_batch_offs_[i]);
            continue;
        }
        // A background sprite as tall as the screen that reaches its side (menu and map screens)
        // leaves the strip beside the narrowed 4:3 layer undrawn: it would keep whatever an earlier
        // picture left there, so it is made black first
        if (p.textured && static_cast<float>(p.rh) >= static_cast<float>(p.cy2 - p.cy1 + 1) * 0.8f) {
            const auto side = [&](s32 from, s32 to) {
                if (to < from) return;
                HrPrim f = p;
                f.textured = false; f.semi = false; f.repl = nullptr; f.flat = false;
                f.cr = 0; f.cg = 0; f.cb = 0;
                f.rx = from; f.rw = to - from + 1;
                out.push_back(f);
                out_offs.push_back(hr_batch_offs_[i]);
            };
            if (p.rx <= p.cx1) side(std::max(p.cx1, p.rx), std::min(clip_x1 - 1, p.rx + p.rw - 1));
            if (p.rx + p.rw - 1 >= p.cx2) side(std::max(clip_x2 + 1, p.rx), std::min(p.cx2, p.rx + p.rw - 1));
        }
        HrPrim t = p;
        t.is_rect = false;
        t.shaded  = false;
        t.cx1 = clip_x1;
        t.cx2 = clip_x2;
        GpuVertex c[4];
        const s32 xs[4] = {p.rx, p.rx + p.rw, p.rx, p.rx + p.rw};
        const s32 ys[4] = {p.ry, p.ry, p.ry + p.rh, p.ry + p.rh};
        const u16 us[4] = {p.bu, static_cast<u16>(p.bu + p.rw), p.bu, static_cast<u16>(p.bu + p.rw)};
        const u16 vs[4] = {p.bv, p.bv, static_cast<u16>(p.bv + p.rh), static_cast<u16>(p.bv + p.rh)};
        for (int q = 0; q < 4; ++q) {
            c[q].x = xs[q]; c[q].y = ys[q];
            c[q].r = p.cr; c[q].g = p.cg; c[q].b = p.cb;
            c[q].u = us[q]; c[q].v = vs[q];
            c[q].exact = true;
            c[q].fx = sx(static_cast<float>(xs[q]));
            c[q].fy = static_cast<float>(ys[q]);
        }
        t.v[0] = c[0]; t.v[1] = c[1]; t.v[2] = c[2];
        out.push_back(t);
        out_offs.push_back(hr_batch_offs_[i]);
        t.v[0] = c[1]; t.v[1] = c[2]; t.v[2] = c[3];
        out.push_back(t);
        out_offs.push_back(hr_batch_offs_[i]);
    }
    hr_batch_.swap(out);
    hr_batch_offs_.swap(out_offs);
}
void PsxGpu::black_beside_2d_layer(s32 x1, s32 y1, s32 x2, s32 y2) {
    if (!hr_ || hr_scale_ <= 1u || x2 <= x1 || y2 < y1) return;
    const float k = hud_squash_;
    const float ax = static_cast<float>(x1 + x2 + 1) * 0.5f;
    const s32 in1 = static_cast<s32>(std::ceil(ax + (static_cast<float>(x1) - ax) * k));
    const s32 in2 = static_cast<s32>(std::floor(ax + (static_cast<float>(x2 + 1) - ax) * k)) - 1;
    std::vector<HrPrim> batch;
    const auto strip = [&](s32 from, s32 to) {
        if (to < from) return;
        HrPrim p;
        p.is_rect = true;
        p.rx = from; p.ry = y1; p.rw = to - from + 1; p.rh = y2 - y1 + 1;
        p.cx1 = x1; p.cy1 = y1; p.cx2 = x2; p.cy2 = y2;
        batch.push_back(p);
    };
    strip(x1, in1 - 1);
    strip(in2 + 1, x2);
    if (!batch.empty()) hr_->draw(batch, y1, y2, vram_.data());
}

void PsxGpu::set_internal_scale(u32 scale) {
    scale = std::clamp<u32>(scale, 1u, MAX_INTERNAL_SCALE);
    if (scale == hr_scale_ && (scale == 1u || hr_)) return;
    flush_hr();
    hr_scale_ = scale;
    if (scale == 1u) {
        if (hr_) hr_->set_scale(1u, vram_.data());
        return;
    }
    if (!hr_) hr_ = make_software_hr_backend();
    hr_->set_scale(scale, vram_.data()); // Starts from the current native picture
}

void PsxGpu::set_hr_backend(std::unique_ptr<HrBackend> backend) {
    flush_hr();
    hr_ = std::move(backend);
    if (hr_ && hr_scale_ > 1u) hr_->set_scale(hr_scale_, vram_.data());
}

const std::vector<u32>& PsxGpu::hr_vram() const {
    static const std::vector<u32> none;
    return (hr_ && hr_scale_ > 1u) ? hr_->picture() : none;
}

void PsxGpu::hr_sync_rect(u32 x, u32 y, u32 w, u32 h) {
    if (hr_scale_ == 1u || !hr_) return;
    flush_hr(); // Keep drawing order with queued primitives
    hr_->sync(x, y, w, h, vram_.data());
}

void PsxGpu::hr_copy_rect(u32 sx, u32 sy, u32 dx, u32 dy, u32 w, u32 h) {
    if (hr_scale_ == 1u || !hr_) return;
    flush_hr();
    hr_->copy(sx, sy, dx, dy, w, h);
}

void PsxGpu::rasterize_triangle(const Vertex& v0, const Vertex& v1_in, const Vertex& v2_in,
                                bool shaded, bool textured, u16 clut_word, u16 texpage_word, bool semi_trans) {
    if (hr_scale_ > 1u) {
        HrPrim p;
        p.shaded   = shaded;
        p.textured = textured;
        p.semi     = semi_trans;
        p.v[0] = v0;
        p.v[1] = v1_in;
        p.v[2] = v2_in;
        p.clut    = clut_word;
        p.texpage = texpage_word;
        p.rim     = hr_rim_;
        // 3D needs at least two corners from the GTE: a 2D piece placed at a projected point (a
        // damage number) has one corner there and the others offset by the game
        p.flat    = (v0.gte ? 1 : 0) + (v1_in.gte ? 1 : 0) + (v2_in.gte ? 1 : 0) < 2;
        hr_queue(p, std::min({v0.x, v1_in.x, v2_in.x}), std::min({v0.y, v1_in.y, v2_in.y}),
                 std::max({v0.x, v1_in.x, v2_in.x}), std::max({v0.y, v1_in.y, v2_in.y}));
    }
    Vertex v1 = v1_in;
    Vertex v2 = v2_in;
    s32 min_x = std::min({v0.x, v1.x, v2.x});
    s32 max_x = std::max({v0.x, v1.x, v2.x});
    s32 min_y = std::min({v0.y, v1.y, v2.y});
    s32 max_y = std::max({v0.y, v1.y, v2.y});

    // Reject oversized PS1 hardware polygons (> 1023 wide or > 511 tall)
    if ((max_x - min_x) >= 1024 || (max_y - min_y) >= 512) {
        return;
    }

    min_x = std::max(min_x, clip_x1_);
    max_x = std::min(max_x, clip_x2_);
    min_y = std::max(min_y, clip_y1_);
    max_y = std::min(max_y, clip_y2_);

    if (min_x > max_x || min_y > max_y) {
        return;
    }
    invalidate_uploads(min_x, min_y, max_x, max_y);

    const auto edge = [](s32 ax, s32 ay, s32 bx, s32 by, s32 px, s32 py) -> s64 {
        return static_cast<s64>(px - ax) * (by - ay) - static_cast<s64>(py - ay) * (bx - ax);
    };

    s64 area = edge(v0.x, v0.y, v1.x, v1.y, v2.x, v2.y);
    if (area == 0) {
        return;
    }
    // Normalize winding so every edge function is >= 0 inside the triangle
    if (area < 0) {
        std::swap(v1, v2);
        area = -area;
    }

    // PS1 fill rule: pixels exactly on a right or bottom edge are not drawn (top-left rule).
    // With this winding (screen y down), an edge a->b is "top or left" when it goes down
    // (dy > 0) or is horizontal going left (dy == 0 && dx < 0); other edges need w > 0.
    const auto bias = [](const Vertex& a, const Vertex& b) -> s64 {
        const s32 dx = b.x - a.x, dy = b.y - a.y;
        return (dy > 0 || (dy == 0 && dx < 0)) ? 0 : -1;
    };
    const s64 bias0 = bias(v1, v2);
    const s64 bias1 = bias(v2, v0);
    const s64 bias2 = bias(v0, v1);

    // Each row is walked only between the pixels inside all three edges, found exactly from the
    // linear edge functions (w + k * step + bias >= 0). Colour and texture coordinates step as
    // quotient and remainder of their weighted sums by area, so every pixel gets floor(sum / area)
    // without a division; inside the triangle the sums are >= 0, where floor is the truncation
    // used before, so the picture is unchanged.
    const s64 sx0 = v2.y - v1.y, sx1 = v0.y - v2.y, sx2 = v1.y - v0.y;
    const auto lin = [](s64 a, s64 b, s64 c, s32 p0, s32 p1, s32 p2) { return a * p0 + b * p1 + c * p2; };
    const auto floor_div = [](s64 a, s64 b) -> s64 { // b > 0
        const s64 q = a / b;
        return (a % b != 0 && a < 0) ? q - 1 : q;
    };
    struct Step { s64 q = 0, r = 0, dq = 0, dr = 0; };
    // Per-pixel step (quotient and remainder of d / area): the same for every row
    const auto make_delta = [&](s64 d) {
        Step s;
        s.dq = floor_div(d, area);
        s.dr = d - s.dq * area;
        return s;
    };
    const auto make_step = [&](s64 n, const Step& delta) {
        Step s = delta;
        s.q = floor_div(n, area);
        s.r = n - s.q * area;
        return s;
    };
    // Lowest / highest k (pixels from min_x) with w + k * s + b >= 0
    const auto bound = [&](s64 w, s64 s, s64 b, s64& lo, s64& hi) {
        const s64 c = w + b;
        if (s == 0) { if (c < 0) { lo = 1; hi = 0; } return; }
        if (s > 0) lo = std::max(lo, -floor_div(c, s)); // ceil(-c / s)
        else       hi = std::min(hi, floor_div(c, -s));
    };
    const s64 dr = lin(sx0, sx1, sx2, v0.r, v1.r, v2.r), dg = lin(sx0, sx1, sx2, v0.g, v1.g, v2.g), db = lin(sx0, sx1, sx2, v0.b, v1.b, v2.b);
    const s64 du = lin(sx0, sx1, sx2, v0.u, v1.u, v2.u), dv = lin(sx0, sx1, sx2, v0.v, v1.v, v2.v);
    const Step dsr = make_delta(dr), dsg = make_delta(dg), dsb = make_delta(db), dsu = make_delta(du), dsv = make_delta(dv);
    // Texture lookup set up once per triangle (as sample_texture)
    const u32 mask_x = (texwin_ & 0x1Fu) * 8u, mask_y = ((texwin_ >> 5) & 0x1Fu) * 8u;
    const u32 off_x = ((texwin_ >> 10) & 0x1Fu) * 8u, off_y = ((texwin_ >> 15) & 0x1Fu) * 8u;
    const u32 tp_x = (texpage_word & 0x0Fu) * 64u, tp_y = ((texpage_word >> 4) & 0x01u) * 256u;
    const u32 depth = (texpage_word >> 7) & 0x03u;
    const u32 clut_x = (clut_word & 0x3Fu) * 16u, clut_y = (clut_word >> 6) & 0x1FFu;
    const auto texel_at = [&](u8 tu, u8 tv) VSPORT_LAMBDA_INLINE -> u16 {
        tu = static_cast<u8>((tu & ~mask_x) | (off_x & mask_x));
        tv = static_cast<u8>((tv & ~mask_y) | (off_y & mask_y));
        if (depth == 0) {
            const u16 tw = read_vram_pixel(tp_x + (tu / 4u), tp_y + tv);
            return read_vram_pixel(clut_x + ((tw >> ((tu & 3u) * 4u)) & 0x0Fu), clut_y);
        }
        if (depth == 1) {
            const u16 tw = read_vram_pixel(tp_x + (tu / 2u), tp_y + tv);
            return read_vram_pixel(clut_x + ((tw >> ((tu & 1u) * 8u)) & 0xFFu), clut_y);
        }
        return read_vram_pixel(tp_x + tu, tp_y + tv);
    };
    for (s32 py = min_y; py <= max_y; ++py) {
        const s64 e0 = edge(v1.x, v1.y, v2.x, v2.y, min_x, py);
        const s64 e1 = edge(v2.x, v2.y, v0.x, v0.y, min_x, py);
        const s64 e2 = edge(v0.x, v0.y, v1.x, v1.y, min_x, py);
        s64 lo = 0, hi = static_cast<s64>(max_x - min_x);
        bound(e0, sx0, bias0, lo, hi);
        bound(e1, sx1, bias1, lo, hi);
        bound(e2, sx2, bias2, lo, hi);
        if (lo > hi) continue;
        const s64 w0 = e0 + lo * sx0, w1 = e1 + lo * sx1, w2 = e2 + lo * sx2;
        Step sr, sg, sb, su, sv;
        if (shaded) {
            sr = make_step(lin(w0, w1, w2, v0.r, v1.r, v2.r), dsr);
            sg = make_step(lin(w0, w1, w2, v0.g, v1.g, v2.g), dsg);
            sb = make_step(lin(w0, w1, w2, v0.b, v1.b, v2.b), dsb);
        }
        if (textured) {
            su = make_step(lin(w0, w1, w2, v0.u, v1.u, v2.u), dsu);
            sv = make_step(lin(w0, w1, w2, v0.v, v1.v, v2.v), dsv);
        }
        // Plain locals (no address taken), so they stay in registers across the VRAM writes. The
        // step has no branch: its carry comes at random about half the time, and a jump there was
        // mispredicted on most pixels
        s64 rq = sr.q, rr = sr.r, gq = sg.q, gr = sg.r, bq = sb.q, br = sb.r, uq = su.q, ur = su.r, vq = sv.q, vr = sv.r;
        const s64 rdq = dsr.dq, rdr = dsr.dr, gdq = dsg.dq, gdr = dsg.dr, bdq = dsb.dq, bdr = dsb.dr;
        const s64 udq = dsu.dq, udr = dsu.dr, vdq = dsv.dq, vdr = dsv.dr;
        const auto next = [&]() VSPORT_LAMBDA_INLINE {
            const auto step = [area](s64& q, s64& r, s64 dq, s64 dr) VSPORT_LAMBDA_INLINE {
                r += dr;
                const s64 carry = static_cast<s64>(r >= area);
                q += dq + carry;
                r -= area & -carry;
            };
            if (shaded) { step(rq, rr, rdq, rdr); step(gq, gr, gdq, gdr); step(bq, br, bdq, bdr); }
            if (textured) { step(uq, ur, udq, udr); step(vq, vr, vdq, vdr); }
        };
        const s32 px_end = min_x + static_cast<s32>(hi);
#ifdef VSPORT_PROFILE
        prof_.tri_pixels += static_cast<u64>(hi - lo + 1);
        ++prof_.tri_rows;
#endif
        for (s32 px = min_x + static_cast<s32>(lo); px <= px_end; ++px, next()) {
            {
                u8 r = v0.r, g = v0.g, b = v0.b;
                if (shaded) {
                    r = static_cast<u8>(rq);
                    g = static_cast<u8>(gq);
                    b = static_cast<u8>(bq);
                }

                if (textured) {
                    const u16 texel = texel_at(static_cast<u8>(uq), static_cast<u8>(vq));
                    if (texel == 0) continue; // PS1 transparent texel 0x0000

                    const u32 tr = (texel & 0x1Fu) << 3;
                    const u32 tg = ((texel >> 5) & 0x1Fu) << 3;
                    const u32 tb = ((texel >> 10) & 0x1Fu) << 3;

                    // Modulate with vertex color (0x80 = neutral brightness on PS1!)
                    const u8 mr = static_cast<u8>(std::min<u32>(255u, (tr * r) >> 7));
                    const u8 mg = static_cast<u8>(std::min<u32>(255u, (tg * g) >> 7));
                    const u8 mb = static_cast<u8>(std::min<u32>(255u, (tb * b) >> 7));
                    const u16 out_px = (semi_trans && (texel & 0x8000u) != 0)
                        ? blend_psx_abr(read_vram_pixel(static_cast<u32>(px), static_cast<u32>(py)), mr, mg, mb, (texpage_word >> 5) & 3u)
                        : rgb888_to_555(mr, mg, mb);
                    // Bit 15 of the texel is written along (it is the pixel's mask bit)
                    plot_vram_pixel(static_cast<u32>(px), static_cast<u32>(py), static_cast<u16>(out_px | (texel & 0x8000u)));
                } else {
                    const u16 out_px = semi_trans
                        ? blend_psx_abr(read_vram_pixel(static_cast<u32>(px), static_cast<u32>(py)), r, g, b, (texpage_word >> 5) & 3u)
                        : rgb888_to_555(r, g, b);
                    plot_vram_pixel(static_cast<u32>(px), static_cast<u32>(py), out_px);
                }
            }
        }
    }
}

PsxGpu::Vertex PsxGpu::line_vertex(u32 color_word, u32 xy) const {
    Vertex v;
    v.r = static_cast<u8>(color_word & 0xFFu);
    v.g = static_cast<u8>((color_word >> 8) & 0xFFu);
    v.b = static_cast<u8>((color_word >> 16) & 0xFFu);
    v.x = sign_extend_11(xy & 0xFFFFu) + draw_off_x_;
    v.y = sign_extend_11(xy >> 16) + draw_off_y_;
    if (pgxp_ && hr_scale_ > 1u) {
        v.gte = pgxp_->seen(xy, FLAT_GTE_AGE);
        PgxpCache::Point pt;
        if (pgxp_->lookup(xy, pt)) {
            v.exact = true;
            v.fx    = pt.x + static_cast<float>(draw_off_x_);
            v.fy    = pt.y + static_cast<float>(draw_off_y_);
            v.fz    = pt.z;
        }
        // A line end belongs to the 3D view also when the GTE made a point right beside it: the
        // battle range sphere is drawn in dashes, each starting a pixel next to the GTE's point.
        // (A status screen pointer's other end lies at its text, away from any 3D point.)
        if (!v.gte && v.exact) v.gte = true;
        const s32 sx = sign_extend_11(xy & 0xFFFFu), sy = sign_extend_11(xy >> 16);
        for (s32 dy = -2; dy <= 2 && !v.gte; ++dy) {
            for (s32 dx = -2; dx <= 2 && !v.gte; ++dx) {
                const u32 near = (static_cast<u32>(static_cast<u16>(sy + dy)) << 16) | static_cast<u16>(sx + dx);
                v.gte = pgxp_->seen(near, FLAT_GTE_AGE);
            }
        }
    }
    return v;
}

void PsxGpu::draw_line(const Vertex& a, const Vertex& b, bool shaded, bool semi) {
    const s32 adx = std::abs(b.x - a.x), ady = std::abs(b.y - a.y);
    if (adx >= 1024 || ady >= 512) return; // Too long for the PS1: not drawn
    if (hr_scale_ > 1u) {
        // Upscaled: a band one native pixel thick along the line, as two triangles, from the
        // first pixel to the last (inclusive), so it is as thick as the original line
        const bool x_major = adx >= ady;
        const Vertex& s = x_major ? (a.x <= b.x ? a : b) : (a.y <= b.y ? a : b);
        const Vertex& e = (&s == &a) ? b : a;
        HrPrim p;
        p.shaded = shaded;
        p.semi   = semi;
        p.texpage = texpage_; // Blend mode
        // Part of the 2D layer when an end is not from the GTE (a status screen pointer runs from
        // the 3D model to the text): only such ends are narrowed with it (squash_flat_prims)
        p.flat   = !(a.gte && b.gte);
        const s32 bx1 = std::min(a.x, b.x), by1 = std::min(a.y, b.y), bx2 = std::max(a.x, b.x), by2 = std::max(a.y, b.y);
        for (const u8 half : {HrPrim::LINE_FIRST, HrPrim::LINE_SECOND}) {
            p.line = static_cast<u8>(half | (x_major ? HrPrim::LINE_X_MAJOR : 0));
            set_line_band(p, s, e);
            hr_queue(p, bx1, by1, bx2, by2);
        }
    }

    // The PS1's own line stepping (as in Mednafen / DuckStation): 32.32 fixed point, drawn from
    // left to right, every pixel from the first point to the last
    const Vertex* p0 = &a;
    const Vertex* p1 = &b;
    const s32 k = std::max(adx, ady);
    if (p0->x >= p1->x && k > 0) std::swap(p0, p1);
    const auto divide = [k](s64 delta) {
        s64 d = static_cast<s64>(static_cast<u64>(delta) << 32);
        if (d < 0) d -= k - 1;
        if (d > 0) d += k - 1;
        return d / k;
    };
    s64 sx = 0, sy = 0;
    s32 sr = 0, sg = 0, sb = 0;
    if (k > 0) {
        sx = divide(p1->x - p0->x);
        sy = divide(p1->y - p0->y);
        if (shaded) {
            sr = (static_cast<s32>(p1->r) - p0->r) * 4096 / k;
            sg = (static_cast<s32>(p1->g) - p0->g) * 4096 / k;
            sb = (static_cast<s32>(p1->b) - p0->b) * 4096 / k;
        }
    }
    s64 cx = (static_cast<s64>(p0->x) * (s64{1} << 32)) + (s64{1} << 31) - 1024;
    s64 cy = (static_cast<s64>(p0->y) * (s64{1} << 32)) + (s64{1} << 31);
    if (sy < 0) cy -= 1024;
    s32 cr = (p0->r << 12) | (1 << 11), cg = (p0->g << 12) | (1 << 11), cb = (p0->b << 12) | (1 << 11);
    {
        const s32 ix1 = std::max(std::min(a.x, b.x), clip_x1_), iy1 = std::max(std::min(a.y, b.y), clip_y1_);
        const s32 ix2 = std::min(std::max(a.x, b.x), clip_x2_), iy2 = std::min(std::max(a.y, b.y), clip_y2_);
        if (ix1 <= ix2 && iy1 <= iy2) invalidate_uploads(ix1, iy1, ix2, iy2);
    }
    const u32 abr = (texpage_ >> 5) & 3u;
    for (s32 i = 0; i <= k; ++i) {
        const s32 x = static_cast<s32>(cx >> 32); // Not wrapped, as for polygons
        const s32 y = static_cast<s32>(cy >> 32);
        if (x >= clip_x1_ && x <= clip_x2_ && y >= clip_y1_ && y <= clip_y2_) {
            const u8 r = shaded ? static_cast<u8>(cr >> 12) : a.r;
            const u8 g = shaded ? static_cast<u8>(cg >> 12) : a.g;
            const u8 bl = shaded ? static_cast<u8>(cb >> 12) : a.b;
            const u16 out_px = semi ? blend_psx_abr(read_vram_pixel(static_cast<u32>(x), static_cast<u32>(y)), r, g, bl, abr)
                                    : rgb888_to_555(r, g, bl);
            plot_vram_pixel(static_cast<u32>(x), static_cast<u32>(y), out_px);
        }
        cx += sx;
        cy += sy;
        cr += sr;
        cg += sg;
        cb += sb;
    }
}

void PsxGpu::dispatch_gp0_packet() {
#ifdef VSPORT_PROFILE
    // Profiling build: time per kind of command (polygon, line, rectangle, fill, copy, other)
    const u8 pop = static_cast<u8>((fifo_[0] >> 24) & 0xFFu);
    const u32 kind = pop >= 0x20 && pop <= 0x3F ? 0u : pop >= 0x40 && pop <= 0x5F ? 1u : pop >= 0x60 && pop <= 0x7F ? 2u
                   : pop == 0x02 ? 3u : pop >= 0x80 && pop <= 0x9F ? 4u : 7u;
    const auto t0 = std::chrono::steady_clock::now();
    struct Done {
        PsxGpu& g; u32 k; std::chrono::steady_clock::time_point t;
        ~Done() { g.prof_.ns[k] += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t).count()); ++g.prof_.count[k]; }
    } done{*this, kind, t0};
#endif
    const u32 w0 = fifo_[0];
    const u8 op  = static_cast<u8>((w0 >> 24) & 0xFFu);

    if (op >= 0x20 && op <= 0x3F) {
        // Polygons (3 or 4 vertices)
        const bool quad      = (op & 0x08u) != 0;
        const bool shaded    = (op & 0x10u) != 0;
        const bool textured  = (op & 0x04u) != 0;
        const bool raw_tex   = (op & 0x01u) != 0;
        const bool semi      = (op & 0x02u) != 0;
        const int num_verts  = quad ? 4 : 3;

        std::array<Vertex, 4> verts{};
        u16 clut_word    = 0;
        u16 texpage_word = texpage_;

        std::size_t idx = 0;
        for (int i = 0; i < num_verts; ++i) {
            if (i == 0 || shaded) {
                const u32 col = fifo_[idx++];
                verts[i].r = (textured && raw_tex) ? 0x80u : static_cast<u8>(col & 0xFFu);
                verts[i].g = (textured && raw_tex) ? 0x80u : static_cast<u8>((col >> 8) & 0xFFu);
                verts[i].b = (textured && raw_tex) ? 0x80u : static_cast<u8>((col >> 16) & 0xFFu);
            } else {
                verts[i].r = verts[0].r;
                verts[i].g = verts[0].g;
                verts[i].b = verts[0].b;
            }

            const u32 xy = fifo_[idx++];
            verts[i].x = sign_extend_11(xy & 0xFFFFu) + draw_off_x_;
            verts[i].y = sign_extend_11(xy >> 16) + draw_off_y_;
            if (pgxp_ && hr_scale_ > 1u) {
                verts[i].gte = pgxp_->seen(xy, FLAT_GTE_AGE);
                PgxpCache::Point pt;
                if (pgxp_->lookup(xy, pt)) {
                    verts[i].exact = true;
                    verts[i].fx    = pt.x + static_cast<float>(draw_off_x_);
                    verts[i].fy    = pt.y + static_cast<float>(draw_off_y_);
                    verts[i].fz    = pt.z;
                }
            }

            if (textured) {
                const u32 uv = fifo_[idx++];
                verts[i].u = static_cast<u8>(uv & 0xFFu);
                verts[i].v = static_cast<u8>((uv >> 8) & 0xFFu);
                if (i == 0) clut_word = static_cast<u16>(uv >> 16);
                if (i == 1) {
                    texpage_word = static_cast<u16>(uv >> 16);
                    texpage_     = texpage_word;
                }
            }
        }

        // Vagrant Story's rim light (cutscenes, menus): the model is drawn once with an over-bright
        // white colour (FFFFFF), shifted about one pixel toward the light, then normally on top.
        bool rim = textured && !semi && !raw_tex;
        for (int i = 0; i < num_verts && rim; ++i) {
            rim = verts[i].r == 0xFFu && verts[i].g == 0xFFu && verts[i].b == 0xFFu;
        }
        if (rim && rim_mode_ == RimLight::Off) {
            ++primitives_drawn_;
            return;
        }
        hr_rim_ = rim; // Soft or sharp: the upscaled copy is reshaped when drawn
        rasterize_triangle(verts[0], verts[1], verts[2], shaded, textured, clut_word, texpage_word, semi);
        if (quad) {
            rasterize_triangle(verts[1], verts[2], verts[3], shaded, textured, clut_word, texpage_word, semi);
        }
        hr_rim_ = false;
        ++primitives_drawn_;
        return;
    }

    if (op >= 0x40 && op <= 0x5F) {
        // Lines: colour + position per point (the colour only once when not shaded)
        const bool shaded = (op & 0x10u) != 0;
        const bool semi   = (op & 0x02u) != 0;
        const Vertex a = line_vertex(w0, fifo_[1]);
        const Vertex b = line_vertex(shaded ? fifo_[2] : w0, fifo_[shaded ? 3 : 2]);
        draw_line(a, b, shaded, semi);
        if ((op & 0x08u) != 0) { // Polyline: more points follow, up to the end marker
            in_polyline_        = true;
            poly_shaded_        = shaded;
            poly_semi_          = semi;
            poly_color_         = w0;
            poly_color_waiting_ = false;
            poly_last_          = b;
            poly_valid_         = true;
        }
        ++primitives_drawn_;
        return;
    }

    if (op >= 0x60 && op <= 0x7F) {
        // Rectangles / Sprites
        const bool textured = (op & 0x04u) != 0;
        const bool semi     = (op & 0x02u) != 0;
        const bool raw_tex  = (op & 0x01u) != 0;
        const u8 size_code  = (op >> 3) & 0x03u;

        const u8 cr = (textured && raw_tex) ? 0x80u : static_cast<u8>(w0 & 0xFFu);
        const u8 cg = (textured && raw_tex) ? 0x80u : static_cast<u8>((w0 >> 8) & 0xFFu);
        const u8 cb = (textured && raw_tex) ? 0x80u : static_cast<u8>((w0 >> 16) & 0xFFu);

        std::size_t idx = 1;
        const u32 xy = fifo_[idx++];
        const s32 rx = sign_extend_11(xy & 0xFFFFu) + draw_off_x_;
        const s32 ry = sign_extend_11(xy >> 16) + draw_off_y_;

        u8 base_u = 0, base_v = 0;
        u16 clut_word = 0;
        if (textured) {
            const u32 uv = fifo_[idx++];
            base_u    = static_cast<u8>(uv & 0xFFu);
            base_v    = static_cast<u8>((uv >> 8) & 0xFFu);
            clut_word = static_cast<u16>(uv >> 16);
        }

        s32 rw = 0, rh = 0;
        switch (size_code) {
            case 0: {
                const u32 wh = fifo_[idx++];
                rw = static_cast<s32>(wh & 0x3FFu);
                rh = static_cast<s32>((wh >> 16) & 0x1FFu);
                break;
            }
            case 1: rw = 1;  rh = 1;  break;
            case 2: rw = 8;  rh = 8;  break;
            case 3: rw = 16; rh = 16; break;
        }

        if (hr_scale_ > 1u) {
            HrPrim p;
            p.is_rect  = true;
            p.textured = textured;
            p.semi     = semi;
            p.rx = rx; p.ry = ry; p.rw = rw; p.rh = rh;
            p.cr = cr; p.cg = cg; p.cb = cb;
            p.bu = base_u; p.bv = base_v;
            p.clut    = clut_word;
            p.texpage = texpage_;
            // Sprites are always 2D here: the game draws 3D only with polygons, and effects placed
            // at a projected point (damage numbers) must be narrowed together with their other pieces
            p.flat    = true;
            hr_queue(p, rx, ry, rx + rw - 1, ry + rh - 1);
        }
        {
            const s32 ix1 = std::max(rx, clip_x1_), iy1 = std::max(ry, clip_y1_);
            const s32 ix2 = std::min(rx + rw - 1, clip_x2_), iy2 = std::min(ry + rh - 1, clip_y2_);
            if (ix1 <= ix2 && iy1 <= iy2) invalidate_uploads(ix1, iy1, ix2, iy2);
        }
        for (s32 dy = 0; dy < rh; ++dy) {
            const s32 py = ry + dy;
            if (py < clip_y1_ || py > clip_y2_) continue;
            for (s32 dx = 0; dx < rw; ++dx) {
                const s32 px = rx + dx;
                if (px < clip_x1_ || px > clip_x2_) continue;

                if (textured) {
                    const u16 texel = sample_texture(static_cast<u8>(base_u + dx),
                                                     static_cast<u8>(base_v + dy),
                                                     clut_word, texpage_);
                    if (texel == 0) continue;
                    const u32 tr = (texel & 0x1Fu) << 3;
                    const u32 tg = ((texel >> 5) & 0x1Fu) << 3;
                    const u32 tb = ((texel >> 10) & 0x1Fu) << 3;
                    const u8 mr = static_cast<u8>(std::min<u32>(255u, (tr * cr) >> 7));
                    const u8 mg = static_cast<u8>(std::min<u32>(255u, (tg * cg) >> 7));
                    const u8 mb = static_cast<u8>(std::min<u32>(255u, (tb * cb) >> 7));
                    const u16 out_px = (semi && (texel & 0x8000u) != 0)
                        ? blend_psx_abr(read_vram_pixel(static_cast<u32>(px), static_cast<u32>(py)), mr, mg, mb, (texpage_ >> 5) & 3u)
                        : rgb888_to_555(mr, mg, mb);
                    plot_vram_pixel(static_cast<u32>(px), static_cast<u32>(py), static_cast<u16>(out_px | (texel & 0x8000u)));
                } else {
                    const u16 out_px = semi
                        ? blend_psx_abr(read_vram_pixel(static_cast<u32>(px), static_cast<u32>(py)), cr, cg, cb, (texpage_ >> 5) & 3u)
                        : rgb888_to_555(cr, cg, cb);
                    plot_vram_pixel(static_cast<u32>(px), static_cast<u32>(py), out_px);
                }
            }
        }
        ++primitives_drawn_;
        return;
    }

    switch (op) {
        case 0x02: { // Fast Fill VRAM
            const u16 fill_col = rgb888_to_555(static_cast<u8>(w0 & 0xFFu),
                                               static_cast<u8>((w0 >> 8) & 0xFFu),
                                               static_cast<u8>((w0 >> 16) & 0xFFu));
            const u32 fx = fifo_[1] & 0x3F0u;
            const u32 fy = (fifo_[1] >> 16) & 0x1FFu;
            const u32 fw = ((fifo_[2] & 0x3FFu) + 0x0Fu) & ~0x0Fu;
            const u32 fh = (fifo_[2] >> 16) & 0x1FFu;
            flush_hr(); // Queued primitives may still read textures from this area
            for (u32 dy = 0; dy < fh; ++dy) {
                for (u32 dx = 0; dx < fw; ++dx) {
                    write_vram_pixel(fx + dx, fy + dy, fill_col);
                }
            }
            hr_sync_rect(fx, fy, fw, fh);
            if (interp_on_ && hr_scale_ > 1u) {
                HrOp fop;
                fop.fill = true;
                fop.x = static_cast<s32>(fx); fop.y = static_cast<s32>(fy); fop.w = static_cast<s32>(fw); fop.h = static_cast<s32>(fh);
                fop.color = fill_col;
                rec_cur_.ops.push_back(std::move(fop));
                rec_cur_.offs.emplace_back();
            }
            if (fw > 0 && fh > 0) invalidate_uploads(static_cast<s32>(fx), static_cast<s32>(fy), static_cast<s32>(fx + fw - 1), static_cast<s32>(fy + fh - 1));
            ++primitives_drawn_;
            break;
        }
        case 0x80: { // VRAM -> VRAM Copy
            const u32 sx = fifo_[1] & 0x3FFu, sy = (fifo_[1] >> 16) & 0x1FFu;
            const u32 dx = fifo_[2] & 0x3FFu, dy = (fifo_[2] >> 16) & 0x1FFu;
            u32 cw = fifo_[3] & 0x3FFu, ch = (fifo_[3] >> 16) & 0x1FFu;
            if (cw == 0) cw = 0x400u;
            if (ch == 0) ch = 0x200u;
            flush_hr(); // Queued primitives may still read textures from the destination
            std::vector<u16> tmp(cw * ch);
            for (u32 y = 0; y < ch; ++y) {
                for (u32 x = 0; x < cw; ++x) {
                    tmp[y * cw + x] = read_vram_pixel(sx + x, sy + y);
                }
            }
            for (u32 y = 0; y < ch; ++y) {
                for (u32 x = 0; x < cw; ++x) {
                    plot_vram_pixel(dx + x, dy + y, tmp[y * cw + x]);
                }
            }
            hr_copy_rect(sx, sy, dx, dy, cw, ch); // Keep the copied picture at full detail
            invalidate_uploads(static_cast<s32>(dx), static_cast<s32>(dy), static_cast<s32>(dx + cw - 1), static_cast<s32>(dy + ch - 1));
            if (interp_on_) interp_write(static_cast<s32>(dx), static_cast<s32>(dy), static_cast<s32>(dx + cw - 1), static_cast<s32>(dy + ch - 1));
            break;
        }
        case 0xA0: { // CPU -> VRAM Transfer
            xfer_x_  = fifo_[1] & 0x3FFu;
            xfer_y_  = (fifo_[1] >> 16) & 0x1FFu;
            xfer_w_  = fifo_[2] & 0x3FFu;
            xfer_h_  = (fifo_[2] >> 16) & 0x1FFu;
            if (xfer_w_ == 0) xfer_w_ = 0x400u;
            if (xfer_h_ == 0) xfer_h_ = 0x200u;
            xfer_cx_ = 0;
            xfer_cy_ = 0;
            flush_hr(); // Draw queued primitives before the upload replaces textures they use
            mode_    = Gp0Mode::CpuToVramCopy;
            break;
        }
        case 0xC0: { // VRAM -> CPU Read
            xfer_x_  = fifo_[1] & 0x3FFu;
            xfer_y_  = (fifo_[1] >> 16) & 0x1FFu;
            xfer_w_  = fifo_[2] & 0x3FFu;
            xfer_h_  = (fifo_[2] >> 16) & 0x1FFu;
            if (xfer_w_ == 0) xfer_w_ = 0x400u;
            if (xfer_h_ == 0) xfer_h_ = 0x200u;
            xfer_cx_ = 0;
            xfer_cy_ = 0;
            mode_    = Gp0Mode::VramToCpuRead;
            break;
        }
        case 0xE1: { // Draw Mode Setting (Texpage)
            texpage_ = static_cast<u16>(w0 & 0x7FFu);
            stat_set((stat() & ~0x7FFu) | (w0 & 0x7FFu));
            break;
        }
        case 0xE3: { // Drawing Area Top-Left
            if (depth_buffer_ && hr_scale_ > 1u && hr_) {
                // The game sets the drawing area when it starts a new picture: depth starts over
                flush_hr();
                hr_->clear_depth();
            }
            clip_x1_ = static_cast<s32>(w0 & 0x3FFu);
            clip_y1_ = static_cast<s32>((w0 >> 10) & 0x1FFu);
            break;
        }
        case 0xE4: { // Drawing Area Bottom-Right
            clip_x2_ = static_cast<s32>(w0 & 0x3FFu);
            clip_y2_ = static_cast<s32>((w0 >> 10) & 0x1FFu);
            break;
        }
        case 0xE5: { // Drawing Offset
            draw_off_x_ = sign_extend_11(w0 & 0x7FFu);
            draw_off_y_ = sign_extend_11((w0 >> 11) & 0x7FFu);
            break;
        }
        case 0xE2: { // Texture Window (mask/offset in 8-texel steps)
            texwin_ = w0 & 0x000FFFFFu;
            break;
        }
        case 0xE6: { // Mask bit setting
            mask_set_   = (w0 & 1u) != 0;
            mask_check_ = (w0 & 2u) != 0;
            stat_set((stat() & ~(3u << 11)) | ((w0 & 3u) << 11));
            break;
        }
        default:
            break;
    }
}

void PsxGpu::export_bgra8888(std::vector<u32>& out_pixels, u32& out_w, u32& out_h, bool full_vram) const {
    const u32 sx = full_vram ? 0u : disp_vram_x_;
    const u32 sy = full_vram ? 0u : disp_vram_y_;
    out_w        = full_vram ? VRAM_WIDTH : disp_width_;
    out_h        = full_vram ? VRAM_HEIGHT : disp_height_;

    out_pixels.resize(static_cast<std::size_t>(out_w) * out_h);
    if (!full_vram && is_24bit_display()) {
        for (u32 y = 0; y < out_h; ++y) {
            const u32 vy = (sy + y) & 511u;
            for (u32 x = 0; x < out_w; ++x) {
                const u32 bx = (sx * 2u + x * 3u) & 2047u;
                auto vram_byte = [&](u32 b_off) -> u32 {
                    const u16 w = vram_[vy * VRAM_WIDTH + ((b_off >> 1) & 1023u)];
                    return ((b_off & 1u) != 0) ? ((w >> 8) & 0xFFu) : (w & 0xFFu);
                };
                const u32 r = vram_byte(bx);
                const u32 g = vram_byte((bx + 1u) & 2047u);
                const u32 b = vram_byte((bx + 2u) & 2047u);
                out_pixels[y * out_w + x] = 0xFF000000u | (r << 16) | (g << 8) | b;
            }
        }
        return;
    }

    for (u32 y = 0; y < out_h; ++y) {
        for (u32 x = 0; x < out_w; ++x) {
            const u16 px = read_vram_pixel(sx + x, sy + y);
            const u32 r  = ((px & 0x1Fu) * 527u + 23u) >> 6;
            const u32 g  = (((px >> 5) & 0x1Fu) * 527u + 23u) >> 6;
            const u32 b  = (((px >> 10) & 0x1Fu) * 527u + 23u) >> 6;
            out_pixels[y * out_w + x] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }
}

bool PsxGpu::dump_ppm(const std::filesystem::path& path, bool full_vram) const {
    std::ofstream out(path, std::ios::binary);
    if (!out.is_open()) {
        return false;
    }

    const u32 sx = full_vram ? 0u : disp_vram_x_;
    const u32 sy = full_vram ? 0u : disp_vram_y_;
    const u32 w  = full_vram ? VRAM_WIDTH : disp_width_;
    const u32 h  = full_vram ? VRAM_HEIGHT : disp_height_;

    if (!full_vram && !display_enabled()) {
        // Video output switched off by the game: black picture
        const u32 s = (!is_24bit_display() && hr_scale_ > 1u) ? hr_scale_ : 1u;
        out << "P6\n" << (w * s) << " " << (h * s) << "\n255\n";
        const std::vector<char> black(static_cast<std::size_t>(w * s) * 3u, 0);
        for (u32 y = 0; y < h * s; ++y) out.write(black.data(), static_cast<std::streamsize>(black.size()));
        return out.good();
    }

    if (!full_vram && !is_24bit_display() && hr_scale_ > 1u) {
        // Upscaled display picture at internal resolution
        const u32 s = hr_scale_, hw = VRAM_WIDTH * s, hh = VRAM_HEIGHT * s;
        const std::vector<u32>& pic = hr_vram();
        if (pic.size() != static_cast<std::size_t>(hw) * hh) return false;
        out << "P6\n" << (w * s) << " " << (h * s) << "\n255\n";
        std::vector<u8> hrow(w * s * 3u);
        for (u32 y = 0; y < h * s; ++y) {
            for (u32 x = 0; x < w * s; ++x) {
                const u32 px = pic[static_cast<std::size_t>((sy * s + y) % hh) * hw + (sx * s + x) % hw];
                hrow[x * 3u + 0] = static_cast<u8>(px & 0xFFu);
                hrow[x * 3u + 1] = static_cast<u8>((px >> 8) & 0xFFu);
                hrow[x * 3u + 2] = static_cast<u8>((px >> 16) & 0xFFu);
            }
            out.write(reinterpret_cast<const char*>(hrow.data()), static_cast<std::streamsize>(hrow.size()));
        }
        return out.good();
    }

    out << "P6\n" << w << " " << h << "\n255\n";
    std::vector<u8> row(w * 3u);
    if (!full_vram && is_24bit_display()) {
        for (u32 y = 0; y < h; ++y) {
            const u32 vy = (sy + y) & 511u;
            for (u32 x = 0; x < w; ++x) {
                const u32 bx = (sx * 2u + x * 3u) & 2047u;
                auto vram_byte = [&](u32 b_off) -> u8 {
                    const u16 hw = vram_[vy * VRAM_WIDTH + ((b_off >> 1) & 1023u)];
                    return static_cast<u8>(((b_off & 1u) != 0) ? ((hw >> 8) & 0xFFu) : (hw & 0xFFu));
                };
                row[x * 3u + 0] = vram_byte(bx);
                row[x * 3u + 1] = vram_byte((bx + 1u) & 2047u);
                row[x * 3u + 2] = vram_byte((bx + 2u) & 2047u);
            }
            out.write(reinterpret_cast<const char*>(row.data()), static_cast<std::streamsize>(row.size()));
        }
        return out.good();
    }

    for (u32 y = 0; y < h; ++y) {
        for (u32 x = 0; x < w; ++x) {
            const u16 px = read_vram_pixel(sx + x, sy + y);
            row[x * 3u + 0] = static_cast<u8>(((px & 0x1Fu) * 527u + 23u) >> 6);
            row[x * 3u + 1] = static_cast<u8>((((px >> 5) & 0x1Fu) * 527u + 23u) >> 6);
            row[x * 3u + 2] = static_cast<u8>((((px >> 10) & 0x1Fu) * 527u + 23u) >> 6);
        }
        out.write(reinterpret_cast<const char*>(row.data()), static_cast<std::streamsize>(row.size()));
    }
    return out.good();
}

// --- Frame interpolation -------------------------------------------------------------------

namespace {
// Identity of a primitive across frames: what it draws, not where (texture, CLUT, texture
// coordinates, colours for untextured ones). Positions are matched separately.
u64 interp_key(const HrPrim& p) noexcept {
    u64 h = 0xCBF29CE484222325ull;
    const auto mix = [&](u64 v) { h = (h ^ v) * 0x100000001B3ull; };
    mix((p.is_rect ? 1u : 0u) | (p.textured ? 2u : 0u) | (p.semi ? 4u : 0u) | (p.rim ? 8u : 0u) | (p.shaded ? 16u : 0u) | (p.line ? 32u : 0u));
    if (p.textured) {
        mix(p.texpage);
        mix(p.clut);
        if (p.is_rect) {
            mix(static_cast<u64>(p.bu) | (static_cast<u64>(p.bv) << 8));
            mix(static_cast<u64>(p.rw) | (static_cast<u64>(p.rh) << 16));
        } else {
            for (int i = 0; i < 3; ++i) mix(static_cast<u64>(p.v[i].u) | (static_cast<u64>(p.v[i].v) << 8));
        }
    } else if (p.is_rect) {
        mix(static_cast<u64>(p.cr) | (static_cast<u64>(p.cg) << 8) | (static_cast<u64>(p.cb) << 16));
        mix(static_cast<u64>(p.rw) | (static_cast<u64>(p.rh) << 16));
    } else {
        for (int i = 0; i < 3; ++i) mix(static_cast<u64>(p.v[i].r) | (static_cast<u64>(p.v[i].g) << 8) | (static_cast<u64>(p.v[i].b) << 16));
    }
    return h;
}
float vpos_x(const GpuVertex& v) noexcept { return v.exact ? v.fx : static_cast<float>(v.x); }
float vpos_y(const GpuVertex& v) noexcept { return v.exact ? v.fy : static_cast<float>(v.y); }
void prim_centre(const HrPrim& p, float& x, float& y) noexcept {
    if (p.is_rect) {
        x = static_cast<float>(p.rx) + static_cast<float>(p.rw) * 0.5f;
        y = static_cast<float>(p.ry) + static_cast<float>(p.rh) * 0.5f;
    } else {
        x = (vpos_x(p.v[0]) + vpos_x(p.v[1]) + vpos_x(p.v[2])) / 3.0f;
        y = (vpos_y(p.v[0]) + vpos_y(p.v[1]) + vpos_y(p.v[2])) / 3.0f;
    }
}

} // namespace

void PsxGpu::picture_snapshot(bool restore) {
    if (restore) { rim_dx_ = snap_rim_dx_; rim_dy_ = snap_rim_dy_; }
    else { snap_rim_dx_ = rim_dx_; snap_rim_dy_ = rim_dy_; }
    if (!hr_ || hr_scale_ <= 1u) return;
    if (!restore) flush_hr();
    hr_->snapshot(restore);
}

void PsxGpu::interp_clear() {
    rec_cur_   = RecFrame{};
    rec_prev_  = RecFrame{};
    alt_count_ = 0;
}

void PsxGpu::set_frame_interpolation(bool on) {
    if (on == interp_on_) return;
    flush_hr();
    interp_on_ = on;
    interp_clear();
}

bool PsxGpu::compute_display_image() const {
    const s32 dx1 = static_cast<s32>(disp_vram_x_), dy1 = static_cast<s32>(disp_vram_y_);
    const s32 dx2 = dx1 + static_cast<s32>(disp_width_) - 1, dy2 = dy1 + static_cast<s32>(disp_height_) - 1;
    const auto overlap = [](s32 ax1, s32 ay1, s32 ax2, s32 ay2, s32 bx1, s32 by1, s32 bx2, s32 by2) -> s64 {
        const s64 w = std::min(ax2, bx2) - std::max(ax1, bx1) + 1, h = std::min(ay2, by2) - std::max(ay1, by1) + 1;
        return w > 0 && h > 0 ? w * h : 0;
    };
    const s64 need = static_cast<s64>(disp_width_) * disp_height_ * 7 / 10;
    for (const TexUpload& u : uploads_) {
        const s32 ux2 = u.x + u.w - 1, uy2 = u.y + u.h - 1;
        s64 intact = overlap(u.x, u.y, ux2, uy2, dx1, dy1, dx2, dy2);
        if (intact < need) continue;
        // What was drawn over it since does not count (overlapping damage counts twice: on the safe side)
        for (u32 i = 0; i < u.ndamage; ++i) intact -= overlap(u.dmg[i][0], u.dmg[i][1], u.dmg[i][2], u.dmg[i][3], dx1, dy1, dx2, dy2);
        if (intact >= need) return true;
    }
    return false;
}

void PsxGpu::on_vblank() noexcept {
    ++vb_count_;
    display_image_ = !uploads_.empty() && compute_display_image();
    // All in-between pictures shown (their last vblank is over): the new picture stays
    if (alt_count_ != 0 && (vb_count_ - alt_vb_ - 1u) * presents_per_vb_ >= alt_count_ && vb_count_ - alt_vb_ > 1u) alt_count_ = 0;
}

void* PsxGpu::display_picture_view() const {
    if (!hr_ || hr_scale_ <= 1u) return nullptr;
    const u32 slot = alt_slot_now();
    if (slot < alt_count_) {
        if (void* v = hr_->gpu_alt_picture_view(slot)) return v;
    }
    return hr_->gpu_picture_view();
}

void PsxGpu::interp_write(s32 x1, s32 y1, s32 x2, s32 y2) {
    // An image put straight into the picture (a movie frame, a background) cannot be redrawn from
    // the recorded primitives. Checked at the swap against the area then shown; a few pixels (the
    // game writes a 2x1 marker every frame) do not matter.
    if ((x2 - x1 + 1) * (y2 - y1 + 1) > 16) rec_cur_.writes.push_back({x1, y1, x2, y2});
}
void PsxGpu::interp_on_swap() {
    const u32 interval = vb_count_ - last_swap_vb_;
    last_swap_vb_ = vb_count_;
    alt_count_ = 0;
    if (!interp_on_ || hr_scale_ <= 1u || !hr_) {
        interp_clear();
        return;
    }
    flush_hr(); // The new picture is complete (and its last primitives recorded)
    {
        const s32 dx1 = static_cast<s32>(disp_vram_x_), dy1 = static_cast<s32>(disp_vram_y_);
        const s32 dx2 = dx1 + static_cast<s32>(disp_width_) - 1, dy2 = dy1 + static_cast<s32>(disp_height_) - 1;
        for (const auto& w : rec_cur_.writes) {
            if (rects_overlap(w[0], w[1], w[2], w[3], dx1, dy1, dx2, dy2)) rec_cur_.safe = false;
        }
    }
    // Pictures that stay 2, 3 or 4 vblanks (25 fps, slowdowns, intro text) get an in-between
    // picture shown for the vblank before the new one. It is where things were one vblank before
    // the new picture: back from it by 1/interval of the way (halfway for the usual 2), so every
    // new picture comes exactly one vblank later and the motion keeps its pace through slowdowns.
    // With m presents per vblank (high refresh rate screens) a 2-vblank picture gets 2m-1
    // in-between pictures, back by (2m-1)/2m ... 1/2m, and the new picture comes with the last
    // present of its second vblank (even steps, (m-1)/m vblank later); other intervals get m
    // pictures in the vblank before the new one.
    const bool usable = interval >= 2u && interval <= 4u && rec_prev_.safe && rec_cur_.safe && !rec_prev_.ops.empty() && !rec_cur_.ops.empty();
    if (usable) {
        struct Ref {
            const HrPrim* p;
            s32 ox, oy;
            float cx, cy; // Centre relative to the drawing offset
            bool used;
        };
        std::vector<Ref> prev;
        std::unordered_map<u64, std::vector<u32>> index;
        for (std::size_t o = 0; o < rec_prev_.ops.size(); ++o) {
            const HrOp& op = rec_prev_.ops[o];
            for (std::size_t i = 0; i < op.prims.size() && !op.fill; ++i) {
                Ref r{&op.prims[i], rec_prev_.offs[o][i][0], rec_prev_.offs[o][i][1], 0.0f, 0.0f, false};
                prim_centre(op.prims[i], r.cx, r.cy);
                r.cx -= static_cast<float>(r.ox);
                r.cy -= static_cast<float>(r.oy);
                index[interp_key(op.prims[i])].push_back(static_cast<u32>(prev.size()));
                prev.push_back(r);
            }
        }
        std::vector<HrOp> mid = rec_cur_.ops;
        // Each group of primitives with the same identity may move as a whole (a menu or the map
        // sliding in): the shift of its bounding box is the second guess besides "not moved", so
        // look-alike neighbours (the one-colour map triangles) are not taken for each other when
        // the group moves farther than they are apart.
        struct Box { float x1 = 1e9f, y1 = 1e9f, x2 = -1e9f, y2 = -1e9f; void add(float x, float y) { x1 = std::min(x1, x); y1 = std::min(y1, y); x2 = std::max(x2, x); y2 = std::max(y2, y); } };
        std::unordered_map<u64, std::array<Box, 2>> boxes; // [0] previous picture, [1] new picture
        for (const auto& kv : index) {
            Box& b = boxes[kv.first][0];
            for (u32 k : kv.second) b.add(prev[k].cx, prev[k].cy);
        }
        for (std::size_t o = 0; o < mid.size(); ++o) {
            for (std::size_t i = 0; i < mid[o].prims.size() && !mid[o].fill; ++i) {
                const u64 key = interp_key(mid[o].prims[i]);
                if (!index.count(key)) continue;
                float cx, cy;
                prim_centre(mid[o].prims[i], cx, cy);
                boxes[key][1].add(cx - static_cast<float>(rec_cur_.offs[o][i][0]), cy - static_cast<float>(rec_cur_.offs[o][i][1]));
            }
        }
        // Corners of the new picture that lie within a pixel of each other form one group and all
        // get the same in-between move: polygons sharing a corner (exactly, or one exact and one
        // rounded) stay joined, or a crack opens between them (a matched floor tile moving halfway
        // next to an unmatched one staying put)
        // x, y: first corner (for joining); mx, my / members: mean of all its corners, where they all
        // go in the in-between picture (one exact and one rounded copy of a corner would otherwise
        // stay apart and open a crack); dx, dy / n: summed halfway moves of matched polygons;
        // fdx, fdy / fn: moves of the unmatched polygons around it (filled later)
        struct Group {
            float x, y; u32 kind;
            float dx = 0.0f, dy = 0.0f; u32 n = 0;
            float mx = 0.0f, my = 0.0f; u32 members = 0;
            float fdx = 0.0f, fdy = 0.0f; u32 fn = 0;
        };
        std::vector<Group> groups;
        std::unordered_map<u64, std::vector<u32>> group_cells; // 1-px cell -> groups whose corner is in it
        std::vector<u32> corner_group;                         // Per corner of every polygon, in op order
        const auto cell_key = [](s32 cx, s32 cy) noexcept {
            return (static_cast<u64>(static_cast<u32>(cx)) << 32) | static_cast<u32>(cy);
        };
        for (std::size_t o = 0; o < mid.size(); ++o) {
            const HrOp& op = mid[o];
            for (std::size_t i = 0; i < op.prims.size() && !op.fill; ++i) {
                const HrPrim& q = op.prims[i];
                if (q.is_rect || q.line) continue;
                // Only polygons of one kind share corners (a one-colour map over a textured floor
                // must not take the floor's move, nor HUD text the move of the 3D floor behind it)
                const u32 kind = (q.textured ? 1u : 0u) | (q.semi ? 2u : 0u) | (q.rim ? 4u : 0u) | (q.flat && pgxp_ ? 8u : 0u);
                for (int v = 0; v < 3; ++v) {
                    const float x = vpos_x(q.v[v]) + static_cast<float>(rec_cur_.offs[o][i][0]);
                    const float y = vpos_y(q.v[v]) + static_cast<float>(rec_cur_.offs[o][i][1]);
                    const s32 cx = static_cast<s32>(std::floor(x)), cy = static_cast<s32>(std::floor(y));
                    u32 g = UINT32_MAX;
                    for (s32 ny = cy - 1; ny <= cy + 1 && g == UINT32_MAX; ++ny) {
                        for (s32 nx = cx - 1; nx <= cx + 1 && g == UINT32_MAX; ++nx) {
                            const auto it = group_cells.find(cell_key(nx, ny));
                            if (it == group_cells.end()) continue;
                            for (u32 k : it->second) {
                                if (groups[k].kind == kind && std::abs(groups[k].x - x) <= 1.0f && std::abs(groups[k].y - y) <= 1.0f) { g = k; break; }
                            }
                        }
                    }
                    if (g == UINT32_MAX) {
                        g = static_cast<u32>(groups.size());
                        groups.push_back(Group{x, y, kind});
                        group_cells[cell_key(cx, cy)].push_back(g);
                    }
                    groups[g].mx += x;
                    groups[g].my += y;
                    ++groups[g].members;
                    corner_group.push_back(g);
                }
            }
        }
        // Depth each corner goes to in the previous picture (NaN: none); moves below are the whole
        // way back to the previous picture, scaled per in-between picture at the end
        std::vector<float> corner_fz_to(corner_group.size(), std::numeric_limits<float>::quiet_NaN());
        u32 corner_pos = 0;        u32 total = 0, matched = 0;
        for (std::size_t o = 0; o < mid.size(); ++o) {
            HrOp& op = mid[o];
            for (std::size_t i = 0; i < op.prims.size() && !op.fill; ++i) {
                HrPrim& q = op.prims[i];
                ++total;
                const u32 c0 = corner_pos;
                if (!q.is_rect && !q.line) corner_pos += 3u;
                const u64 key = interp_key(q);
                const auto it = index.find(key);
                if (it == index.end()) continue;
                const s32 qox = rec_cur_.offs[o][i][0], qoy = rec_cur_.offs[o][i][1];
                float qcx, qcy;
                prim_centre(q, qcx, qcy);
                qcx -= static_cast<float>(qox);
                qcy -= static_cast<float>(qoy);
                const std::array<Box, 2>& bx = boxes[key];
                const float gx = (bx[1].x1 + bx[1].x2 - bx[0].x1 - bx[0].x2) * 0.5f;
                const float gy = (bx[1].y1 + bx[1].y2 - bx[0].y1 - bx[0].y2) * 0.5f;
                // Same primitive in the previous picture: the unused one with the same identity whose
                // corners best fit this one's, either where it was or moved with its group
                Ref* best = nullptr;
                float best_d = 0.0f;
                for (u32 k : it->second) {
                    Ref& r = prev[k];
                    if (r.used) continue;
                    float d = std::abs(r.cx - qcx) + std::abs(r.cy - qcy);
                    if (!q.is_rect) {
                        float d0 = 0.0f, d1 = 0.0f;
                        const float odx = static_cast<float>(qox - r.ox), ody = static_cast<float>(qoy - r.oy);
                        for (int v = 0; v < 3; ++v) {
                            const float ex = vpos_x(q.v[v]) - vpos_x(r.p->v[v]) - odx;
                            const float ey = vpos_y(q.v[v]) - vpos_y(r.p->v[v]) - ody;
                            d0 += std::abs(ex) + std::abs(ey);
                            d1 += std::abs(ex - gx) + std::abs(ey - gy);
                        }
                        d = std::min(d0, d1) / 3.0f;
                    }
                    if (!best || d < best_d) { best = &r; best_d = d; }
                }
                if (!best) continue;
                best->used = true;
                ++matched;
                // Sprites (text, gauges) stay where they are, and so do 2D polygons (menu bars, the
                // map): moving them halfway while the sprites drawn with them stay put opened black
                // gaps (a menu sliding in left its dark shadow sprites behind its moving bars)
                // Lines too: their band is one pixel thick, and moving its corners apart from each
                // other would fold it away
                if (q.is_rect || q.line || (q.flat && pgxp_)) continue;
                const HrPrim& a = *best->p;
                const float dx = static_cast<float>(qox - best->ox), dy = static_cast<float>(qoy - best->oy); // Into this frame's coordinates
                float ax[3], ay[3], mdx[3], mdy[3], maxd = 0.0f;
                for (int v = 0; v < 3; ++v) {
                    ax[v] = vpos_x(a.v[v]) + dx;
                    ay[v] = vpos_y(a.v[v]) + dy;
                    mdx[v] = vpos_x(q.v[v]) - ax[v];
                    mdy[v] = vpos_y(q.v[v]) - ay[v];
                    maxd = std::max({maxd, std::abs(mdx[v]), std::abs(mdy[v])});
                }
                if (maxd > 96.0f) continue; // Too far for the same polygon: probably another one
                // The corners of one polygon move together (turning or growing a little between two
                // pictures). Corners that go different ways belong to another polygon of the same
                // look (the one-colour map triangles): halfway would be a shard, so it stays put.
                {
                    const float mx = (mdx[0] + mdx[1] + mdx[2]) / 3.0f, my = (mdy[0] + mdy[1] + mdy[2]) / 3.0f;
                    float spread = 0.0f;
                    for (int v = 0; v < 3; ++v) spread = std::max({spread, std::abs(mdx[v] - mx), std::abs(mdy[v] - my)});
                    const float qx1 = std::min({vpos_x(q.v[0]), vpos_x(q.v[1]), vpos_x(q.v[2])});
                    const float qx2 = std::max({vpos_x(q.v[0]), vpos_x(q.v[1]), vpos_x(q.v[2])});
                    const float qy1 = std::min({vpos_y(q.v[0]), vpos_y(q.v[1]), vpos_y(q.v[2])});
                    const float qy2 = std::max({vpos_y(q.v[0]), vpos_y(q.v[1]), vpos_y(q.v[2])});
                    if (spread > 1.5f + 0.35f * std::max(qx2 - qx1, qy2 - qy1)) continue;
                }
                for (int v = 0; v < 3; ++v) {
                    GpuVertex& b = q.v[v];
                    Group& m = groups[corner_group[c0 + static_cast<u32>(v)]];
                    m.dx += ax[v] - vpos_x(b);
                    m.dy += ay[v] - vpos_y(b);
                    ++m.n;
                    if (a.v[v].exact && b.exact) corner_fz_to[c0 + static_cast<u32>(v)] = a.v[v].fz;
                }
            }
        }
        // Corners nobody moved take the mean move of the moved corners of the polygons around them
        // (every polygon sharing such a corner then puts it at the same place)
        corner_pos = 0;
        for (std::size_t o = 0; o < mid.size(); ++o) {
            const HrOp& op = mid[o];
            for (std::size_t i = 0; i < op.prims.size() && !op.fill; ++i) {
                if (op.prims[i].is_rect || op.prims[i].line) continue;
                float sx = 0.0f, sy = 0.0f;
                u32 found = 0;
                for (int v = 0; v < 3; ++v) {
                    const Group& g = groups[corner_group[corner_pos + static_cast<u32>(v)]];
                    if (g.n == 0) continue;
                    sx += g.dx / static_cast<float>(g.n);
                    sy += g.dy / static_cast<float>(g.n);
                    ++found;
                }
                if (found != 0 && found != 3) {
                    for (int v = 0; v < 3; ++v) {
                        Group& g = groups[corner_group[corner_pos + static_cast<u32>(v)]];
                        if (g.n != 0) continue;
                        g.fdx += sx / static_cast<float>(found);
                        g.fdy += sy / static_cast<float>(found);
                        ++g.fn;
                    }
                }
                corner_pos += 3u;
            }
        }
        // Every corner of a group with a move goes to the group's mean position plus that move
        // (scaled by how far back the picture is); a polygon with no such corner stays where it is
        struct CornerMove { float bx = 0.0f, by = 0.0f, dx = 0.0f, dy = 0.0f; bool moved = false; };
        std::vector<CornerMove> moves(corner_group.size());
        corner_pos = 0;
        for (std::size_t o = 0; o < mid.size(); ++o) {
            const HrOp& op = mid[o];
            for (std::size_t i = 0; i < op.prims.size() && !op.fill; ++i) {
                if (op.prims[i].is_rect || op.prims[i].line) continue;
                const s32 ox = rec_cur_.offs[o][i][0], oy = rec_cur_.offs[o][i][1];
                for (int v = 0; v < 3; ++v) {
                    const Group& g = groups[corner_group[corner_pos + static_cast<u32>(v)]];
                    CornerMove& c = moves[corner_pos + static_cast<u32>(v)];
                    if (g.n != 0)       { c.dx = g.dx / static_cast<float>(g.n);  c.dy = g.dy / static_cast<float>(g.n); }
                    else if (g.fn != 0) { c.dx = g.fdx / static_cast<float>(g.fn); c.dy = g.fdy / static_cast<float>(g.fn); }
                    else continue;
                    c.bx = g.mx / static_cast<float>(g.members) - static_cast<float>(ox);
                    c.by = g.my / static_cast<float>(g.members) - static_cast<float>(oy);
                    c.moved = true;
                }
                corner_pos += 3u;
            }
        }
        const auto build = [&](float back) {
            std::vector<HrOp> ops = mid;
            u32 cp = 0;
            for (HrOp& op : ops) {
                for (std::size_t i = 0; i < op.prims.size() && !op.fill; ++i) {
                    HrPrim& q = op.prims[i];
                    if (q.is_rect || q.line) continue;
                    for (int v = 0; v < 3; ++v, ++cp) {
                        GpuVertex& b = q.v[v];
                        const float fz_to = corner_fz_to[cp];
                        if (!std::isnan(fz_to)) b.fz = b.fz + (fz_to - b.fz) * back;
                        const CornerMove& c = moves[cp];
                        if (!c.moved) continue;
                        const float x = c.bx + c.dx * back, y = c.by + c.dy * back;
                        if (!b.exact) b.fz = 0.0f;
                        b.exact = true;
                        b.fx = x;
                        b.fy = y;
                        b.x = static_cast<s32>(std::floor(x));
                        b.y = static_cast<s32>(std::floor(y));
                    }
                }
            }
            return ops;
        };
        // Too little found again: a scene change, shown as it is
        if (total > 0 && matched * 2 >= total) {
            const u32 m = presents_per_vb_;
            const u32 count = std::min(interval == 2u ? 2u * m - 1u : m, HrBackend::MAX_ALT);
            u32 made = 0;
            for (u32 k = 0; k < count; ++k) {
                const float back = interval == 2u ? 1.0f - static_cast<float>(k + 1u) / static_cast<float>(2u * m)
                                                  : (1.0f - static_cast<float>(k) / static_cast<float>(m)) / static_cast<float>(interval);
                if (!hr_->render_alternate(build(back), vram_.data(), k)) break;
                ++made;
            }
            if (made > 0) {
                alt_count_ = made;
                alt_vb_    = vb_count_; // Shown from the next presented vblank on, then the new picture
                ++interp_count_;
            } else {
                ++interp_skipped_;
            }
        } else {
            ++interp_skipped_;
        }
    } else if (!rec_cur_.ops.empty()) {
        ++interp_skipped_;
    }
    rec_prev_ = std::move(rec_cur_);
    rec_cur_  = RecFrame{};
}

bool PsxGpu::dump_interpolated_ppm(const std::filesystem::path& path) {
    if (!hr_ || hr_scale_ <= 1u) return false;
    const std::vector<u32>* pic = hr_->alt_picture(std::min(alt_slot_now(), alt_count_ > 0u ? alt_count_ - 1u : 0u));
    const u32 s = hr_scale_, hw = VRAM_WIDTH * s, hh = VRAM_HEIGHT * s;
    if (!pic || pic->size() != static_cast<std::size_t>(hw) * hh) return false;
    std::ofstream out(path, std::ios::binary);
    if (!out) return false;
    const u32 w = disp_width_, h = disp_height_, sx = disp_vram_x_, sy = disp_vram_y_;
    out << "P6\n" << (w * s) << " " << (h * s) << "\n255\n";
    std::vector<u8> row(w * s * 3u);
    for (u32 y = 0; y < h * s; ++y) {
        for (u32 x = 0; x < w * s; ++x) {
            const u32 px = (*pic)[static_cast<std::size_t>((sy * s + y) % hh) * hw + (sx * s + x) % hw];
            row[x * 3u + 0] = static_cast<u8>(px & 0xFFu);
            row[x * 3u + 1] = static_cast<u8>((px >> 8) & 0xFFu);
            row[x * 3u + 2] = static_cast<u8>((px >> 16) & 0xFFu);
        }
        out.write(reinterpret_cast<const char*>(row.data()), static_cast<std::streamsize>(row.size()));
    }
    return out.good();
}

} // namespace vsport

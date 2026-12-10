#include "vsport/analog_walk.hpp"

#include "vsport/free_camera.hpp"
#include "vsport/runtime.hpp"

#include <cmath>

namespace vsport {

namespace {
// Move function: addiu sp,sp,-32 / lui v0,hi / addiu v0,v0,lo (actor table) / sll a0,a0,2 /
// addu a0,a0,v0 / sw ra,24(sp) / sw s1,20(sp) / sw s0,16(sp)
constexpr u32 FN0 = 0x27BDFFE0u, FN_LUI = 0x3C020000u, FN_ADDIU = 0x24420000u, FN3 = 0x00042080u,
              FN4 = 0x00822021u, FN5 = 0xAFBF0018u, FN6 = 0xAFB10014u, FN7 = 0xAFB00010u;
// Player walk call: sb zero,6143(s0) / addu a0,s5,zero / addiu a1,sp,16 / jal move / addu a2,zero,zero
constexpr u32 CALL0 = 0xA20017FFu, CALL1 = 0x02A02021u, CALL2 = 0x27A50010u, CALL4 = 0x00003021u;
constexpr u32 SEARCH_FROM = 0x80090000u, SEARCH_TO = 0x800C0000u; // In BATTLE.PRG (EU call 0x800A65E8)
constexpr double PI = 3.14159265358979323846;

bool is_move_fn(PsxRuntime& rt, u32 a) {
    return rt.read32(a) == FN0 && (rt.read32(a + 4u) & 0xFFFF0000u) == FN_LUI && (rt.read32(a + 8u) & 0xFFFF0000u) == FN_ADDIU &&
           rt.read32(a + 12u) == FN3 && rt.read32(a + 16u) == FN4 && rt.read32(a + 20u) == FN5 && rt.read32(a + 24u) == FN6 &&
           rt.read32(a + 28u) == FN7;
}

// Target of the jal at a, or 0
u32 jal_target(u32 word, u32 a) {
    if ((word >> 26) != 3u) return 0;
    return (a & 0xF0000000u) | ((word & 0x03FFFFFFu) << 2);
}

// Move function the player walk call at a calls, or 0
u32 call_at(PsxRuntime& rt, u32 a) {
    if (rt.read32(a) != CALL0 || rt.read32(a + 4u) != CALL1 || rt.read32(a + 8u) != CALL2 || rt.read32(a + 16u) != CALL4) return 0;
    const u32 fn = jal_target(rt.read32(a + 12u), a + 12u);
    return fn != 0 && is_move_fn(rt, fn) ? fn : 0;
}
} // namespace

void AnalogWalk::update(PsxRuntime& rt, FreeCamera& cam, bool enabled, float stick_x, float stick_y) {
    ++vb_;
    if (!enabled) {
        if (move_fn_ != 0) rt.set_entry_hook(PsxRuntime::HOOK_ANALOG_WALK, 0, nullptr);
        move_fn_ = call_ = 0;
        active_ = false;
        return;
    }
    if (move_fn_ != 0 && call_at(rt, call_) != move_fn_) {
        rt.set_entry_hook(PsxRuntime::HOOK_ANALOG_WALK, 0, nullptr); // Another engine was loaded over it
        move_fn_ = call_ = 0;
    }
    if (move_fn_ == 0) {
        active_ = false;
        if (search_wait_ > 0) { --search_wait_; return; }
        search_wait_ = 30; // Twice a second until the field engine is there
        for (u32 a = SEARCH_FROM; a < SEARCH_TO; a += 4u) {
            if (rt.read32(a) != CALL0) continue;
            const u32 fn = call_at(rt, a);
            if (fn == 0) continue;
            call_    = a;
            move_fn_ = fn;
            const u32 lui = rt.read32(fn + 4u), addiu = rt.read32(fn + 8u);
            table_ = ((lui & 0xFFFFu) << 16) + static_cast<u32>(static_cast<s32>(static_cast<s16>(addiu & 0xFFFFu)));
            const u32 ret = a + 20u; // After the jal and its delay slot
            rt.set_entry_hook(PsxRuntime::HOOK_ANALOG_WALK, fn, [this, &rt, ret](CpuContext& ctx) {
                if (!active_ || ctx.get_reg(reg::RA) != ret) return;
                const u32 actor = ctx.get_reg(reg::A0), vec = ctx.get_reg(reg::A1);
                if (actor > 63u || rt.read32(table_ + actor * 4u) != rt.read32(table_)) return; // Ashley only
                if ((vec >> 24) != 0x80u && (vec >> 24) != 0x00u) return;
                const double x = static_cast<s16>(rt.read16(vec)), z = static_cast<s16>(rt.read16(vec + 4u));
                const double len = std::sqrt(x * x + z * z);
                if (len < 1.0) return; // Standing
                const double a = static_cast<double>(angle_) * (2.0 * PI / 4096.0);
                rt.write16(vec, static_cast<u16>(static_cast<s16>(std::lround(-std::sin(a) * len))));
                rt.write16(vec + 4u, static_cast<u16>(static_cast<s16>(std::lround(-std::cos(a) * len))));
                last_step_vb_ = vb_;
                ++steps_;
            });
            break;
        }
        if (move_fn_ == 0) return;
    }

    // Stick angle, clockwise from up, added to where the camera looks
    FreeCamera::View view;
    const bool pushed = stick_x * stick_x + stick_y * stick_y >= PUSH * PUSH;
    active_ = pushed && cam.field_view(rt, view);
    if (!active_) return;
    const s32 stick = static_cast<s32>(std::lround(std::atan2(static_cast<double>(stick_x), static_cast<double>(-stick_y)) * (4096.0 / (2.0 * PI))));
    angle_ = (view.yaw + stick) & 0xFFF;
    // Walking: she faces her step (the game's own turn toward the nearest of 8 directions is
    // stopped; it starts again on every step, so this is done every vblank)
    if (vb_ - last_step_vb_ <= 2u) {
        const u32 ashley = rt.read32(table_);
        if ((ashley >> 24) == 0x80u) {
            rt.write16(ashley + 0x26u, static_cast<u16>(angle_));
            rt.write16(ashley + 0x3Eu, 0);
            rt.write16(ashley + 0x18u, 0);
        }
    }
}

} // namespace vsport

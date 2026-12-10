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
// Earlier in the same function, the step vector made from the walking angle goes through the
// wall / slope check: addu a0,s0,zero / addiu a1,sp,16 / addiu a2,sp,32 / lh a3,6(s6) /
// lui v0,0x800F / jal check / sw zero,imm(v0)  (EU 0x800A59A0, check 0x800A76B4)
constexpr u32 CHK0 = 0x02002021u, CHK1 = 0x27A50010u, CHK2 = 0x27A60020u, CHK3 = 0x86C70006u, CHK4 = 0x3C02800Fu, CHK6 = 0xAC400000u;
constexpr u32 CHK_BEFORE = 0x2000u; // How far before the move call it is looked for
// Before that, the same angle turns her: addu a0,s0,zero / addu a1,s4,zero (the angle) / jal face /
// addu a2,s6,zero (EU 0x800A5838, face 0x800A6658, which starts addiu sp,sp,-24 / sw s0,16(sp) /
// addu s0,a0,zero / addu v1,a1,zero)
constexpr u32 FACE0 = 0x02002021u, FACE1 = 0x02802821u, FACE3 = 0x02C03021u;
constexpr u32 FACE_FN0 = 0x27BDFFE8u, FACE_FN1 = 0xAFB00010u, FACE_FN2 = 0x00808021u, FACE_FN3 = 0x00A01821u;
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

// Wall check function the call at a calls, or 0
u32 check_at(PsxRuntime& rt, u32 a) {
    if (rt.read32(a) != CHK0 || rt.read32(a + 4u) != CHK1 || rt.read32(a + 8u) != CHK2 || rt.read32(a + 12u) != CHK3 ||
        rt.read32(a + 16u) != CHK4 || (rt.read32(a + 24u) & 0xFFFF0000u) != CHK6) return 0;
    return jal_target(rt.read32(a + 20u), a + 20u);
}

// Facing function the call at a calls, or 0
u32 face_at(PsxRuntime& rt, u32 a) {
    if (rt.read32(a) != FACE0 || rt.read32(a + 4u) != FACE1 || rt.read32(a + 12u) != FACE3) return 0;
    const u32 fn = jal_target(rt.read32(a + 8u), a + 8u);
    if (fn == 0 || rt.read32(fn) != FACE_FN0 || rt.read32(fn + 4u) != FACE_FN1 || rt.read32(fn + 8u) != FACE_FN2 ||
        rt.read32(fn + 12u) != FACE_FN3) return 0;
    return fn;
}
} // namespace

u32 AnalogWalk::ashley(PsxRuntime& rt) const {
    if (move_fn_ == 0) return 0;
    const u32 a = rt.read32(table_);
    return (a >> 24) == 0x80u ? a : 0u;
}

void AnalogWalk::update(PsxRuntime& rt, FreeCamera& cam, bool enabled, float stick_x, float stick_y) {
    ++vb_;
    if (!enabled) {
        if (move_fn_ != 0) {
            rt.set_entry_hook(PsxRuntime::HOOK_ANALOG_WALK, 0, nullptr);
            rt.set_entry_hook(PsxRuntime::HOOK_ANALOG_FACE, 0, nullptr);
        }
        move_fn_ = call_ = face_fn_ = 0;
        face_hold_ = false;
        active_ = false;
        return;
    }
    if (move_fn_ != 0 && (call_at(rt, call_) != move_fn_ || check_at(rt, check_call_) != check_fn_ ||
                          (face_fn_ != 0 && face_at(rt, face_call_) != face_fn_))) {
        rt.set_entry_hook(PsxRuntime::HOOK_ANALOG_WALK, 0, nullptr); // Another engine was loaded over it
        rt.set_entry_hook(PsxRuntime::HOOK_ANALOG_FACE, 0, nullptr);
        move_fn_ = call_ = face_fn_ = 0;
        face_hold_ = false;
    }
    if (move_fn_ == 0) {
        active_ = false;
        if (search_wait_ > 0) { --search_wait_; return; }
        search_wait_ = 30; // Twice a second until the field engine is there
        for (u32 a = SEARCH_FROM; a < SEARCH_TO; a += 4u) {
            if (rt.read32(a) != CALL0) continue;
            const u32 fn = call_at(rt, a);
            if (fn == 0) continue;
            u32 chk_call = 0, chk_fn = 0;
            for (u32 c = a - CHK_BEFORE; c < a && chk_fn == 0; c += 4u) {
                chk_fn = check_at(rt, c);
                if (chk_fn != 0) chk_call = c;
            }
            if (chk_fn == 0) continue;
            call_       = a;
            move_fn_    = fn;
            check_call_ = chk_call;
            check_fn_   = chk_fn;
            const u32 lui = rt.read32(fn + 4u), addiu = rt.read32(fn + 8u);
            table_ = ((lui & 0xFFFFu) << 16) + static_cast<u32>(static_cast<s32>(static_cast<s16>(addiu & 0xFFFFu)));
            // The step is turned before the wall check (a0 = the actor, a1 = the vector), so the
            // check slides or stops it along walls in its own direction; turning it after the
            // check (at the move call) let Ashley walk into walls
            const u32 ret = chk_call + 28u; // After the jal and its delay slot
            rt.set_entry_hook(PsxRuntime::HOOK_ANALOG_WALK, chk_fn, [this, &rt, ret](CpuContext& ctx) {
                if (ctx.get_reg(reg::RA) != ret) return;
                const u32 actor = ctx.get_reg(reg::A0), vec = ctx.get_reg(reg::A1);
                if (actor != rt.read32(table_)) return; // Ashley only
                if (!active_) { face_hold_ = false; return; } // A step without the stick: the D-pad leads again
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
            // Her facing: the game turns her toward the walking angle (a1) at its own pace; with
            // the stick's angle there she turns smoothly to her step instead of to the nearest
            // of 8 directions (without this function the facing is set every vblank below)
            face_fn_ = 0;
            for (u32 c = chk_call - CHK_BEFORE; c < chk_call && face_fn_ == 0; c += 4u) {
                face_fn_ = face_at(rt, c);
                if (face_fn_ != 0) face_call_ = c;
            }
            if (face_fn_ != 0) {
                const u32 face_ret = face_call_ + 16u;
                rt.set_entry_hook(PsxRuntime::HOOK_ANALOG_FACE, face_fn_, [this, &rt, face_ret](CpuContext& ctx) {
                    if (!(active_ || face_hold_) || ctx.get_reg(reg::RA) != face_ret || ctx.get_reg(reg::A0) != rt.read32(table_)) return;
                    ctx.set_reg(reg::A1, static_cast<u32>(angle_));
                });
            }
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
    face_hold_ = true; // After the stick is let go she keeps facing this way (the game would turn her to the last D-pad way)
    // Without the facing hook: she is turned to her step every vblank (the game's own turn toward
    // the nearest of 8 directions is stopped; it starts again on every step)
    if (face_fn_ == 0 && vb_ - last_step_vb_ <= 2u) {
        const u32 ashley = rt.read32(table_);
        if ((ashley >> 24) == 0x80u) {
            rt.write16(ashley + 0x26u, static_cast<u16>(angle_));
            rt.write16(ashley + 0x3Eu, 0);
            rt.write16(ashley + 0x18u, 0);
        }
    }
}

} // namespace vsport

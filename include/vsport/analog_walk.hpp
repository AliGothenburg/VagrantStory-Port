#pragma once

#include "vsport/types.hpp"

namespace vsport {

class PsxRuntime;
class FreeCamera;

// Analog walking: Vagrant Story reads the digital pad only, so Ashley walks in 8 directions.
// With the left stick pushed (it also presses the nearest D-pad direction, so the game walks),
// her step is turned to the stick's exact angle and she faces that way.
//
// In the field engine (BATTLE/BATTLE.PRG) the player's walk calls the function that moves an
// actor by a vector (a0 = actor number, a1 = pointer to s16 x, y, z), EU 0x800AA690, from one
// place (EU 0x800A65F4). The function is found by its first instructions, the call by the
// instructions around it; an entry hook (PsxRuntime::set_entry_hook) turns the vector when the
// call comes from there, keeping its length (walking speed). World direction of an angle a
// (4096 = full turn, the camera's yaw is "up" on the stick): x = -sin(a), z = -cos(a).
// The actor's facing is at +0x26 of its struct; its turn in progress at +0x3E (left) / +0x18
// (frames). The actor table's address comes from the function's lui / addiu.
class AnalogWalk {
public:
    // Every vblank. stick_x / stick_y: raw left stick in [-1, 1], +y down.
    void update(PsxRuntime& rt, FreeCamera& cam, bool enabled, float stick_x, float stick_y);
    [[nodiscard]] bool hooked() const noexcept { return move_fn_ != 0; }
    [[nodiscard]] u64 steps_turned() const noexcept { return steps_; }

    static constexpr float PUSH = 0.5f; // As far as the stick must go (the game walks from there)

private:
    u32 move_fn_ = 0;  // Hooked move function
    u32 call_ = 0;     // First word of the player's walk call pattern
    u32 table_ = 0;    // Actor pointer table
    u32 search_wait_ = 0;
    bool active_ = false;
    s32 angle_ = 0;    // World angle while active
    u32 last_step_vb_ = 0, vb_ = 0;
    u64 steps_ = 0;
};

} // namespace vsport

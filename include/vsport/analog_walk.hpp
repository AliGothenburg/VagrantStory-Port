#pragma once

#include "vsport/types.hpp"

namespace vsport {

class PsxRuntime;
class FreeCamera;

// Analog walking: Vagrant Story reads the digital pad only, so Ashley walks in 8 directions.
// With the left stick pushed (it also presses the nearest D-pad direction, so the game walks),
// her step is turned to the stick's exact angle and she faces that way.
//
// In the field engine (BATTLE/BATTLE.PRG) the player's walk makes a step vector (s16 x, y, z on
// the stack) from the walking angle, passes it through the wall / slope check (EU 0x800A76B4,
// called at 0x800A59B4 with a0 = Ashley's struct, a1 = the vector), then calls the function that
// moves an actor by it (EU 0x800AA690, at 0x800A65F4). The move call (found by its instructions,
// with the move function's own first instructions) identifies the engine and gives the actor
// table; an entry hook (PsxRuntime::set_entry_hook) on the wall check turns the vector to the
// stick's angle, keeping its length (walking speed), so walls still stop or slide her.
// World direction of an angle a (4096 = full turn, the camera's yaw is "up" on the stick):
// x = -sin(a), z = -cos(a).
// The actor's facing is at +0x26 of its struct; its turn in progress at +0x3E (left) / +0x18
// (frames). The actor table's address comes from the function's lui / addiu.
class AnalogWalk {
public:
    // Every vblank. stick_x / stick_y: raw left stick in [-1, 1], +y down.
    void update(PsxRuntime& rt, FreeCamera& cam, bool enabled, float stick_x, float stick_y);
    [[nodiscard]] bool hooked() const noexcept { return move_fn_ != 0; }
    [[nodiscard]] u64 steps_turned() const noexcept { return steps_; }
    // Ashley's actor struct (the first in the actor table), 0 when the field engine is not found
    [[nodiscard]] u32 ashley(PsxRuntime& rt) const;

    static constexpr float PUSH = 0.5f; // As far as the stick must go (the game walks from there)

private:
    u32 move_fn_ = 0;  // Hooked move function
    u32 call_ = 0;     // First word of the player's walk call pattern
    u32 check_call_ = 0, check_fn_ = 0; // Wall check call before it, and the hooked check function
    u32 face_call_ = 0, face_fn_ = 0;   // Facing call before that, and the hooked facing function (0: none)
    u32 table_ = 0;    // Actor pointer table
    u32 search_wait_ = 0;
    bool active_ = false;
    bool face_hold_ = false; // The last stick angle still sets her facing (until a D-pad step)
    s32 angle_ = 0;    // World angle while active
    u32 last_step_vb_ = 0, vb_ = 0;
    u64 steps_ = 0;
};

} // namespace vsport

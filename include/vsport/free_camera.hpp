#pragma once

#include "vsport/types.hpp"

namespace vsport {

class PsxRuntime;

// Right-stick camera for Vagrant Story: turns the field camera freely instead of the game's
// 45 degree L1/R1 steps, and tilts it up and down.
//
// The game keeps its field camera in a struct of BATTLE/BATTLE.PRG, the field and battle engine
// (found by comparing RAM before and after L1/R1 presses; seen at 0x800F19D0 and at 0x800F19C8,
// so the address is read from the engine's own code):
//   +0x00 s32 yaw (4096 = full turn)     +0x14 s32 yaw the L1/R1 turn is heading for
//   +0x04 s32 pitch (about -384)         +0x1C s32 1 while the field camera is in use
//   +0x08 s32 distance                   +0x2C     pointer, 0 outside the field (title, ...)
// Nothing is written unless that engine is loaded (its camera code is found) and the field
// camera is active, and only while the stick is pushed.
//
// The engine also keeps a byte that is 1 while a cutscene runs or a full-screen menu (items,
// equipment, status...) is open, and 0 in normal play (0x800EB9A7 EU, 0x800EB9AF US). The camera
// struct stays "active" then, so that byte is what keeps the stick from turning a camera nobody
// sees. Its address is read from the engine's two small setter functions that write it.
class FreeCamera {
public:
    // Range of the tilt (the game's own value is -384; less negative = flatter view)
    static constexpr s32 PITCH_MIN = -704;
    static constexpr s32 PITCH_MAX = -160;

    // stick_x / stick_y in [-1, 1] after the dead zone, +x right, +y down. fps: 50 or 60.
    // Returns true when it moved the camera.
    bool apply(PsxRuntime& rt, float stick_x, float stick_y, u32 fps);

    // Why the last apply() did or did not move the camera (for the game log)
    enum class Status : u8 { Idle, Moved, OtherProgram, NotField, Scene, AtLimit };
    [[nodiscard]] Status status() const noexcept { return status_; }
    [[nodiscard]] static const char* status_text(Status s) noexcept;

    // True while the field / battle engine (BATTLE.PRG) that owns the camera struct is loaded;
    // camera() is then the struct's address
    [[nodiscard]] bool supported(PsxRuntime& rt);
    [[nodiscard]] u32 camera() const noexcept { return camera_; }
    // Address of the cutscene / full-screen menu byte, 0 when the engine code holding it was not found
    [[nodiscard]] u32 scene_flag(PsxRuntime& rt);
    // A cutscene (not a menu): the scene byte is 1 and the byte two before it is 0. In the
    // full-screen menus seen so far (equipment) that byte is 4; in cutscenes it stayed 0.
    [[nodiscard]] bool in_cutscene(PsxRuntime& rt);
    // Photo mode: the field camera's view, read when the field camera is in use (as apply()
    // needs) and written back as it is, every vblank after the frozen moment is loaded again
    struct View { s32 yaw = 0, pitch = 0; };
    [[nodiscard]] bool field_view(PsxRuntime& rt, View& out);
    void set_view(PsxRuntime& rt, const View& v);
    // Struct fields the last apply() checked (for the game log when the camera is not used)
    [[nodiscard]] u32 last_active() const noexcept { return last_active_; }
    [[nodiscard]] u32 last_ptr() const noexcept { return last_ptr_; }
    [[nodiscard]] s32 last_dist() const noexcept { return last_dist_; }

    // Raw stick value -> [-1, 1] with a dead zone, linear past it
    [[nodiscard]] static float shape(float raw, float dead_zone) noexcept;

private:
    bool field_ok(PsxRuntime& rt); // Field camera in use and no cutscene / full-screen menu (sets status_)
    u32 sig_addr_ = 0; // Where the engine's camera code was last found
    u32 camera_ = 0;   // Camera struct address read from that code
    u32 scene_sig_ = 0; // Where the setter functions of the scene byte were last found
    u32 last_active_ = 0, last_ptr_ = 0;
    s32 last_dist_ = 0;
    Status status_ = Status::Idle;
};

} // namespace vsport

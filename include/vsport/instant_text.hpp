#pragma once

#include "vsport/types.hpp"

namespace vsport {

class PsxRuntime;

// "Show dialogue text at once" for Vagrant Story. The game writes speech bubble / message window
// text one character per game frame: the window struct keeps the number of characters shown at
// +0x0C (u16), and its draw function (BATTLE.PRG, 0x800C7228 in the European release) adds one to
// it each frame and draws that many characters (found with a write watch on the counter). When that
// function is entered with a window whose text is still appearing (count > 0), the count is raised
// past the end of any text, so the whole text is there at once; the game still waits for the
// button press as before.
//
// The function is found by its first instructions near that address (the engine there changes:
// title, ending), and only then hooked (PsxRuntime::set_entry_hook).
class InstantText {
public:
    // Call once per vblank (cheap): (re)attaches the hook while the function is loaded
    void update(PsxRuntime& rt, bool enabled);
    [[nodiscard]] u32 hooked_at() const noexcept { return hooked_; } // 0 = not hooked

    static constexpr u16 COUNT_PAST_ANY_TEXT = 0x200;

private:
    u32 hooked_ = 0;
};

} // namespace vsport

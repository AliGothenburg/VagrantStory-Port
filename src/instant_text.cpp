#include "vsport/instant_text.hpp"

#include "vsport/runtime.hpp"

namespace vsport {

namespace {
// Window draw function: addiu sp,sp,-104 / sw s2,72(sp) / addu s2,a0,zero ... lhu s6,12(s2) at +0x58
constexpr u32 SIG0 = 0x27BDFF98u, SIG1 = 0xAFB20048u, SIG2 = 0x00809021u, SIG_COUNT = 0x9656000Cu;
constexpr u32 SEARCH_FROM = 0x800C6800u, SEARCH_TO = 0x800C7C00u; // EU 0x800C7228; other releases shift a little

bool is_window_draw(PsxRuntime& rt, u32 a) {
    return rt.read32(a) == SIG0 && rt.read32(a + 4u) == SIG1 && rt.read32(a + 8u) == SIG2 && rt.read32(a + 0x58u) == SIG_COUNT;
}
} // namespace

void InstantText::update(PsxRuntime& rt, bool enabled) {
    if (!enabled) {
        if (hooked_ != 0) rt.set_entry_hook(PsxRuntime::HOOK_INSTANT_TEXT, 0, nullptr);
        hooked_ = 0;
        return;
    }
    if (hooked_ != 0 && is_window_draw(rt, hooked_)) return; // Still there
    if (hooked_ != 0) {
        rt.set_entry_hook(PsxRuntime::HOOK_INSTANT_TEXT, 0, nullptr); // Another engine was loaded over it
        hooked_ = 0;
    }
    for (u32 a = SEARCH_FROM; a < SEARCH_TO; a += 4u) {
        if (!is_window_draw(rt, a)) continue;
        hooked_ = a;
        rt.set_entry_hook(PsxRuntime::HOOK_INSTANT_TEXT, a, [&rt](CpuContext& ctx) {
            const u32 window = ctx.get_reg(reg::A0);
            if ((window & 0x1FFFFFu) + 0x10u >= 0x200000u || (window >> 24) != 0x80u) return;
            const u32 count = rt.read16(window + 0x0Cu);
            if (count > 0u && count < COUNT_PAST_ANY_TEXT) rt.write16(window + 0x0Cu, COUNT_PAST_ANY_TEXT);
        });
        return;
    }
}

} // namespace vsport

#include "harness.h"

#include "base/base.h"
#include "poyo/state.h"

TEST(state_layout_and_xer) {
    poyo::State s{};
    poyo::SetXer(s, 0xE000FF7Fu);
    CHECK_EQ(s.xerCa, 1u);
    CHECK_EQ(s.xerSoOv, poyo::kXerSo | poyo::kXerOv);
    CHECK_EQ(poyo::GetXer(s), 0xE000FF7Fu);
    CHECK_EQ(poyo::Bswap32(0x11223344u), 0x44332211u);
}

#include "mem/test_window.h"

TEST(test_window_bus_roundtrip) {
    poyo::TestWindow w;
    poyo::BusWrite32(w.bus(), 0x80001234u, 0xDEADBEEFu);
    CHECK_EQ(poyo::BusRead32(w.bus(), 0x80001234u), 0xDEADBEEFu);
    CHECK_EQ(poyo::BusRead32(w.bus(), 0xC0001234u), 0xDEADBEEFu);  // uncached view, same bytes
    CHECK_EQ(w.bus().Dirty()[0x1234u >> 6], 1u);
    poyo::BusWrite64(w.bus(), 0x90000000u, 0x0102030405060708ull);
    CHECK_EQ(poyo::BusRead8(w.bus(), 0x90000000u), 1u);
    CHECK_EQ(poyo::BusRead16(w.bus(), 0x90000006u), 0x0708u);
}

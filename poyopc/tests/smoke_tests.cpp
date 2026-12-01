#include "harness.h"

#include "base/base.h"
#include "poyopc/state.h"

TEST(state_layout_and_xer) {
    poyopc::State s{};
    poyopc::SetXer(s, 0xE000FF7Fu);
    CHECK_EQ(s.xerCa, 1u);
    CHECK_EQ(s.xerSoOv, poyopc::kXerSo | poyopc::kXerOv);
    CHECK_EQ(poyopc::GetXer(s), 0xE000FF7Fu);
    CHECK_EQ(poyopc::Bswap32(0x11223344u), 0x44332211u);
}

#include "mem/test_window.h"

TEST(test_window_bus_roundtrip) {
    poyopc::TestWindow w;
    poyopc::BusWrite32(w.bus(), 0x80001234u, 0xDEADBEEFu);
    CHECK_EQ(poyopc::BusRead32(w.bus(), 0x80001234u), 0xDEADBEEFu);
    CHECK_EQ(poyopc::BusRead32(w.bus(), 0xC0001234u), 0xDEADBEEFu);  // uncached view, same bytes
    CHECK_EQ(w.bus().Dirty()[0x1234u >> 6], 1u);
    poyopc::BusWrite64(w.bus(), 0x90000000u, 0x0102030405060708ull);
    CHECK_EQ(poyopc::BusRead8(w.bus(), 0x90000000u), 1u);
    CHECK_EQ(poyopc::BusRead16(w.bus(), 0x90000006u), 0x0708u);
}

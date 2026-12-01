#include "ir/helpers.h"

#include "isa/fp.h"

namespace poyopc::ir {
namespace {

uint64_t Timebase(const Bus& bus) noexcept { return bus.timebase ? bus.timebase(bus.user) : 0; }

uint64_t HMfTbl(State&, const Bus& bus, uint32_t, uint64_t, uint64_t, uint64_t) noexcept {
    return static_cast<uint32_t>(Timebase(bus));
}
uint64_t HMfTbu(State&, const Bus& bus, uint32_t, uint64_t, uint64_t, uint64_t) noexcept {
    return static_cast<uint32_t>(Timebase(bus) >> 32);
}
uint64_t HMfSpr(State& s, const Bus&, uint32_t n, uint64_t, uint64_t, uint64_t) noexcept { return s.spr[n & 1023]; }
uint64_t HMtSpr(State& s, const Bus&, uint32_t n, uint64_t a, uint64_t, uint64_t) noexcept {
    s.spr[n & 1023] = static_cast<uint32_t>(a);
    return 0;
}

uint64_t HMfTb(State& s, const Bus& bus, uint32_t n, uint64_t, uint64_t, uint64_t) noexcept {
    const uint64_t tb = Timebase(bus);
    s.spr[spr::kTbl] = static_cast<uint32_t>(tb);
    s.spr[spr::kTbu] = static_cast<uint32_t>(tb >> 32);
    return s.spr[n == spr::kTbu ? spr::kTbu : spr::kTbl];
}
double D(uint64_t bits) noexcept { return BitCast<double>(bits); }
uint64_t HFResFpscr(State&, const Bus&, uint32_t, uint64_t b, uint64_t fpscr, uint64_t) noexcept {
    return isa::FResFpscr(D(b), static_cast<uint32_t>(fpscr));
}
uint64_t HFRsqrteFpscr(State&, const Bus&, uint32_t, uint64_t b, uint64_t fpscr, uint64_t) noexcept {
    return isa::FRsqrteFpscr(D(b), static_cast<uint32_t>(fpscr));
}
uint64_t HPsResFpscr(State&, const Bus&, uint32_t, uint64_t b0, uint64_t b1, uint64_t fpscr) noexcept {
    return isa::PsResFpscr(isa::Pair{D(b0), D(b1)}, static_cast<uint32_t>(fpscr));
}
uint64_t HPsRsqrteFpscr(State&, const Bus&, uint32_t, uint64_t b0, uint64_t b1, uint64_t fpscr) noexcept {
    return isa::PsRsqrteFpscr(isa::Pair{D(b0), D(b1)}, static_cast<uint32_t>(fpscr));
}

// The time base changes between reads, so MfTb* are side effects (never merged or dropped by passes).
const HelperInfo kHelpers[] = {
    {"MfTbl", &HMfTbl, Type::I32, 0, {Type::None, Type::None, Type::None}, kFlagSideEffect},
    {"MfTbu", &HMfTbu, Type::I32, 0, {Type::None, Type::None, Type::None}, kFlagSideEffect},
    {"MfSpr", &HMfSpr, Type::I32, 0, {Type::None, Type::None, Type::None}, kFlagSideEffect},
    {"MtSpr", &HMtSpr, Type::None, 1, {Type::I32, Type::None, Type::None}, kFlagSideEffect},
    {"MfTb", &HMfTb, Type::I32, 0, {Type::None, Type::None, Type::None}, kFlagSideEffect},
    // Pure functions of their arguments: no flags, so an unused result may be dropped.
    {"FResFpscr", &HFResFpscr, Type::I32, 2, {Type::I64, Type::I32, Type::None}, 0},
    {"FRsqrteFpscr", &HFRsqrteFpscr, Type::I32, 2, {Type::I64, Type::I32, Type::None}, 0},
    {"PsResFpscr", &HPsResFpscr, Type::I32, 3, {Type::I64, Type::I64, Type::I32}, 0},
    {"PsRsqrteFpscr", &HPsRsqrteFpscr, Type::I32, 3, {Type::I64, Type::I64, Type::I32}, 0},
};
static_assert(sizeof(kHelpers) / sizeof(kHelpers[0]) == static_cast<size_t>(HelperId::Count));

const HelperInfo kInvalid = {"?", nullptr, Type::None, 0, {Type::None, Type::None, Type::None}, kFlagSideEffect};

}  // namespace

const HelperInfo& GetHelperInfo(HelperId id) {
    const auto i = static_cast<size_t>(id);
    return i < static_cast<size_t>(HelperId::Count) ? kHelpers[i] : kInvalid;
}

}  // namespace poyopc::ir

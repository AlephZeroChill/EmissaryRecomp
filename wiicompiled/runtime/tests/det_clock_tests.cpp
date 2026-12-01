// DetClock's frame pacing (det_clock.h): a match paced at its loop tops waits once, at the loop top, for the frame's due
// time; the scheduler's waits in the frame take no real time (up to the run-ahead cap); and the frame's due time, which
// the present hold uses, is the loop top's.
#include "../src/det_clock.cpp"

#include <cstdio>

namespace {
using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

int g_failures = 0;
void Check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}

uint64_t Ticks(milliseconds ms) {
    return TimeBaseContract::NanosecondsToTicks(static_cast<uint64_t>(std::chrono::nanoseconds(ms).count()));
}

double MsSince(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

std::chrono::nanoseconds NoLead() { return std::chrono::nanoseconds(0); }
}  // namespace

int main() {
    DetClock::Enable();
    DetClock::ResetPacing();  // the timeline's current instant is due now

    // Menus (no present pacing): the scheduler's waits pace the timeline.
    {
        const auto start = Clock::now();
        DetClock::PaceTo(DetClock::Now() + Ticks(milliseconds(20)), /*frameBoundary=*/true);
        DetClock::AdvanceTo(DetClock::Now() + Ticks(milliseconds(20)));
        Check(MsSince(start) >= 19.0, "unpaced match: the scheduler's wait sleeps until the event is due");
    }

    // A match: the frame's retrace (a field after the loop top) and the events before it take no real time.
    DetClock::SetPresentPacing(true, &NoLead);
    DetClock::ResetPacing();
    {
        const auto start = Clock::now();
        Check(DetClock::MatchPacing(), "a match is paced");
        DetClock::PaceLoopTop();  // due now: no wait
        Clock::time_point loopTopDue{};
        Check(DetClock::TakeFrameDue(&loopTopDue), "the loop top gives the frame its due time");
        for (int ms = 3; ms <= 15; ms += 3) {
            const uint64_t event = DetClock::Now() + Ticks(milliseconds(3));
            DetClock::PaceTo(event, false);  // audio DMA, alarms
            DetClock::AdvanceTo(event);
        }
        const uint64_t retrace = DetClock::Now() + Ticks(milliseconds(2));
        DetClock::PaceTo(retrace, /*frameBoundary=*/true);
        DetClock::AdvanceTo(retrace);
        Check(MsSince(start) < 5.0, "a match's waits inside the frame take no real time");
        Clock::time_point due{};
        Check(!DetClock::TakeFrameDue(&due), "the frame's retrace does not replace the loop top's due time");

        // The next loop top waits for the instant the frame reached (17 ms after the first loop top's due time).
        DetClock::PaceLoopTop();
        Check(MsSince(start) >= 16.0, "the loop top waits for its due time");
        Check(DetClock::TakeFrameDue(&due) && due - loopTopDue >= milliseconds(16) && due - loopTopDue <= milliseconds(18),
              "the loop top's due time is the frame's");
    }

    // A wait in the frame far past a field (none comes in a match) still keeps the timeline within the run-ahead cap.
    DetClock::ResetPacing();
    {
        const auto start = Clock::now();
        const uint64_t far = DetClock::Now() + Ticks(milliseconds(60));
        DetClock::PaceTo(far, false);
        const double waited = MsSince(start);
        Check(waited >= 34.0 && waited < 50.0, "a far event waits until the run-ahead cap (25 ms before it is due)");
        DetClock::AdvanceTo(far);
    }

    // A rollback's re-run is never paced.
    DetClock::ResetPacing();
    {
        DetClock::SetRollbackResimulating(true);
        Check(!DetClock::MatchPacing(), "a re-run is not paced");
        const auto start = Clock::now();
        const uint64_t later = DetClock::Now() + Ticks(milliseconds(40));
        DetClock::PaceTo(later, true);
        DetClock::AdvanceTo(later);
        DetClock::PaceLoopTop();
        Check(MsSince(start) < 5.0, "a re-run takes no real time");
        DetClock::SetRollbackResimulating(false);
    }

    if (g_failures == 0) std::puts("det_clock_tests: all passed");
    return g_failures == 0 ? 0 : 1;
}

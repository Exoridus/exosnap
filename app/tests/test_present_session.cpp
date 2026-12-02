// the PRODUCTION present session, compiled exactly as it ships.
//
// This file exists because of a specific hole. PresentMonEtwSession used to be split by
// `#ifdef EXOSNAP_HAS_PRESENTMON`, and this test target compiled the no-op side -- so
// the attribution boundaries, the accumulator resets, the held process handle and the
// meaning of "available" were all asserted against an implementation that did nothing,
// while the shipping implementation was asserted against by nobody. It is the same
// shape as the original defect (the sources were compiled ONLY by a test target and the
// product shipped the no-op), and finding it twice is why the ETW boundary became a
// seam instead of an ifdef.
//
// What is faked here is exactly what a test cannot reproduce: opening a real-time ETW
// session needs elevation, and the consume call blocks in the kernel. Everything above
// that -- classification, intervals, accumulators, attribution, liveness -- is the
// production code, running here unmodified.
//
// Two things this file deliberately does NOT do:
//   * open the real trace. An opt-in run would create a real system-wide ETW
//     session named "ExoSnapPresentMon" on the developer's desktop.
//   * sleep to synchronise. Every wait is a bounded poll of an actual condition.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <gtest/gtest.h>

#include "diagnostics/PresentMonEtwSession.h"
#include "diagnostics/PresentMonProvider.h"
#include "diagnostics/PresentTraceBackend.h"

namespace {

using exosnap::diagnostics::IPresentTraceBackend;
using exosnap::diagnostics::MakePresentTraceBackend;
using exosnap::diagnostics::PresentMode;
using exosnap::diagnostics::PresentMonEtwSession;
using exosnap::diagnostics::PresentMonProvider;
using exosnap::diagnostics::PresentProviderState;
using exosnap::diagnostics::PresentSample;
using exosnap::diagnostics::PresentTraceOpenResult;
using exosnap::diagnostics::TracePresentEvent;

// PresentMon's PresentMode enum values, named here so the intent of a test is legible
// without the vendored header. Only the classification boundary matters: everything
// that is not a flip/fullscreen variant classifies as Composed.
constexpr int kModeComposedFlip = 4;            // PresentMode::Composed_Flip -> Composed
constexpr int kModeHardwareIndependentFlip = 3; // PresentMode::Hardware_Independent_Flip -> IndependentFlip
constexpr int kModeHardwareLegacyFlip = 1;      // PresentMode::Hardware_Legacy_Flip -> ExclusiveFullscreen

// A bounded poll of an actual condition -- not a synchronisation sleep. The predicate
// is the measurement; the ceiling only bounds a hang.
bool WaitUntil(const std::function<bool()>& predicate, std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return predicate();
}

// The ETW boundary, and nothing above it. Consume() blocks exactly like ProcessTrace
// does, because a backend that returned immediately would make every lifecycle
// assertion below meaningless.
class FakeTraceBackend final : public IPresentTraceBackend {
  public:
    PresentTraceOpenResult Open() override {
        open_calls.fetch_add(1);
        return open_result;
    }

    void Consume() override {
        consume_entered.store(true);
        std::unique_lock lk(mutex_);
        closed_cv_.wait(lk, [this] { return closed_; });
        consume_returned.store(true);
    }

    void Close() override {
        {
            std::lock_guard lk(mutex_);
            closed_ = true;
        }
        closed_cv_.notify_all();
    }

    int64_t TimestampFrequency() const override {
        return frequency;
    }

    std::vector<TracePresentEvent> Drain() override {
        std::lock_guard lk(mutex_);
        std::vector<TracePresentEvent> out;
        out.swap(queued_);
        drain_calls.fetch_add(1);
        return out;
    }

    std::optional<uint64_t> DrainLostPresentCount() override {
        std::lock_guard lk(mutex_);
        const uint64_t lost = lost_pending_;
        lost_pending_ = 0;
        return lost;
    }

    // --- test controls -----------------------------------------------------
    void Publish(const TracePresentEvent& event) {
        std::lock_guard lk(mutex_);
        queued_.push_back(event);
    }

    void LosePresents(uint64_t count) {
        std::lock_guard lk(mutex_);
        lost_pending_ += count;
    }

    // The trace dying under us: the consume call returns although Stop() never asked.
    void EndTraceWithoutBeingAsked() {
        Close();
    }

    PresentTraceOpenResult open_result = PresentTraceOpenResult::Opened;
    int64_t frequency = 10'000'000; // 100 ns ticks, so 1 ms == 10'000
    std::atomic<int> open_calls{0};
    std::atomic<int> drain_calls{0};
    std::atomic<bool> consume_entered{false};
    std::atomic<bool> consume_returned{false};

  private:
    mutable std::mutex mutex_;
    std::condition_variable closed_cv_;
    bool closed_ = false;
    std::vector<TracePresentEvent> queued_;
    uint64_t lost_pending_ = 0;
};

std::function<std::shared_ptr<IPresentTraceBackend>()> FactoryFor(const std::shared_ptr<FakeTraceBackend>& backend) {
    return [backend] { return std::static_pointer_cast<IPresentTraceBackend>(backend); };
}

// No trace at all -- the same answer a build without the vendored consumer gives.
auto NoBackend() {
    return [] { return std::shared_ptr<IPresentTraceBackend>{}; };
}

TracePresentEvent Present(unsigned long pid, uint64_t qpc, int mode_code, bool discarded = false) {
    TracePresentEvent event;
    event.process_id = pid;
    event.present_qpc = qpc;
    event.present_mode_code = mode_code;
    event.sync_interval = 1;
    event.tearing_flag = false;
    event.discarded = discarded;
    return event;
}

// A suspended process stays alive until this owner terminates it, without depending
// on an inherited console or stdin. Assertion exits still run the destructor.
class ChildProcess {
  public:
    ChildProcess() {
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION info{};
        std::wstring command = L"cmd.exe /c pause";
        if (::CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED,
                             nullptr, nullptr, &startup, &info) != 0) {
            handle_ = info.hProcess;
            ::CloseHandle(info.hThread);
            pid_ = info.dwProcessId;
        }
    }
    ~ChildProcess() {
        Kill();
        if (handle_ != nullptr)
            ::CloseHandle(handle_);
    }
    ChildProcess(const ChildProcess&) = delete;
    ChildProcess& operator=(const ChildProcess&) = delete;

    void Kill() {
        if (handle_ == nullptr)
            return;
        ::TerminateProcess(handle_, 1);
        ::WaitForSingleObject(handle_, 5000);
    }
    [[nodiscard]] bool Started() const {
        return handle_ != nullptr;
    }
    [[nodiscard]] unsigned long Pid() const {
        return pid_;
    }

  private:
    HANDLE handle_ = nullptr;
    unsigned long pid_ = 0;
};

// ---------------------------------------------------------------------------
// 1. Start / consuming
// ---------------------------------------------------------------------------

TEST(PresentSession, StartOpensTheTraceOnceAndTheWorkerBeginsConsuming) {
    auto backend = std::make_shared<FakeTraceBackend>();
    PresentMonEtwSession session(FactoryFor(backend));

    EXPECT_FALSE(session.IsOpen()) << "nothing has been started";
    ASSERT_TRUE(session.Start());
    EXPECT_EQ(backend->open_calls.load(), 1);

    // IsOpen() may legitimately still be false at this instant: the trace is open but
    // the consumer thread has not necessarily been scheduled. `consuming` is published
    // from inside the worker rather than by Start(), so the gap is truthful. The half of
    // that contract which IS decisive -- open_ true while no consumer is running must
    // still read as closed -- is proved by
    // ATraceThatEndsWithoutBeingAskedStopsBeingReportedAsCurrent below.
    ASSERT_TRUE(WaitUntil([&] { return backend->consume_entered.load(); }));
    EXPECT_TRUE(WaitUntil([&] { return session.IsOpen(); }));

    // A second Start() is a no-op, not a second trace. The provider calls it on every
    // SetOptIn(true), so this runs whenever a user toggles the setting twice.
    EXPECT_TRUE(session.Start());
    EXPECT_EQ(backend->open_calls.load(), 1) << "an already-open session must not open a second trace";

    session.Stop();
}

TEST(PresentSession, ATraceThatRefusesToOpenIsNotAnOpenSession) {
    auto backend = std::make_shared<FakeTraceBackend>();
    // ERROR_ACCESS_DENIED is the ordinary answer inside a standard token without
    // the trace right; the session reports it structurally, not as a generic false.
    backend->open_result = PresentTraceOpenResult::AccessDenied;
    PresentMonEtwSession session(FactoryFor(backend));

    EXPECT_FALSE(session.Start());
    EXPECT_FALSE(session.IsOpen());
    EXPECT_FALSE(session.Latest().available);
    EXPECT_EQ(session.OpenResult(), PresentTraceOpenResult::AccessDenied);
    EXPECT_FALSE(backend->consume_entered.load()) << "no consumer may run without a trace";
}

TEST(PresentSession, ATakenSessionNameIsAConflictAndIsNeverStoppedByUs) {
    // A same-named session may belong to another instance or a test collector. The
    // backend reports the conflict; nothing in this path stops a session by name.
    auto backend = std::make_shared<FakeTraceBackend>();
    backend->open_result = PresentTraceOpenResult::SessionConflict;
    PresentMonEtwSession session(FactoryFor(backend));

    EXPECT_FALSE(session.Start());
    EXPECT_FALSE(session.IsOpen());
    EXPECT_EQ(session.OpenResult(), PresentTraceOpenResult::SessionConflict);
    EXPECT_FALSE(backend->consume_entered.load());
}

TEST(PresentSession, ABuildWithoutATraceBackendDegradesInsteadOfBranching) {
    // A null backend is the same answer as a refused trace, on purpose: the no-op twin
    // that used to live behind the ifdef is gone, so there is only one way to be
    // unavailable and it is exercised here.
    PresentMonEtwSession session([] { return std::shared_ptr<IPresentTraceBackend>{}; });
    EXPECT_FALSE(session.Start());
    EXPECT_FALSE(session.IsOpen());
    EXPECT_FALSE(session.Latest().available);
    EXPECT_EQ(session.OpenResult(), PresentTraceOpenResult::NotBuilt);
}

TEST(PresentSession, TheRealBackendIsConstructibleInThisBuild) {
    // The structural half of the fix. PresentMonTraceBackend.cpp used to compile only
    // inside app/quick, so nothing linked it outside the shipping binary and a break
    // there was invisible to every test. This asserts that it compiles, links and
    // constructs here -- and deliberately never calls Open(), which would seize a real
    // system-wide ETW session and stop a running ExoSnap's.
    const auto backend = MakePresentTraceBackend();
#ifdef EXOSNAP_HAS_PRESENTMON
    EXPECT_NE(backend, nullptr) << "the vendored consumer is part of this build";
#else
    EXPECT_EQ(backend, nullptr) << "without the vendored consumer there is no backend to make";
#endif
}

// ---------------------------------------------------------------------------
// 2. Stop
// ---------------------------------------------------------------------------

TEST(PresentSession, StopEndsConsumptionAndClearsWhatTheTraceMeasured) {
    auto backend = std::make_shared<FakeTraceBackend>();
    PresentMonEtwSession session(FactoryFor(backend));
    ASSERT_TRUE(session.Start());
    ASSERT_TRUE(WaitUntil([&] { return session.IsOpen(); }));

    backend->Publish(Present(0, 1000, kModeComposedFlip));
    ASSERT_TRUE(session.Latest().available);
    ASSERT_GT(session.AccumulatorForTest().present_count, 0u);

    session.Stop();

    EXPECT_TRUE(WaitUntil([&] { return backend->consume_returned.load(); }));
    EXPECT_FALSE(session.IsOpen());
    // The trace is over, so the last present describes something that has ended. Left
    // in place it would become the first reading of the next trace.
    EXPECT_FALSE(session.Latest().available);
    EXPECT_EQ(session.AccumulatorForTest().present_count, 0u);
}

TEST(PresentSession, StopIsIdempotentAndDoesNotDoubleClose) {
    auto backend = std::make_shared<FakeTraceBackend>();
    PresentMonEtwSession session(FactoryFor(backend));
    ASSERT_TRUE(session.Start());
    ASSERT_TRUE(WaitUntil([&] { return session.IsOpen(); }));

    session.Stop();
    session.Stop(); // must not hang, join twice, or close a released backend
    session.Stop();
    EXPECT_FALSE(session.IsOpen());
}

TEST(PresentSession, ARestartedTraceDoesNotInheritThePreviousEpochOrTotals) {
    auto first = std::make_shared<FakeTraceBackend>();
    auto second = std::make_shared<FakeTraceBackend>();
    std::atomic<int> generation{0};
    PresentMonEtwSession session([&]() -> std::shared_ptr<IPresentTraceBackend> {
        return generation.fetch_add(1) == 0 ? std::static_pointer_cast<IPresentTraceBackend>(first)
                                            : std::static_pointer_cast<IPresentTraceBackend>(second);
    });

    ASSERT_TRUE(session.Start());
    ASSERT_TRUE(WaitUntil([&] { return session.IsOpen(); }));
    first->Publish(Present(0, 1'000'000, kModeComposedFlip));
    first->Publish(Present(0, 1'100'000, kModeComposedFlip));
    ASSERT_GT(session.Latest().present_interval_ms, 0.0);
    session.Stop();

    ASSERT_TRUE(session.Start());
    ASSERT_TRUE(WaitUntil([&] { return session.IsOpen(); }));
    // A QPC far below the previous trace's epoch. Carrying last_present_qpc_ across
    // would produce either a negative gap or a nonsensical one; the first present of a
    // trace has no predecessor, so it has no interval.
    second->Publish(Present(0, 500, kModeComposedFlip));
    const PresentSample sample = session.Latest();
    EXPECT_TRUE(sample.available);
    EXPECT_DOUBLE_EQ(sample.present_interval_ms, 0.0);
    EXPECT_EQ(sample.present_count, 1u) << "the new trace starts its own accounting";
    session.Stop();
}

// ---------------------------------------------------------------------------
// 3. + 4. Attribution boundaries
// ---------------------------------------------------------------------------

TEST(PresentSession, SettingATargetIsAnAttributionBoundary) {
    auto backend = std::make_shared<FakeTraceBackend>();
    PresentMonEtwSession session(FactoryFor(backend));
    ASSERT_TRUE(session.Start());
    ASSERT_TRUE(WaitUntil([&] { return session.IsOpen(); }));

    backend->Publish(Present(0, 1'000'000, kModeComposedFlip));
    backend->Publish(Present(0, 1'200'000, kModeHardwareIndependentFlip, /*discarded=*/true));
    ASSERT_EQ(session.Latest().present_count, 2u);
    ASSERT_EQ(session.AccumulatorForTest().discarded_count, 1u);
    ASSERT_EQ(session.AccumulatorForTest().mode_flip_count, 1u);

    session.SetTargetProcessId(4242);

    EXPECT_EQ(session.TargetProcessIdForTest(), 4242u);
    EXPECT_EQ(session.AccumulatorForTest().present_count, 0u);
    EXPECT_EQ(session.AccumulatorForTest().discarded_count, 0u);
    EXPECT_EQ(session.AccumulatorForTest().mode_flip_count, 0u);
    EXPECT_EQ(session.AccumulatorForTest().last_mode, PresentMode::Unknown)
        << "the flip counter must not compare across the boundary either";
    EXPECT_FALSE(session.Latest().available) << "the previous window's sample is not the new window's current";
    session.Stop();
}

TEST(PresentSession, LostPresentEvidenceSurvivesBatchesAndResetsPerRecording) {
    auto backend = std::make_shared<FakeTraceBackend>();
    PresentMonEtwSession session(FactoryFor(backend));
    ASSERT_TRUE(session.Start());
    ASSERT_TRUE(WaitUntil([&] { return session.IsOpen(); }));

    const auto pid = ::GetCurrentProcessId();
    session.SetTargetProcessId(pid);
    backend->LosePresents(3);
    backend->Publish(Present(pid, 1'000'000, kModeComposedFlip));
    auto sample = session.Latest();
    ASSERT_TRUE(sample.available);
    ASSERT_TRUE(sample.trace_lost_present_count.has_value());
    EXPECT_EQ(sample.trace_lost_present_count.value(), 3u);
    // Lost observations must not inflate the count of decoded presents.
    EXPECT_EQ(sample.present_count, 1u);

    backend->Publish(Present(pid, 1'100'000, kModeComposedFlip));
    sample = session.Latest();
    // New completed presents must preserve previously observed losses.
    EXPECT_EQ(sample.trace_lost_present_count.value(), 3u);

    backend->LosePresents(2);
    sample = session.Latest();
    EXPECT_EQ(sample.trace_lost_present_count.value(), 5u);

    session.SetTargetProcessId(pid);
    backend->Publish(Present(pid, 2'000'000, kModeComposedFlip));
    sample = session.Latest();
    // A subsequent recording has a new attribution window.
    EXPECT_EQ(sample.trace_lost_present_count.value(), 0u);
    session.Stop();
}

TEST(PresentSession, TheBoundaryIsUnconditionalSoAStopToPidZeroStillResets) {
    // This is the case a pid-equality guard would skip and the recording-stop edge
    // depends on: a Monitor or Region recording targets pid 0 exactly like the idle
    // desktop, so "the pid did not move" is true precisely when the totals must go.
    auto backend = std::make_shared<FakeTraceBackend>();
    PresentMonEtwSession session(FactoryFor(backend));
    ASSERT_TRUE(session.Start());
    ASSERT_TRUE(WaitUntil([&] { return session.IsOpen(); }));

    session.SetTargetProcessId(0); // recording start, Monitor target
    backend->Publish(Present(0, 1'000'000, kModeComposedFlip));
    backend->Publish(Present(0, 1'100'000, kModeComposedFlip));
    // The drain is reader-side, so the totals only exist once somebody asks.
    ASSERT_TRUE(session.Latest().available);
    ASSERT_EQ(session.AccumulatorForTest().present_count, 2u);

    session.SetTargetProcessId(0); // recording stop, back to the idle desktop

    EXPECT_EQ(session.AccumulatorForTest().present_count, 0u)
        << "a finished recording's totals must not describe the idle desktop";
    EXPECT_FALSE(session.Latest().available);
    session.Stop();
}

TEST(PresentSession, DelayedPresentFromBeforeASamePidBoundaryStaysUnavailable) {
    auto backend = std::make_shared<FakeTraceBackend>();
    uint64_t current_qpc = 1'000'000;
    PresentMonEtwSession session(FactoryFor(backend), [&current_qpc] { return current_qpc; });
    ASSERT_TRUE(session.Start());
    ASSERT_TRUE(WaitUntil([&] { return session.IsOpen(); }));

    const auto pid = ::GetCurrentProcessId();
    session.SetTargetProcessId(pid);
    current_qpc = 2'000'000;
    session.SetTargetProcessId(pid);

    // The consumer can complete a previous present after the reader resets attribution.
    backend->Publish(Present(pid, current_qpc - 1, kModeHardwareLegacyFlip, true));
    EXPECT_FALSE(session.Latest().available);
    backend->Publish(Present(pid, current_qpc, kModeHardwareLegacyFlip, true));
    EXPECT_FALSE(session.Latest().available);

    ++current_qpc;
    backend->Publish(Present(pid, current_qpc, kModeComposedFlip));
    const auto sample = session.Latest();
    ASSERT_TRUE(sample.available);
    EXPECT_EQ(sample.mode, PresentMode::Composed);
    EXPECT_EQ(sample.present_count, 1u);
    EXPECT_EQ(sample.discarded_count, 0u);
    EXPECT_EQ(sample.mode_flip_count, 0u);
}

TEST(PresentSession, QueuedPresentDoesNotBecomeFreshWhenDrained) {
    auto backend = std::make_shared<FakeTraceBackend>();
    const auto ticks_per_second = static_cast<uint64_t>(backend->frequency);
    uint64_t current_qpc = 100 * ticks_per_second;
    PresentMonEtwSession session(FactoryFor(backend), [&current_qpc] { return current_qpc; });
    ASSERT_TRUE(session.Start());
    ASSERT_TRUE(WaitUntil([&] { return session.IsOpen(); }));

    const auto pid = ::GetCurrentProcessId();
    session.SetTargetProcessId(pid);
    backend->Publish(Present(pid, current_qpc + ticks_per_second, kModeHardwareLegacyFlip, true));
    current_qpc += 17 * ticks_per_second;

    const auto stale = session.Latest();
    EXPECT_FALSE(stale.available);
    EXPECT_FALSE(stale.FreshForTarget(pid, std::chrono::steady_clock::now()));
    EXPECT_EQ(stale.trace_matched_count, 1u);
    EXPECT_EQ(stale.present_count, 1u);

    backend->Publish(Present(pid, current_qpc - ticks_per_second, kModeComposedFlip));
    const auto fresh = session.Latest();
    EXPECT_TRUE(fresh.FreshForTarget(pid, std::chrono::steady_clock::now()));
    EXPECT_EQ(fresh.mode, PresentMode::Composed);
    EXPECT_EQ(fresh.present_count, 2u);
    EXPECT_EQ(fresh.discarded_count, 1u);
    EXPECT_EQ(fresh.mode_flip_count, 1u);

    backend->Publish(Present(pid, current_qpc + ticks_per_second, kModeHardwareLegacyFlip, true));
    const auto invalid = session.Latest();
    EXPECT_EQ(invalid.mode, PresentMode::Composed);
    EXPECT_EQ(invalid.present_count, 2u);
    EXPECT_EQ(invalid.trace_drained_count, 1u);
    EXPECT_EQ(invalid.trace_matched_count, 0u);
}

TEST(PresentSession, OlderCompletionDoesNotReplaceTheLatestPresent) {
    auto backend = std::make_shared<FakeTraceBackend>();
    const auto ticks_per_second = static_cast<uint64_t>(backend->frequency);
    uint64_t current_qpc = 100 * ticks_per_second;
    PresentMonEtwSession session(FactoryFor(backend), [&current_qpc] { return current_qpc; });
    ASSERT_TRUE(session.Start());
    ASSERT_TRUE(WaitUntil([&] { return session.IsOpen(); }));

    const auto pid = ::GetCurrentProcessId();
    session.SetTargetProcessId(pid);
    current_qpc += 17 * ticks_per_second;
    backend->Publish(Present(pid, current_qpc, kModeComposedFlip));
    backend->Publish(Present(pid, current_qpc - 16 * ticks_per_second, kModeHardwareLegacyFlip, true));

    const auto latest = session.Latest();
    EXPECT_TRUE(latest.available);
    EXPECT_EQ(latest.mode, PresentMode::Composed);
    EXPECT_EQ(latest.trace_drained_count, 2u);
    EXPECT_EQ(latest.trace_matched_count, 2u);
    EXPECT_EQ(latest.present_count, 2u);
    EXPECT_EQ(latest.discarded_count, 1u);

    backend->Publish(Present(pid, current_qpc - 1, kModeHardwareIndependentFlip));
    const auto later_drain = session.Latest();
    EXPECT_EQ(later_drain.mode, PresentMode::Composed);
    EXPECT_EQ(later_drain.metadata.observed_at, latest.metadata.observed_at);
    EXPECT_EQ(later_drain.trace_drained_count, 1u);
    EXPECT_EQ(later_drain.trace_matched_count, 1u);
    EXPECT_EQ(later_drain.present_count, 3u);

    current_qpc += ticks_per_second / 100;
    backend->Publish(Present(pid, current_qpc, kModeComposedFlip));
    EXPECT_DOUBLE_EQ(session.Latest().present_interval_ms, 10.0);
}

TEST(PresentSession, PresentsFromAnotherProcessNeverEnterTheAttributionWindow) {
    auto backend = std::make_shared<FakeTraceBackend>();
    PresentMonEtwSession session(FactoryFor(backend));
    ASSERT_TRUE(session.Start());
    ASSERT_TRUE(WaitUntil([&] { return session.IsOpen(); }));

    // A pid that certainly exists and is certainly not the publisher below.
    session.SetTargetProcessId(::GetCurrentProcessId());
    backend->Publish(Present(::GetCurrentProcessId() + 1, 1'000'000, kModeComposedFlip));
    EXPECT_FALSE(session.Latest().available) << "a present from a different process is not this window's";
    EXPECT_EQ(session.AccumulatorForTest().present_count, 0u);

    backend->Publish(Present(::GetCurrentProcessId(), 1'100'000, kModeComposedFlip));
    EXPECT_TRUE(session.Latest().available);
    EXPECT_EQ(session.AccumulatorForTest().present_count, 1u);
    session.Stop();
}

TEST(PresentSession, AFullscreenDwmPresentCanBeAttributedThroughItsDependentAppPresent) {
    auto backend = std::make_shared<FakeTraceBackend>();
    PresentMonEtwSession session(FactoryFor(backend));
    ASSERT_TRUE(session.Start());
    ASSERT_TRUE(WaitUntil([&] { return session.IsOpen(); }));

    session.SetTargetProcessId(4242);
    TracePresentEvent fullscreen = Present(1228, 1'000'000, kModeComposedFlip);
    fullscreen.related_process_ids.push_back(4242);
    backend->Publish(fullscreen);

    EXPECT_TRUE(session.Latest().available);
    EXPECT_EQ(session.AccumulatorForTest().present_count, 1u);
    session.Stop();
}

// ---------------------------------------------------------------------------
// 5. + 6. Process identity and unexpected termination
// ---------------------------------------------------------------------------

TEST(PresentSession, AnAttributedProcessThatExitsEndsTheWindowRatherThanFreezingIt) {
    ChildProcess child;
    ASSERT_TRUE(child.Started()) << "the test needs a process it owns";

    auto backend = std::make_shared<FakeTraceBackend>();
    PresentMonEtwSession session(FactoryFor(backend));
    ASSERT_TRUE(session.Start());
    ASSERT_TRUE(WaitUntil([&] { return session.IsOpen(); }));

    session.SetTargetProcessId(child.Pid());
    backend->Publish(Present(child.Pid(), 1'000'000, kModeHardwareIndependentFlip));
    ASSERT_TRUE(session.Latest().available) << "a live target reports normally";

    child.Kill();

    // No further present will ever match the filter, so without this the last frame the
    // process rendered would sit on the Diagnostics page as the current present mode
    // for the rest of the run.
    EXPECT_TRUE(WaitUntil([&] { return !session.Latest().available; }));
    // The TRACE is still fine -- only the attribution ended. Collapsing the two would
    // report a healthy ETW session as broken.
    EXPECT_TRUE(session.IsOpen());
    session.Stop();
}

TEST(PresentSession, ExitedTargetStillDrainsCompletedAndLostPresents) {
    ChildProcess child;
    ASSERT_TRUE(child.Started());

    auto backend = std::make_shared<FakeTraceBackend>();
    PresentMonEtwSession session(FactoryFor(backend));
    ASSERT_TRUE(session.Start());
    ASSERT_TRUE(WaitUntil([&] { return session.IsOpen(); }));
    session.SetTargetProcessId(child.Pid());
    backend->Publish(Present(child.Pid(), 1'000'000, kModeHardwareIndependentFlip));
    ASSERT_TRUE(session.Latest().available);
    child.Kill();

    for (int batch = 0; batch < 3; ++batch) {
        backend->Publish(Present(child.Pid(), 2'000'000 + batch, kModeHardwareIndependentFlip));
        backend->Publish(Present(::GetCurrentProcessId(), 2'000'000 + batch, kModeComposedFlip));
        backend->LosePresents(7);

        const auto sample = session.Latest();
        EXPECT_FALSE(sample.available);
        EXPECT_EQ(sample.mode, PresentMode::Unknown);
        EXPECT_EQ(sample.present_count, 0u);
        EXPECT_FALSE(sample.trace_lost_present_count.has_value());
        EXPECT_TRUE(backend->Drain().empty()) << "a healthy system-wide trace must keep being drained";
        EXPECT_EQ(backend->DrainLostPresentCount(), 0u);
        EXPECT_TRUE(session.IsOpen());
    }
    EXPECT_EQ(session.AccumulatorForTest().present_count, 1u);
    session.Stop();
}

TEST(PresentSession, ReattributionDoesNotInheritLossesFromExitedTarget) {
    ChildProcess child;
    ASSERT_TRUE(child.Started());

    auto backend = std::make_shared<FakeTraceBackend>();
    PresentMonEtwSession session(FactoryFor(backend));
    ASSERT_TRUE(session.Start());
    ASSERT_TRUE(WaitUntil([&] { return session.IsOpen(); }));
    session.SetTargetProcessId(child.Pid());
    child.Kill();

    backend->LosePresents(7);
    EXPECT_FALSE(session.Latest().available);

    const auto pid = ::GetCurrentProcessId();
    session.SetTargetProcessId(pid);
    backend->Publish(Present(pid, 3'000'000, kModeComposedFlip));
    const auto sample = session.Latest();
    EXPECT_TRUE(sample.available);
    EXPECT_EQ(sample.present_count, 1u);
    EXPECT_EQ(sample.trace_lost_present_count, 0u);
    session.Stop();
}

TEST(PresentSession, LivenessIsBoundToTheHandleTakenAtTheBoundaryNotToTheNumber) {
    // The PID-reuse contract, stated so that it is observable. An implementation that
    // answered liveness by re-opening the pid each sample would, for an exited process,
    // get nullptr from OpenProcess -- which this code treats as UNKNOWN and therefore
    // as alive. So "reports dead" is only reachable through a handle acquired while the
    // process was running, and that is what makes the assertion below a proof rather
    // than a restatement.
    ChildProcess child;
    ASSERT_TRUE(child.Started());
    const unsigned long pid = child.Pid();

    auto backend = std::make_shared<FakeTraceBackend>();
    PresentMonEtwSession session(FactoryFor(backend));
    ASSERT_TRUE(session.Start());
    ASSERT_TRUE(WaitUntil([&] { return session.IsOpen(); }));

    session.SetTargetProcessId(pid); // handle taken HERE, while the process is alive
    backend->Publish(Present(pid, 1'000'000, kModeComposedFlip));
    ASSERT_TRUE(session.Latest().available);

    child.Kill();
    EXPECT_TRUE(WaitUntil([&] { return !session.Latest().available; }));

    // And a target that was never openable is UNKNOWN, not dead: the System process
    // cannot be opened even from an elevated session, and blanking diagnostics for a
    // program that is plainly running would be the same lie pointed the other way.
    session.SetTargetProcessId(4); // System
    backend->Publish(Present(4, 2'000'000, kModeComposedFlip));
    EXPECT_TRUE(session.Latest().available) << "unknown liveness must not read as dead";
    session.Stop();
}

// ---------------------------------------------------------------------------
// 7. No present observed yet
// ---------------------------------------------------------------------------

TEST(PresentSession, AnOpenTraceWithNoPresentYetIsOpenButHasNothingToReport) {
    auto backend = std::make_shared<FakeTraceBackend>();
    PresentMonEtwSession session(FactoryFor(backend));
    ASSERT_TRUE(session.Start());
    ASSERT_TRUE(WaitUntil([&] { return session.IsOpen(); }));

    const PresentSample sample = session.Latest();
    EXPECT_TRUE(session.IsOpen()) << "the trace is open; that is a different fact from having a measurement";
    EXPECT_FALSE(sample.available);
    EXPECT_EQ(sample.mode, PresentMode::Unknown);
    EXPECT_EQ(sample.present_count, 0u);
    EXPECT_GT(backend->drain_calls.load(), 0) << "it asked, and the honest answer was nothing yet";
    session.Stop();
}

TEST(PresentSession, ATraceThatEndsWithoutBeingAskedStopsBeingReportedAsCurrent) {
    auto backend = std::make_shared<FakeTraceBackend>();
    PresentMonEtwSession session(FactoryFor(backend));
    ASSERT_TRUE(session.Start());
    ASSERT_TRUE(WaitUntil([&] { return session.IsOpen(); }));

    backend->Publish(Present(0, 1'000'000, kModeHardwareIndependentFlip));
    ASSERT_TRUE(session.Latest().available);

    // Another process stopped the named session, a driver reset tore it down, or ETW
    // hit a buffer error. Nobody called Stop().
    backend->EndTraceWithoutBeingAsked();

    EXPECT_TRUE(WaitUntil([&] { return !session.IsOpen(); }))
        << "a dead trace must not keep reporting the last present it decoded";
    EXPECT_FALSE(session.Latest().available);
    session.Stop(); // still has to tidy up
}

// ---------------------------------------------------------------------------
// 8. Availability truth table, through the provider
//
// Elevation appears nowhere in the gate: the opt-in is the request and the
// controlled open attempt is the answer. A standard token that holds the trace
// right measures; any token can meet access denied, a session conflict or a
// build without the consumer, and each gets its own structural state.
// ---------------------------------------------------------------------------

TEST(PresentProviderAvailability, TruthTable) {
    {
        // opt-in off: nothing is attempted and the state says so.
        auto backend = std::make_shared<FakeTraceBackend>();
        PresentMonProvider provider(/*opt_in=*/false, FactoryFor(backend));
        EXPECT_FALSE(provider.GateOpen());
        EXPECT_FALSE(provider.IsAvailable());
        EXPECT_FALSE(provider.Sample().available);
        EXPECT_EQ(provider.state(), PresentProviderState::NotRequested);
        EXPECT_EQ(backend->open_calls.load(), 0) << "no trace may be opened before the gate is open";
    }
    {
        // opt-in on, the OS refuses the trace: unavailable for a named reason.
        auto backend = std::make_shared<FakeTraceBackend>();
        backend->open_result = PresentTraceOpenResult::AccessDenied;
        PresentMonProvider provider(/*opt_in=*/true, FactoryFor(backend));
        EXPECT_TRUE(provider.GateOpen());
        EXPECT_FALSE(provider.IsAvailable());
        EXPECT_EQ(provider.state(), PresentProviderState::AccessDenied);
        EXPECT_FALSE(provider.Sample().available);
        EXPECT_EQ(backend->open_calls.load(), 1);
    }
    {
        // opt-in on, a session with our name is already there: a conflict, and the
        // other session was not touched.
        auto backend = std::make_shared<FakeTraceBackend>();
        backend->open_result = PresentTraceOpenResult::SessionConflict;
        PresentMonProvider provider(/*opt_in=*/true, FactoryFor(backend));
        EXPECT_FALSE(provider.IsAvailable());
        EXPECT_EQ(provider.state(), PresentProviderState::SessionConflict);
    }
    {
        // opt-in on, but this build carries no consumer.
        PresentMonProvider provider(/*opt_in=*/true, NoBackend());
        EXPECT_FALSE(provider.IsAvailable());
        EXPECT_EQ(provider.state(), PresentProviderState::NotBuilt);
        EXPECT_FALSE(provider.Sample().available);
    }
    {
        // opt-in on + open trace + no present yet: AVAILABLE as a session, with a
        // sample that reports nothing. These are two different questions and the
        // provider answers both.
        auto backend = std::make_shared<FakeTraceBackend>();
        PresentMonProvider provider(/*opt_in=*/true, FactoryFor(backend));
        ASSERT_TRUE(WaitUntil([&] { return provider.IsAvailable(); }));
        EXPECT_EQ(provider.state(), PresentProviderState::OpenNoData);
        EXPECT_FALSE(provider.Sample().available) << "no present has been decoded yet";

        // ... and once one has been.
        backend->Publish(Present(0, 1'000'000, kModeHardwareIndependentFlip));
        const PresentSample sample = provider.Sample();
        EXPECT_TRUE(sample.available);
        EXPECT_EQ(sample.mode, PresentMode::IndependentFlip);
        EXPECT_EQ(sample.present_count, 1u);
        EXPECT_EQ(provider.state(), PresentProviderState::Measuring);
    }
}

TEST(PresentProviderAvailability, ATraceThatEndsAfterOpeningReportsStoppedNotMeasuring) {
    auto backend = std::make_shared<FakeTraceBackend>();
    PresentMonProvider provider(/*opt_in=*/true, FactoryFor(backend));
    ASSERT_TRUE(WaitUntil([&] { return provider.IsAvailable(); }));
    backend->Publish(Present(0, 1'000'000, kModeHardwareIndependentFlip));
    ASSERT_TRUE(WaitUntil([&] { return provider.state() == PresentProviderState::Measuring; }));

    backend->EndTraceWithoutBeingAsked();

    EXPECT_TRUE(WaitUntil([&] { return provider.state() == PresentProviderState::Stopped; }))
        << "a trace that ended is not a measurement";
    EXPECT_FALSE(provider.IsAvailable());
    EXPECT_FALSE(provider.Sample().available);
}

TEST(PresentProviderAvailability, TurningTheOptInOffClosesTheTrace) {
    auto backend = std::make_shared<FakeTraceBackend>();
    PresentMonProvider provider(/*opt_in=*/true, FactoryFor(backend));
    ASSERT_TRUE(WaitUntil([&] { return provider.IsAvailable(); }));

    provider.SetOptIn(false);

    EXPECT_FALSE(provider.IsAvailable());
    EXPECT_EQ(provider.state(), PresentProviderState::NotRequested);
    EXPECT_TRUE(WaitUntil([&] { return backend->consume_returned.load(); }))
        << "the consumer must not outlive the opt-in that started it";
    EXPECT_FALSE(provider.Sample().available);
}

} // namespace

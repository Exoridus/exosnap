#include "services/CaptureHubGate.h"

#include <exosnap/engine/device_generation.h>
#include <gtest/gtest.h>

#include <cstdint>

namespace {

using namespace exosnap;
using exosnap::engine::DeviceRebuildPolicy;
using exosnap::engine::DeviceRebuildStep;
using exosnap::engine::NextDeviceRebuildStep;

CaptureHubGateState Subscribed() {
    return StepCaptureHubGate({}, CaptureHubOp::Subscribe).next;
}

TEST(CaptureHubDeviceRecovery, FailedReplacementRetainsTheSpacedRetryWithoutASubscription) {
    const auto gate = Subscribed();
    const DeviceRebuildPolicy policy;
    ASSERT_TRUE(CaptureHubNeedsDeviceRecovery(gate, true, true));
    ASSERT_EQ(NextDeviceRebuildStep(0, 0, policy), DeviceRebuildStep::Rebuild);

    // The failed attempt disposed the dead producer and subscription before
    // device creation. No subscription remains to report SourceLost().
    ASSERT_TRUE(CaptureHubNeedsDeviceRecovery(gate, false, false));
    EXPECT_EQ(NextDeviceRebuildStep(1, policy.retry_interval_ms - 1, policy), DeviceRebuildStep::WaitRetry);
    EXPECT_EQ(NextDeviceRebuildStep(1, policy.retry_interval_ms, policy), DeviceRebuildStep::Rebuild);

    // A replacement that recovers the source stops spending the retry budget.
    EXPECT_FALSE(CaptureHubNeedsDeviceRecovery(gate, true, false));
}

TEST(CaptureHubDeviceRecovery, RepeatedCreationFailuresReachTheExistingAttemptLimit) {
    const auto gate = Subscribed();
    const DeviceRebuildPolicy policy;
    uint32_t attempts = 0;
    bool device_available = true;
    bool source_lost = true;
    for (; attempts < policy.max_attempts; ++attempts) {
        ASSERT_TRUE(CaptureHubNeedsDeviceRecovery(gate, device_available, source_lost));
        ASSERT_EQ(NextDeviceRebuildStep(attempts, policy.retry_interval_ms, policy), DeviceRebuildStep::Rebuild);
        device_available = false;
        source_lost = false;
    }
    ASSERT_TRUE(CaptureHubNeedsDeviceRecovery(gate, device_available, source_lost));
    EXPECT_EQ(NextDeviceRebuildStep(attempts, policy.retry_interval_ms, policy), DeviceRebuildStep::GiveUp);
}

TEST(CaptureHubDeviceRecovery, AnEngineLeaseSuspendsRecoveryUntilItReturns) {
    auto gate = StepCaptureHubGate(Subscribed(), CaptureHubOp::LeaseRequest).next;
    ASSERT_TRUE(gate.leased);
    EXPECT_FALSE(CaptureHubNeedsDeviceRecovery(gate, false, false));
    EXPECT_FALSE(CaptureHubNeedsDeviceRecovery(gate, true, true));

    gate = StepCaptureHubGate(gate, CaptureHubOp::LeaseReturn).next;
    EXPECT_TRUE(CaptureHubNeedsDeviceRecovery(gate, false, false));
}

TEST(CaptureHubDeviceRecovery, UnsubscribeRevokesRecoveryAndANewRequestCanResumeIt) {
    auto gate = StepCaptureHubGate(Subscribed(), CaptureHubOp::Unsubscribe).next;
    EXPECT_FALSE(CaptureHubNeedsDeviceRecovery(gate, false, false));
    EXPECT_FALSE(CaptureHubNeedsDeviceRecovery(gate, true, true));

    gate = StepCaptureHubGate(gate, CaptureHubOp::Subscribe).next;
    EXPECT_TRUE(CaptureHubNeedsDeviceRecovery(gate, false, false));
}

TEST(CaptureHubDeviceRecovery, ADeferredSubscriptionCannotRecoverBeforeLeaseReturn) {
    auto gate = StepCaptureHubGate({}, CaptureHubOp::LeaseRequest).next;
    gate = StepCaptureHubGate(gate, CaptureHubOp::Subscribe).next;
    ASSERT_TRUE(gate.deferred);
    EXPECT_FALSE(CaptureHubNeedsDeviceRecovery(gate, false, false));

    gate = StepCaptureHubGate(gate, CaptureHubOp::LeaseReturn).next;
    ASSERT_TRUE(gate.subscribed);
    EXPECT_TRUE(CaptureHubNeedsDeviceRecovery(gate, false, false));
}

TEST(CaptureHubDeviceRecovery, AHealthyDeviceAndNoConsumerNeedNoRecovery) {
    EXPECT_FALSE(CaptureHubNeedsDeviceRecovery(Subscribed(), true, false));
    EXPECT_FALSE(CaptureHubNeedsDeviceRecovery({}, false, false));
    EXPECT_TRUE(CaptureHubNeedsDeviceRecovery(Subscribed(), true, true));
}

} // namespace

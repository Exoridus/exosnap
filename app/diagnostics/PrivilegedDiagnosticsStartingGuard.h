#pragma once

#include "diagnostics/PrivilegedDiagnosticsPath.h"

namespace exosnap::diagnostics::privileged {

// Until the ready handoff, a stalled guardian cannot be trusted to observe
// its collector's exit. The launcher retains termination of that exact child.
class StartingTraceGuard {
  public:
    explicit StartingTraceGuard(Handle process) : process_(std::move(process)) {
    }
    ~StartingTraceGuard() {
        if (process_ && ::WaitForSingleObject(process_.get(), 0) == WAIT_TIMEOUT) {
            ::TerminateProcess(process_.get(), ERROR_PROCESS_ABORTED);
            ::WaitForSingleObject(process_.get(), kIoTimeoutMs);
        }
    }

    [[nodiscard]] HANDLE get() const {
        return process_.get();
    }
    [[nodiscard]] bool Resume(HANDLE thread, HANDLE image) const {
        return ProcessImageMatchesFile(process_.get(), image) && ::ResumeThread(thread) == 1;
    }
    [[nodiscard]] Handle Handoff() {
        return std::move(process_);
    }

  private:
    Handle process_;
};

} // namespace exosnap::diagnostics::privileged

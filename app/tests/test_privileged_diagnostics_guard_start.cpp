#include "diagnostics/PrivilegedDiagnosticsStartingGuard.h"

#include <gtest/gtest.h>

namespace exosnap::diagnostics::privileged {
namespace {

class SuspendedTestChild {
  public:
    SuspendedTestChild() {
        std::wstring path(32768, L'\0');
        const auto length = ::GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (length == 0 || length >= path.size())
            return;
        path.resize(length);
        image_ = Handle(::CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!image_)
            return;
        std::wstring command = L"\"" + path + L"\" --gtest_filter=-*";
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION child{};
        if (!::CreateProcessW(path.c_str(), command.data(), nullptr, nullptr, FALSE,
                              CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child))
            return;
        process_ = Handle(child.hProcess);
        thread_ = Handle(child.hThread);
    }

    ~SuspendedTestChild() {
        if (process_ && ::WaitForSingleObject(process_.get(), 0) == WAIT_TIMEOUT) {
            ::TerminateProcess(process_.get(), ERROR_PROCESS_ABORTED);
            ::WaitForSingleObject(process_.get(), 5000);
        }
    }

    [[nodiscard]] Handle StartupHandle() const {
        HANDLE duplicate = nullptr;
        if (!process_ || !::DuplicateHandle(::GetCurrentProcess(), process_.get(), ::GetCurrentProcess(), &duplicate, 0,
                                            FALSE, DUPLICATE_SAME_ACCESS))
            return {};
        return Handle(duplicate);
    }
    [[nodiscard]] HANDLE process() const {
        return process_.get();
    }
    [[nodiscard]] HANDLE thread() const {
        return thread_.get();
    }
    [[nodiscard]] HANDLE image() const {
        return image_.get();
    }

  private:
    Handle image_;
    Handle process_;
    Handle thread_;
};

TEST(PrivilegedDiagnosticsGuardStart, AbandonedStartupReapsOnlyTheOwnedChild) {
    const SuspendedTestChild abandoned;
    const SuspendedTestChild unrelated;
    auto process = abandoned.StartupHandle();
    ASSERT_TRUE(process);
    ASSERT_NE(unrelated.process(), nullptr);
    {
        const StartingTraceGuard pending(std::move(process));
    }
    EXPECT_EQ(::WaitForSingleObject(abandoned.process(), 0), WAIT_OBJECT_0);
    EXPECT_EQ(::WaitForSingleObject(unrelated.process(), 0), WAIT_TIMEOUT);
}

TEST(PrivilegedDiagnosticsGuardStart, HandoffPreservesTheGuardForItsNewOwner) {
    const SuspendedTestChild child;
    auto process = child.StartupHandle();
    ASSERT_TRUE(process);
    Handle active;
    {
        StartingTraceGuard pending(std::move(process));
        active = pending.Handoff();
    }
    ASSERT_TRUE(active);
    EXPECT_EQ(::GetProcessId(active.get()), ::GetProcessId(child.process()));
    EXPECT_EQ(::WaitForSingleObject(child.process(), 0), WAIT_TIMEOUT);
}

TEST(PrivilegedDiagnosticsGuardStart, RejectsAMismatchedImageBeforeResumingTheChild) {
    const SuspendedTestChild child;
    auto process = child.StartupHandle();
    ASSERT_TRUE(process);
    std::wstring system(32768, L'\0');
    const auto length = ::GetSystemDirectoryW(system.data(), static_cast<UINT>(system.size()));
    ASSERT_GT(length, 0u);
    ASSERT_LT(length, system.size());
    system.resize(length);
    const Handle other_image(::CreateFileW((system + L"\\cmd.exe").c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ,
                                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(other_image);
    {
        StartingTraceGuard pending(std::move(process));
        EXPECT_FALSE(pending.Resume(child.thread(), other_image.get()));
        EXPECT_EQ(::SuspendThread(child.thread()), 1u);
    }
    EXPECT_EQ(::WaitForSingleObject(child.process(), 0), WAIT_OBJECT_0);
}

TEST(PrivilegedDiagnosticsGuardStart, ResumesThePinnedImage) {
    const SuspendedTestChild child;
    auto process = child.StartupHandle();
    ASSERT_TRUE(process);
    StartingTraceGuard pending(std::move(process));
    ASSERT_TRUE(pending.Resume(child.thread(), child.image()));
    ASSERT_EQ(::WaitForSingleObject(child.process(), 5000), WAIT_OBJECT_0);
    DWORD exit_code = STILL_ACTIVE;
    ASSERT_TRUE(::GetExitCodeProcess(child.process(), &exit_code));
    EXPECT_EQ(exit_code, 0u);
}

} // namespace
} // namespace exosnap::diagnostics::privileged

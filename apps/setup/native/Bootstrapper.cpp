#include <windows.h>

#include <msxml6.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>

#include <dutil.h>

#include <dictutil.h>
#include <strutil.h>

#include <BalBaseBootstrapperApplication.h>
#include <BalBaseBootstrapperApplicationProc.h>

#include "../SetupBridge.h"
#include "../SetupInstallPolicy.h"

#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace exosnap::setup;
constexpr UINT DetectMessage = WM_APP + 1;
constexpr UINT PlanMessage = WM_APP + 2;
constexpr UINT ApplyMessage = WM_APP + 3;
constexpr UINT QuitMessage = WM_APP + 4;
constexpr UINT LaunchMessage = WM_APP + 5;

struct InstallRecord {
    bool valid = true;
    bool present = false;
    bool setup_managed = false;
    std::wstring path;
    std::optional<std::wstring> owner;
};

bool ReadString(HKEY key, const wchar_t* name, std::wstring& value, bool* present = nullptr) {
    if (present)
        *present = false;
    value.assign(32768, L'\0');
    DWORD bytes = static_cast<DWORD>(value.size() * sizeof(wchar_t));
    DWORD type = 0;
    const auto status = RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<LPBYTE>(value.data()), &bytes);
    if (status == ERROR_FILE_NOT_FOUND) {
        value.clear();
        return true;
    }
    if (status != ERROR_SUCCESS || type != REG_SZ || bytes == 0 || bytes % sizeof(wchar_t) != 0 ||
        bytes > value.size() * sizeof(wchar_t) || value[bytes / sizeof(wchar_t) - 1] != L'\0')
        return false;
    if (present)
        *present = true;
    value.resize(bytes / sizeof(wchar_t));
    while (!value.empty() && value.back() == L'\0')
        value.pop_back();
    return value.find(L'\0') == std::wstring::npos;
}

InstallRecord ReadInstallRecord(HKEY root, const wchar_t* path) {
    HKEY key = nullptr;
    const auto opened = RegOpenKeyExW(root, path, 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key);
    if (opened == ERROR_FILE_NOT_FOUND || opened == ERROR_PATH_NOT_FOUND)
        return {};
    if (opened != ERROR_SUCCESS)
        return {false};
    DWORD marker = 0, bytes = sizeof(marker), type = 0;
    const auto status = RegQueryValueExW(key, L"installed", nullptr, &type, reinterpret_cast<LPBYTE>(&marker), &bytes);
    InstallRecord record;
    if (status != ERROR_FILE_NOT_FOUND) {
        record.valid = status == ERROR_SUCCESS && type == REG_DWORD && bytes == sizeof(marker) && marker == 1;
        record.present = record.valid;
    }
    std::wstring managed;
    std::wstring owner;
    bool ownerPresent = false;
    record.valid = record.valid && ReadString(key, L"InstallPath", record.path) &&
                   ReadString(key, L"SetupManaged", managed) &&
                   ReadString(key, L"DistributionOwner", owner, &ownerPresent);
    record.setup_managed = managed == L"1";
    if (ownerPresent)
        record.owner = std::move(owner);
    RegCloseKey(key);
    return record;
}

bool IsHiddenMsi(const exosnap::update::MsiProductRegistration& product) {
    const auto key = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\" + product.product_code;
    DWORD hidden = 0;
    DWORD bytes = sizeof(hidden);
    const auto hive =
        product.scope == exosnap::update::MsiInstallScope::Machine ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
    return RegGetValueW(hive, key.c_str(), L"SystemComponent", RRF_RT_REG_DWORD | RRF_SUBKEY_WOW6464KEY, nullptr,
                        &hidden, &bytes) == ERROR_SUCCESS &&
           bytes == sizeof(hidden) && hidden == 1;
}

bool IsUnelevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return false;
    TOKEN_ELEVATION elevation{};
    DWORD bytes = 0;
    const bool result =
        GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &bytes) && !elevation.TokenIsElevated;
    CloseHandle(token);
    return result;
}

bool RemoveLocalData() {
    if (!IsUnelevated())
        return false;
    PWSTR local = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local)))
        return false;
    const auto target = std::filesystem::path(local) / L"ExoSnap";
    CoTaskMemFree(local);
    const auto attributes = GetFileAttributesW(target.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const auto error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
    }
    if (!(attributes & FILE_ATTRIBUTE_DIRECTORY) || (attributes & FILE_ATTRIBUTE_REPARSE_POINT))
        return false;
    std::error_code error;
    (void)std::filesystem::remove_all(target, error);
    return !error;
}

class Bootstrapper final : public CBalBaseBootstrapperApplication {
  public:
    Bootstrapper(IBootstrapperEngine* engine, const BOOTSTRAPPER_COMMAND& command)
        : CBalBaseBootstrapperApplication(engine), engine_(engine), action_(command.action), display_(command.display),
          workingDirectory_(command.wzBootstrapperWorkingFolder),
          host_{this,
                nullptr,
                nullptr,
                nullptr,
                nullptr,
                command.display == BOOTSTRAPPER_DISPLAY_PASSIVE ||
                    (command.action != BOOTSTRAPPER_ACTION_INSTALL && command.action != BOOTSTRAPPER_ACTION_MODIFY &&
                     command.action != BOOTSTRAPPER_ACTION_REPAIR && command.action != BOOTSTRAPPER_ACTION_UNINSTALL),
                command.action == BOOTSTRAPPER_ACTION_UNINSTALL,
                command.action == BOOTSTRAPPER_ACTION_REPAIR,
                IsUnelevated(),
                Subscribe,
                Detect,
                Apply,
                Cancel,
                Quit,
                Launch,
                Restart} {
        version_ = Variable(L"WixBundleVersion");
        logPath_ = Variable(L"WixBundleLog");
        machineScope_ = Variable(L"ExoSnapScope") == L"machine";
        wchar_t path[32768]{};
        SIZE_T length = _countof(path);
        if (SUCCEEDED(engine_->FormatString(machineScope_ ? L"[ProgramFiles64Folder]ExoSnap"
                                                          : L"[LocalAppDataFolder]Programs\\ExoSnap",
                                            path, &length))) {
            installPath_ = path;
        }
        host_.version = version_.c_str();
        host_.log_path = logPath_.c_str();
        defaultInstallPath_ = installPath_;
        host_.install_path = defaultInstallPath_.c_str();
        host_.runtime_path = workingDirectory_.c_str();
    }

    ~Bootstrapper() override {
        if (worker_.joinable()) {
            PostThreadMessageW(workerId_, WM_QUIT, 0, 0);
            worker_.join();
        }
        if (ui_.joinable()) {
            ui_.join();
        }
    }

    STDMETHODIMP OnStartup() override {
        worker_ = std::thread([this] { Run(); });
        return S_OK;
    }

    STDMETHODIMP OnShutdown(BOOTSTRAPPER_SHUTDOWN_ACTION* action) override {
        *action = restartRequested_ ? BOOTSTRAPPER_SHUTDOWN_ACTION_RESTART : BOOTSTRAPPER_SHUTDOWN_ACTION_NONE;
        PostThreadMessageW(workerId_, WM_QUIT, 0, 0);
        return S_OK;
    }

    STDMETHODIMP OnDetectPackageComplete(LPCWSTR id, HRESULT status, BOOTSTRAPPER_PACKAGE_STATE state, BOOL) override {
        if (SUCCEEDED(status) && wcscmp(id, L"VCRedistX64") == 0)
            runtimeRequired_ = state != BOOTSTRAPPER_PACKAGE_STATE_PRESENT;
        if (SUCCEEDED(status) && wcscmp(id, L"ExoSnapMsi") == 0) {
            installed_ = state == BOOTSTRAPPER_PACKAGE_STATE_PRESENT;
        }
        return S_OK;
    }

    STDMETHODIMP OnDetectRelatedBundle(LPCWSTR, BOOTSTRAPPER_RELATION_TYPE relation, LPCWSTR, BOOL, LPCWSTR version,
                                       BOOL, BOOL*) override {
        if (relation == BOOTSTRAPPER_RELATION_UPGRADE) {
            relatedSetup_ = true;
            RememberPreviousVersion(version);
        }
        return S_OK;
    }

    STDMETHODIMP OnDetectRelatedMsiPackage(LPCWSTR id, LPCWSTR productCode, LPCWSTR upgradeCode, BOOL perMachine,
                                           LPCWSTR version, BOOTSTRAPPER_RELATED_OPERATION operation, BOOL*) override {
        if (wcscmp(id, L"ExoSnapMsi") == 0) {
            const auto expectedUpgrade =
                machineScope_ ? exosnap::update::kMachineMsiUpgradeCode : exosnap::update::kUserMsiUpgradeCode;
            if (!productCode || !*productCode || !upgradeCode || _wcsicmp(upgradeCode, expectedUpgrade) != 0 ||
                (perMachine != FALSE) != machineScope_) {
                invalidMsiDetection_ = true;
            } else {
                relatedMsiProducts_.emplace_back(productCode);
            }
            if (operation == BOOTSTRAPPER_RELATED_OPERATION_MAJOR_UPGRADE)
                RememberPreviousVersion(version);
        }
        return S_OK;
    }

    STDMETHODIMP OnDetectComplete(HRESULT status, BOOL) override {
        if (FAILED(status)) {
            Finish(status, false);
            return S_OK;
        }
        detectedInstallation_ = ReadInstallation();
        if (const auto admitted = ValidateInstallation(detectedInstallation_); FAILED(admitted)) {
            Finish(admitted, false);
            return S_OK;
        }
        if (detectedInstallation_.product)
            installPath_ = detectedInstallation_.product->install_dir;
        Emit(SetupEventKind::Detected, status, 0, installPath_.c_str());
        if (display_ != BOOTSTRAPPER_DISPLAY_FULL ||
            (action_ != BOOTSTRAPPER_ACTION_INSTALL && action_ != BOOTSTRAPPER_ACTION_MODIFY &&
             action_ != BOOTSTRAPPER_ACTION_REPAIR && action_ != BOOTSTRAPPER_ACTION_UNINSTALL)) {
            PostThreadMessageW(workerId_, PlanMessage, 0, 0);
        }
        return S_OK;
    }

    STDMETHODIMP OnPlanMsiPackage(LPCWSTR id, BOOL execute, BOOTSTRAPPER_ACTION_STATE action,
                                  BOOTSTRAPPER_MSI_FILE_VERSIONING recommended, BOOL* cancel,
                                  BURN_MSI_PROPERTY* property, INSTALLUILEVEL* ui, BOOL* disableExternalUi,
                                  BOOTSTRAPPER_MSI_FILE_VERSIONING* versioning) override {
        const auto result = CBalBaseBootstrapperApplication::OnPlanMsiPackage(
            id, execute, action, recommended, cancel, property, ui, disableExternalUi, versioning);
        if (SUCCEEDED(result) && execute && action == BOOTSTRAPPER_ACTION_STATE_REPAIR &&
            wcscmp(id, L"ExoSnapMsi") == 0)
            *versioning = BOOTSTRAPPER_MSI_FILE_VERSIONING_ALL;
        return result;
    }

    STDMETHODIMP OnPlanComplete(HRESULT status) override {
        if (FAILED(status)) {
            Finish(status, false);
        } else {
            PostThreadMessageW(workerId_, ApplyMessage, 0, 0);
        }
        return S_OK;
    }

    STDMETHODIMP OnApplyBegin(DWORD, BOOL* cancel) override {
        canCancel_ = true;
        *cancel |= cancelRequested_.load() ? TRUE : FALSE;
        Emit(SetupEventKind::Applying);
        return S_OK;
    }

    STDMETHODIMP OnCacheAcquireProgress(LPCWSTR, LPCWSTR, DWORD64, DWORD64, DWORD, BOOL* cancel) override {
        // Only OnProgress reports whole-bundle progress. Cache percentages use a different denominator.
        *cancel |= canCancel_ && cancelRequested_;
        return S_OK;
    }

    STDMETHODIMP OnProgress(DWORD, DWORD overall, BOOL* cancel) override {
        *cancel |= canCancel_ && cancelRequested_;
        Emit(SetupEventKind::Progress, S_OK, overall);
        return S_OK;
    }

    STDMETHODIMP OnExecuteBegin(DWORD, BOOL* cancel) override {
        *cancel |= cancelRequested_.load() ? TRUE : FALSE;
        canCancel_ = false;
        Emit(SetupEventKind::Applying);
        return S_OK;
    }

    STDMETHODIMP OnExecutePackageBegin(LPCWSTR id, BOOL, BOOTSTRAPPER_ACTION_STATE, INSTALLUILEVEL, BOOL,
                                       BOOL*) override {
        Emit(SetupEventKind::PackageBegin, S_OK, 0, id);
        return S_OK;
    }

    STDMETHODIMP OnExecuteFilesInUse(LPCWSTR, DWORD count, LPCWSTR* files, int, BOOTSTRAPPER_FILES_IN_USE_TYPE source,
                                     int* result) override {
        std::wstring names;
        for (DWORD index = 0; index < count; ++index) {
            if (!names.empty()) {
                names += L"\n";
            }
            names += files[index];
        }
        engine_->Log(
            BOOTSTRAPPER_LOG_LEVEL_ERROR,
            L"Setup cannot continue while application files are in use. Close the applications and run Setup again.");
        Emit(SetupEventKind::FilesInUse, HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION), 0, names.c_str());
        // Restart Manager's IDOK would close applications that may still be recording.
        *result = source == BOOTSTRAPPER_FILES_IN_USE_TYPE_MSI ? IDABORT : IDCANCEL;
        return S_OK;
    }

    STDMETHODIMP OnExecutePackageComplete(LPCWSTR id, HRESULT status, BOOTSTRAPPER_APPLY_RESTART,
                                          BOOTSTRAPPER_EXECUTEPACKAGECOMPLETE_ACTION,
                                          BOOTSTRAPPER_EXECUTEPACKAGECOMPLETE_ACTION* action) override {
        *action = BOOTSTRAPPER_EXECUTEPACKAGECOMPLETE_ACTION_NONE;
        Emit(SetupEventKind::PackageComplete, status, 0, id);
        return S_OK;
    }

    STDMETHODIMP OnError(BOOTSTRAPPER_ERROR_TYPE, LPCWSTR, DWORD code, LPCWSTR text, DWORD, DWORD, LPCWSTR*,
                         int recommendation, int* result) override {
        *result = recommendation;
        Emit(SetupEventKind::Error, HRESULT_FROM_WIN32(code), 0, text);
        return S_OK;
    }

    STDMETHODIMP OnApplyComplete(HRESULT status, BOOTSTRAPPER_APPLY_RESTART restart, BOOTSTRAPPER_APPLYCOMPLETE_ACTION,
                                 BOOTSTRAPPER_APPLYCOMPLETE_ACTION* action) override {
        *action = BOOTSTRAPPER_APPLYCOMPLETE_ACTION_NONE;
        Finish(status, restart != BOOTSTRAPPER_APPLY_RESTART_NONE);
        return S_OK;
    }

  private:
    struct ApplyRequest {
        SetupAction action;
        bool desktopShortcut;
        bool removeUserData;
        HWND window;
    };

    std::wstring Variable(LPCWSTR name) {
        wchar_t value[32768]{};
        SIZE_T length = _countof(value);
        return SUCCEEDED(engine_->GetVariableString(name, value, &length)) ? value : L"";
    }

    SetupInstallation ReadInstallation() {
        using namespace exosnap::update;
        if (invalidMsiDetection_)
            return {};
        const auto user = ReadInstallRecord(HKEY_CURRENT_USER, L"Software\\ExoSnap");
        const auto machine = ReadInstallRecord(HKEY_LOCAL_MACHINE, L"Software\\ExoSnap");
        const auto legacyMachine = ReadInstallRecord(HKEY_LOCAL_MACHINE, L"Software\\Codexo\\ExoSnap");
        const auto legacyUser = ReadInstallRecord(HKEY_CURRENT_USER, L"Software\\Codexo\\ExoSnap");
        if (!user.valid || !machine.valid || !legacyMachine.valid || !legacyUser.valid)
            return {};
        const bool uninstall = action_ == BOOTSTRAPPER_ACTION_UNINSTALL;
        if (!uninstall &&
            (machineScope_ ? (user.present || legacyUser.present) : (machine.present || legacyMachine.present)))
            return {SetupInstallationKind::OtherScope, {}};
        const auto& current = machineScope_ ? machine : user;
        const auto& legacy = machineScope_ ? legacyMachine : legacyUser;
        const auto registrations = ReadMsiRegistrations();
        auto selected = SelectSetupInstallation(
            registrations, machineScope_ ? MsiInstallScope::Machine : MsiInstallScope::User, uninstall,
            current.present || legacy.present || installed_ || !relatedMsiProducts_.empty());
        if (!selected.product)
            return selected;
        const auto& product = *selected.product;
        const bool existingMaintenance = installed_ || uninstall || action_ == BOOTSTRAPPER_ACTION_REPAIR;
        for (const auto& related : relatedMsiProducts_) {
            if (_wcsicmp(related.c_str(), product.product_code.c_str()) != 0)
                return {};
        }
        const InstallRecord* matchingRecord = nullptr;
        for (const auto* record : {&current, &legacy}) {
            if (record->path.empty()) {
                if (!SetupMayMaintainOwner(record->owner, existingMaintenance))
                    return {SetupInstallationKind::ExternalOwner, {}};
                continue;
            }
            const auto match = MatchMsiRegistration(registrations, record->path);
            if (match.kind == MsiRegistrationMatchKind::Present && SameMsiRegistration(*match.product, product)) {
                matchingRecord = record;
                break;
            }
        }
        if ((!current.path.empty() || !legacy.path.empty()) && !matchingRecord)
            return {};
        if (matchingRecord && !SetupMayMaintainOwner(matchingRecord->owner, existingMaintenance))
            return {SetupInstallationKind::ExternalOwner, {}};

        // The installed bundle (or a related bundle with this fixed UpgradeCode)
        // and the actual hidden MSI establish the maintenance owner. A writable
        // SetupManaged marker alone must not make a raw MSI into a Burn install.
        LONGLONG bundleInstalled = 0;
        const bool ownBundle =
            SUCCEEDED(engine_->GetVariableNumeric(L"WixBundleInstalled", &bundleInstalled)) && bundleInstalled != 0;
        if ((!ownBundle && !relatedSetup_) || !IsHiddenMsi(product))
            return {SetupInstallationKind::ExternalOwner, {}};
        return selected;
    }

    HRESULT ValidateInstallation(const SetupInstallation& installation) {
        if (installation.kind == SetupInstallationKind::Fresh || installation.kind == SetupInstallationKind::Registered)
            return S_OK;
        LPCWSTR message = L"Windows Installer could not confirm the existing ExoSnap product, scope and location. "
                          L"Use its registered installer to repair or remove it.";
        if (installation.kind == SetupInstallationKind::OtherScope)
            message = machineScope_ ? L"ExoSnap is installed for this user. Use the current-user Setup."
                                    : L"ExoSnap is installed for all users. Use Setup-AllUsers.exe.";
        else if (installation.kind == SetupInstallationKind::ExternalOwner)
            message = L"This installation is maintained by an MSI installer or package manager. Use that installer "
                      L"to maintain it.";
        const auto failure = HRESULT_FROM_WIN32(ERROR_PRODUCT_VERSION);
        engine_->Log(BOOTSTRAPPER_LOG_LEVEL_ERROR, message);
        Emit(SetupEventKind::Error, failure, 0, message);
        return failure;
    }

    HRESULT RecheckInstallation() {
        const auto current = ReadInstallation();
        const auto status = ValidateInstallation(current);
        if (FAILED(status))
            return status;
        if (SameSetupInstallation(detectedInstallation_, current))
            return S_OK;
        return ValidateInstallation({});
    }

    void RememberPreviousVersion(LPCWSTR version) {
        int comparison = 0;
        if (version && SUCCEEDED(engine_->CompareVersions(version, version_.c_str(), &comparison)) && comparison < 0) {
            if (previousVersion_.empty() ||
                (SUCCEEDED(engine_->CompareVersions(version, previousVersion_.c_str(), &comparison)) &&
                 comparison > 0)) {
                previousVersion_ = version;
            }
        }
    }

    void Emit(SetupEventKind kind, HRESULT status = S_OK, DWORD progress = 0, LPCWSTR text = nullptr,
              bool restart = false) {
        std::lock_guard lock(callbackMutex_);
        if (callback_) {
            const SetupEvent event{kind,
                                   status,
                                   progress,
                                   installed_,
                                   restart,
                                   canCancel_,
                                   text,
                                   installed_                 ? version_.c_str()
                                   : previousVersion_.empty() ? nullptr
                                                              : previousVersion_.c_str(),
                                   machineScope_,
                                   runtimeRequired_,
                                   dataCleanupFailed_};
            callback_(callbackContext_, &event);
        }
    }

    void Finish(HRESULT status, bool restart) {
        if (SUCCEEDED(status) && action_ == BOOTSTRAPPER_ACTION_UNINSTALL && removeUserData_)
            dataCleanupFailed_ = !RemoveLocalData();
        canCancel_ = false;
        busy_ = false;
        exitCode_ = FAILED(status) ? (HRESULT_FACILITY(status) == FACILITY_WIN32 ? HRESULT_CODE(status)
                                                                                 : static_cast<DWORD>(status))
                    : restart      ? ERROR_SUCCESS_REBOOT_REQUIRED
                                   : ERROR_SUCCESS;
        Emit(SetupEventKind::Completed, status, SUCCEEDED(status) ? 100 : 0, nullptr, restart);
        if (display_ == BOOTSTRAPPER_DISPLAY_NONE || display_ == BOOTSTRAPPER_DISPLAY_EMBEDDED) {
            PostThreadMessageW(workerId_, QuitMessage, exitCode_, 0);
        }
    }

    void LaunchFailed(HRESULT status) {
        const auto text = L"exosnap.exe (" + std::to_wstring(HRESULT_CODE(status)) + L")";
        Emit(SetupEventKind::Error, status, 0, text.c_str());
    }

    void Run() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        MSG message{};
        PeekMessageW(&message, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
        workerId_ = GetCurrentThreadId();
        HWND applyOwner = nullptr;
        if (display_ == BOOTSTRAPPER_DISPLAY_NONE || display_ == BOOTSTRAPPER_DISPLAY_EMBEDDED) {
            PostThreadMessageW(workerId_, DetectMessage, 0, 0);
        } else {
            ui_ = std::thread([this] { RunUi(); });
        }
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            HRESULT status = S_OK;
            switch (message.message) {
            case DetectMessage:
                status = engine_->Detect(window_);
                break;
            case PlanMessage: {
                std::unique_ptr<ApplyRequest> request;
                {
                    std::lock_guard lock(requestMutex_);
                    request = std::move(pendingRequest_);
                    busy_ = true;
                }
                if (request) {
                    action_ = request->action == SetupAction::Uninstall ? BOOTSTRAPPER_ACTION_UNINSTALL
                              : request->action == SetupAction::Repair  ? BOOTSTRAPPER_ACTION_REPAIR
                                                                        : BOOTSTRAPPER_ACTION_INSTALL;
                    window_ = request->window;
                    status = engine_->SetVariableNumeric(L"ExoSnapDesktopShortcut", request->desktopShortcut);
                    removeUserData_ =
                        action_ == BOOTSTRAPPER_ACTION_UNINSTALL && request->removeUserData && host_.allow_data_cleanup;
                }
                if (SUCCEEDED(status))
                    status = RecheckInstallation();
                if (SUCCEEDED(status)) {
                    status = engine_->Plan(action_);
                }
                break;
            }
            case ApplyMessage:
                status = RecheckInstallation();
                if (FAILED(status))
                    break;
                // Burn requires an owner throughout Apply, including automatically planned actions.
                if (!window_ && !applyOwner) {
                    applyOwner = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr,
                                                 GetModuleHandleW(nullptr), nullptr);
                    if (!applyOwner) {
                        const auto error = GetLastError();
                        status = HRESULT_FROM_WIN32(error ? error : ERROR_GEN_FAILURE);
                        break;
                    }
                }
                status = engine_->Apply(window_ ? window_ : applyOwner);
                break;
            case LaunchMessage: {
                const auto executable = installPath_ + L"\\ExoSnap.exe";
                const auto result = reinterpret_cast<INT_PTR>(ShellExecuteW(reinterpret_cast<HWND>(message.wParam),
                                                                            L"open", executable.c_str(), nullptr,
                                                                            installPath_.c_str(), SW_SHOWNORMAL));
                if (result <= 32) {
                    LaunchFailed(HRESULT_FROM_WIN32(result ? static_cast<DWORD>(result) : ERROR_GEN_FAILURE));
                }
                break;
            }
            case QuitMessage:
                if (!busy_ && !quitting_) {
                    quitting_ = true;
                    engine_->Quit(message.wParam ? static_cast<DWORD>(message.wParam) : exitCode_.load());
                }
                break;
            default:
                TranslateMessage(&message);
                DispatchMessageW(&message);
                break;
            }
            if (FAILED(status)) {
                Finish(status, false);
            }
        }
        if (applyOwner) {
            DestroyWindow(applyOwner);
        }
        CoUninitialize();
    }

    void RunUi() {
        // Burn extracts every private dependency before the first dynamic-CRT DLL is loaded.
        SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32 | LOAD_LIBRARY_SEARCH_USER_DIRS);
        const auto directory = AddDllDirectory(workingDirectory_.c_str());
        const auto dllPath = workingDirectory_ + L"\\exosnap-setup-ui.dll";
        // QML's process-wide type registry needs the UI module's metadata through shutdown.
        const auto module = LoadLibraryExW(dllPath.c_str(), nullptr,
                                           LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32 |
                                               LOAD_LIBRARY_SEARCH_USER_DIRS);
        const auto run = module ? reinterpret_cast<RunSetupUi>(GetProcAddress(module, "RunSetupUi")) : nullptr;
        if (run) {
            engine_->CloseSplashScreen();
            const auto result = run(&host_);
            Subscribe(this, nullptr, nullptr);
            PostThreadMessageW(workerId_, QuitMessage, result, 0);
        } else {
            engine_->Log(BOOTSTRAPPER_LOG_LEVEL_ERROR, L"Cannot load the private Setup UI runtime.");
            PostThreadMessageW(workerId_, QuitMessage, ERROR_DLL_INIT_FAILED, 0);
        }
        if (directory) {
            RemoveDllDirectory(directory);
        }
    }

    static void Subscribe(void* context, SetupEventCallback callback, void* callbackContext) {
        auto& self = *static_cast<Bootstrapper*>(context);
        std::lock_guard lock(self.callbackMutex_);
        self.callback_ = callback;
        self.callbackContext_ = callbackContext;
    }
    static void Detect(void* context) {
        auto& self = *static_cast<Bootstrapper*>(context);
        PostThreadMessageW(self.workerId_, DetectMessage, 0, 0);
    }
    static void Apply(void* context, SetupAction action, bool shortcut, bool remove, std::uintptr_t window) {
        auto& self = *static_cast<Bootstrapper*>(context);
        HRESULT status = S_OK;
        {
            std::lock_guard lock(self.requestMutex_);
            if (self.busy_ || self.pendingRequest_) {
                return;
            }
            self.pendingRequest_ =
                std::make_unique<ApplyRequest>(ApplyRequest{action, shortcut, remove, reinterpret_cast<HWND>(window)});
            self.busy_ = true;
            self.cancelRequested_ = false;
            if (!PostThreadMessageW(self.workerId_, PlanMessage, 0, 0)) {
                const auto error = GetLastError();
                status = HRESULT_FROM_WIN32(error ? error : ERROR_GEN_FAILURE);
                self.pendingRequest_.reset();
            }
        }
        if (FAILED(status)) {
            self.Finish(status, false);
        }
    }
    static void Cancel(void* context) {
        auto& self = *static_cast<Bootstrapper*>(context);
        if (self.canCancel_) {
            self.cancelRequested_ = true;
        }
    }
    static void Quit(void* context, std::uint32_t code) {
        auto& self = *static_cast<Bootstrapper*>(context);
        PostThreadMessageW(self.workerId_, QuitMessage, code, 0);
    }
    static void Launch(void* context, std::uintptr_t window) {
        auto& self = *static_cast<Bootstrapper*>(context);
        PostThreadMessageW(self.workerId_, LaunchMessage, window, 0);
    }
    static void Restart(void* context) {
        auto& self = *static_cast<Bootstrapper*>(context);
        if (!self.busy_ && self.exitCode_ == ERROR_SUCCESS_REBOOT_REQUIRED) {
            self.restartRequested_ = true;
            PostThreadMessageW(self.workerId_, QuitMessage, ERROR_SUCCESS_REBOOT_REQUIRED, 0);
        }
    }

    IBootstrapperEngine* engine_;
    BOOTSTRAPPER_ACTION action_;
    BOOTSTRAPPER_DISPLAY display_;
    bool machineScope_ = false, runtimeRequired_ = false;
    bool relatedSetup_ = false, removeUserData_ = false, dataCleanupFailed_ = false;
    bool invalidMsiDetection_ = false;
    SetupInstallation detectedInstallation_;
    std::vector<std::wstring> relatedMsiProducts_;
    std::wstring defaultInstallPath_;
    std::wstring workingDirectory_, version_, logPath_, installPath_, previousVersion_;
    SetupHost host_;
    std::thread worker_, ui_;
    DWORD workerId_ = 0;
    HWND window_ = nullptr;
    bool quitting_ = false;
    std::atomic<bool> busy_{false}, canCancel_{false}, cancelRequested_{false}, installed_{false};
    std::atomic<DWORD> exitCode_{0};
    std::atomic<bool> restartRequested_{false};
    std::mutex callbackMutex_;
    std::mutex requestMutex_;
    std::unique_ptr<ApplyRequest> pendingRequest_;
    SetupEventCallback callback_ = nullptr;
    void* callbackContext_ = nullptr;
};

Bootstrapper* application = nullptr;
} // namespace

extern "C" __declspec(dllexport) HRESULT WINAPI BootstrapperApplicationCreate(const BOOTSTRAPPER_CREATE_ARGS* args,
                                                                              BOOTSTRAPPER_CREATE_RESULTS* results) {
    IBootstrapperEngine* engine = nullptr;
    const auto status = BalInitializeFromCreateArgs(args, &engine);
    if (FAILED(status)) {
        return status;
    }
    application = new (std::nothrow) Bootstrapper(engine, *args->pCommand);
    engine->Release();
    if (!application) {
        BalUninitialize();
        return E_OUTOFMEMORY;
    }
    const auto initialized = application->Initialize(args);
    if (FAILED(initialized)) {
        application->Release();
        application = nullptr;
        BalUninitialize();
        return initialized;
    }
    results->pfnBootstrapperApplicationProc = BalBaseBootstrapperApplicationProc;
    results->pvBootstrapperApplicationProcContext = static_cast<IBootstrapperApplication*>(application);
    return S_OK;
}

extern "C" __declspec(dllexport) void WINAPI BootstrapperApplicationDestroy(const BOOTSTRAPPER_DESTROY_ARGS*,
                                                                            BOOTSTRAPPER_DESTROY_RESULTS*) {
    if (application) {
        application->Release();
        application = nullptr;
    }
    BalUninitialize();
}

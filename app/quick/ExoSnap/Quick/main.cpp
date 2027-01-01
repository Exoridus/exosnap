#include <exosnap/engine/performance_measurements.h>
#include <gamepad/gamepad.h>
// Not inside the EXOSNAP_ENABLE_AUTO_RECORD_HARNESS block below, and that is
// the whole contract: --pseudo-localize is armed by argv and by nothing else
// (see PseudoLocalization.h), so its translator has to exist in every
// configuration the product ships. Its sources are added to the target
// unconditionally for the same reason; a harness-gated include here compiled in
// Debug and broke Release, where the gate is off.
#include "PseudoLocalization.h"
#include "QuickApplication.h"
#include "QuickLiveVerifySource.h"
#include "QuickWindowGeometry.h"
#include "i18n/Language.h"
#include "settings/AppSettingsStore.h"
#include "settings/ConfigPaths.h"
#if defined(EXOSNAP_ENABLE_AUTO_RECORD_HARNESS)
#include "NotificationsAdapter.h"
#include "QuickAutoEditHarness.h"
#include "QuickAutoRecordHarness.h"
#include "auto_record/AutoRecordHarness.h"
#include <QtQml/qqmldebug.h>
#endif
#include "bootstrap/ProductionBootstrap.h"
#include "cli/CommandLineFlags.h"
#include "diagnostics/AppLog.h"
#include "diagnostics/NativeWindowFacts.h"
#include "diagnostics/StartupClock.h"
#include "live_verify/LiveVerifyCommandPolicy.h"
#include "live_verify/LiveVerifyControlServer.h"
#include "live_verify/LiveVerifyOptions.h"
#include "observability/WindowIdentity.h"
#include "services/RecordingCoordinator.h"
#include "services/UpdateFeedOverride.h"
#include "services/VerifyReinstallMode.h"

// QApplication, not QGuiApplication: QSystemTrayIcon is a Qt Widgets type and
// refuses to construct without a QApplication. That single dependency is the
// documented, intentional remainder of Qt6::Widgets in the Quick frontend (Qt
// offers no Quick-native tray icon, and a hand-rolled Shell_NotifyIcon is
// post-1.0). Everything the application draws is still Qt Quick.
#include <QApplication>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QGuiApplication>
#include <QIcon>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMessageBox>
#include <QMetaMethod>
#include <QMetaProperty>
#include <QPainter>
#include <QQmlListReference>
#include <QQuickItem>
#include <QQuickItemGrabResult>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QSGRendererInterface>
#include <QScopeGuard>
#include <QScreen>
#include <QSet>
#include <QSize>
#include <QStringList>
#include <QTextStream>
#include <QTimer>
#include <QVariantMap>
#include <exosnap/engine/gpu_surface_inventory.h>

#include <capability/audio_ui_state.h>

#include <QFile>

#include <dxgi1_2.h>
#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <functional>
#include <memory>
#include <utility>

namespace {

// A rejected command line has to reach the person or script that typed it. This
// is a GUI-subsystem binary, so qCritical alone lands in the log and nowhere the
// caller can see -- an explicit rejection the caller cannot read is barely better
// than a silent one. stdout is where the harness already prints its result line.
void reportStartupError(const QString& message) {
    QTextStream(stdout) << message << Qt::endl;
    qCritical().noquote() << message;
}

QString visualOutputPath(const QStringList& arguments) {
    const int option_index = arguments.indexOf(QStringLiteral("--visual-test"));
    if (option_index < 0 || option_index + 1 >= arguments.size())
        return {};
    return arguments.at(option_index + 1);
}

QSize visualWindowSize(const QStringList& arguments) {
    const int option_index = arguments.indexOf(QStringLiteral("--visual-test-size"));
    if (option_index < 0 || option_index + 1 >= arguments.size())
        return {};
    const QStringList dimensions = arguments.at(option_index + 1).split(QLatin1Char('x'));
    if (dimensions.size() != 2)
        return {};
    bool width_ok = false;
    bool height_ok = false;
    const int width = dimensions.at(0).toInt(&width_ok);
    const int height = dimensions.at(1).toInt(&height_ok);
    return width_ok && height_ok && width > 0 && height > 0 ? QSize(width, height) : QSize{};
}

// Delay before a --visual-test capture fires. The default is enough for a page
// whose content is ready at load, but areas that hydrate asynchronously (the
// Device adapter scan, the Diagnostics self-test) would otherwise be
// photographed mid-flight on a slower machine — the capture would silently show
// a "Scanning…" state and still exit 0. Reviewers need that wait to be a stated
// number, not a coincidence, so it is an explicit option.
int visualCaptureDelayMs(const QStringList& arguments) {
    constexpr int kDefaultCaptureDelayMs = 400;
    // Scrolling to the end of Settings is not ready at 400 ms: the page is
    // loader-built, its two breakpoint compositions settle afterwards, and the
    // pinning timer only then has a content height to scroll to. Measured on
    // this tree, 400 ms photographs the TOP of the page — which is what the flag
    // did silently before, so nobody noticed the cards below the fold were never
    // in the sweep. An explicit --visual-delay-ms still wins over this.
    constexpr int kSettingsBottomCaptureDelayMs = 2000;
    // A dialog has the same problem from the other end: the surface that owns it
    // is loader-built, so the open call cannot fire until the page exists.
    const int default_delay_ms = arguments.contains(QStringLiteral("--settings-visual-bottom")) ||
                                         arguments.contains(QStringLiteral("--visual-scroll")) ||
                                         arguments.contains(QStringLiteral("--visual-dialog"))
                                     ? kSettingsBottomCaptureDelayMs
                                     : kDefaultCaptureDelayMs;
    const int option_index = arguments.indexOf(QStringLiteral("--visual-delay-ms"));
    if (option_index < 0 || option_index + 1 >= arguments.size())
        return default_delay_ms;
    bool delay_ok = false;
    const int delay_ms = arguments.at(option_index + 1).toInt(&delay_ok);
    return delay_ok && delay_ms >= 0 ? delay_ms : default_delay_ms;
}

// Visual captures fail if the requested surface never becomes ready. A valid
// shell image cannot stand in for an absent page, dialog or asynchronous seed.
void waitForVisualCondition(QCoreApplication& app, const QString& surface, int timeout_ms,
                            std::function<bool(QString&)> ready, std::function<void()> then) {
    auto* timer = new QTimer(&app);
    timer->setInterval(20);
    auto deadline = std::make_shared<QElapsedTimer>();
    deadline->start();
    QObject::connect(timer, &QTimer::timeout, &app,
                     [&app, timer, deadline, surface, timeout_ms, ready = std::move(ready), then = std::move(then)]() {
                         QString error;
                         const bool reached = ready(error);
                         if (reached || !error.isEmpty() || deadline->hasExpired(timeout_ms)) {
                             timer->stop();
                             timer->deleteLater();
                             if (reached) {
                                 then();
                                 return;
                             }
                             reportStartupError(
                                 QStringLiteral("--visual-test: %1: %2")
                                     .arg(surface, error.isEmpty() ? QStringLiteral("readiness timed out") : error));
                             app.exit(2);
                         }
                     });
    timer->start();
}

void waitForActiveDestinationReady(QCoreApplication& app, QQuickWindow* root_window, int timeout_ms,
                                   std::function<void()> then) {
    waitForVisualCondition(
        app, QStringLiteral("active page"), timeout_ms,
        [root_window](QString& error) {
            QObject* shell =
                root_window != nullptr ? root_window->findChild<QObject*>(QStringLiteral("quickAppShell")) : nullptr;
            if (shell == nullptr) {
                error = QStringLiteral("application shell is unavailable");
                return false;
            }
            return shell->property("activeDestinationReady").toBool();
        },
        std::move(then));
}

bool hasVisiblePopup(QObject* root, const char* type) {
    if (root == nullptr)
        return false;
    for (QObject* candidate : root->findChildren<QObject*>()) {
        if (candidate->inherits(type) && candidate->property("visible").toBool())
            return true;
    }
    return false;
}

// Scratch config directory a harness run is isolated into. Distinct per harness
// family so a visual capture and an HWND audit cannot leave each other's
// synthetic settings behind, matching the Widgets entry point's three dirs.
QString harnessConfigId(const QStringList& arguments) {
    if (arguments.contains(QStringLiteral("--visual-test")))
        return QStringLiteral("quick-visual-test");
    if (arguments.contains(QStringLiteral("--hwnd-audit")))
        return QStringLiteral("quick-hwnd-audit");
    if (arguments.contains(QStringLiteral("--window-maximize-cycle")))
        return QStringLiteral("quick-window-cycle");
    if (arguments.contains(QStringLiteral("--cursor-audit")))
        return QStringLiteral("quick-cursor-audit");
    if (arguments.contains(QStringLiteral("--auto-record")))
        return QStringLiteral("quick-auto-record");
    if (arguments.contains(QStringLiteral("--auto-edit")))
        return QStringLiteral("quick-auto-edit");
    return QStringLiteral("quick-harness");
}

QString optionValue(const QStringList& arguments, const QString& option) {
    const int index = arguments.indexOf(option);
    return index >= 0 && index + 1 < arguments.size() ? arguments.at(index + 1) : QString{};
}

quint64 processCpuTime100ns() {
    FILETIME creation{};
    FILETIME exit{};
    FILETIME kernel{};
    FILETIME user{};
    if (GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user) == FALSE)
        return 0;
    const auto value = [](FILETIME time) {
        return (static_cast<quint64>(time.dwHighDateTime) << 32U) | time.dwLowDateTime;
    };
    return value(kernel) + value(user);
}

QString defaultAdapterName() {
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf()))) ||
        FAILED(factory->EnumAdapters1(0, adapter.GetAddressOf()))) {
        return QStringLiteral("Unavailable");
    }
    DXGI_ADAPTER_DESC1 description{};
    return SUCCEEDED(adapter->GetDesc1(&description)) ? QString::fromWCharArray(description.Description)
                                                      : QStringLiteral("Unavailable");
}

// Both facts the audit below reports come from diagnostics/NativeWindowFacts,
// shared with the Live Verify window/overlay snapshots. Two readers, one
// implementation: --hwnd-audit is the startup gate and the snapshot is
// observation during a live run, and the two must never disagree about what
// "no non-client area" or "no child HWNDs" means.
using exosnap::diagnostics::CountChildWindows;
using exosnap::diagnostics::NonClientInset;
using exosnap::diagnostics::QueryNonClientInset;

int childWindowCount(HWND root) {
    return CountChildWindows(root);
}

NonClientInset nonClientInset(HWND hwnd) {
    return QueryNonClientInset(hwnd);
}

LRESULT CALLBACK previewPatternWindowProc(HWND hwnd, UINT message, WPARAM w_param, LPARAM l_param) {
    if (message == WM_TIMER) {
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    if (message == WM_PAINT) {
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(hwnd, &paint);
        RECT client{};
        GetClientRect(hwnd, &client);
        FillRect(dc, &client, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        const LONG phase = static_cast<LONG>((GetTickCount64() / 8) % 320);
        const LONG inverse_phase = 320 - phase;
        RECT red{30 + phase, 30, 250 + phase, 250};
        RECT blue{130 + inverse_phase, 30, 350 + inverse_phase, 250};
        RECT gold{30, 300 + (phase / 4), 680, 420 + (phase / 4)};
        HBRUSH red_brush = CreateSolidBrush(RGB(220, 20, 60));
        HBRUSH blue_brush = CreateSolidBrush(RGB(30, 144, 255));
        HBRUSH gold_brush = CreateSolidBrush(RGB(255, 210, 40));
        FillRect(dc, &red, red_brush);
        FillRect(dc, &blue, blue_brush);
        FillRect(dc, &gold, gold_brush);
        DeleteObject(red_brush);
        DeleteObject(blue_brush);
        DeleteObject(gold_brush);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 255, 255));
        RECT label{30, 515, 700, 580};
        DrawTextW(dc, L"HIGH-MOTION REAL DESKTOP CONTENT", -1, &label, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        EndPaint(hwnd, &paint);
        return 0;
    }
    return DefWindowProcW(hwnd, message, w_param, l_param);
}

HWND createPreviewPatternWindow() {
    constexpr wchar_t class_name[] = L"ExoSnapQuickPreviewPattern";
    WNDCLASSW window_class{};
    window_class.lpfnWndProc = previewPatternWindowProc;
    window_class.hInstance = GetModuleHandleW(nullptr);
    window_class.lpszClassName = class_name;
    window_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&window_class);
    HWND pattern = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, class_name, L"ExoSnap preview input pattern",
                                   WS_POPUP, 1320, 180, 730, 620, nullptr, nullptr, window_class.hInstance, nullptr);
    if (pattern != nullptr) {
        SetTimer(pattern, 1, 8, nullptr);
        ShowWindow(pattern, SW_SHOWNOACTIVATE);
        UpdateWindow(pattern);
    }
    return pattern;
}

QStringList expectedVisualOverlayNames(const QString& scenario) {
    if (scenario == QLatin1String("region-selection-empty") || scenario == QLatin1String("region-selection-drawn"))
        return {QStringLiteral("quickOverlayRegionSelection")};
    if (scenario == QLatin1String("hud-countdown"))
        return {QStringLiteral("quickOverlayCountdown")};
    if (scenario.startsWith(QLatin1String("hud-"))) {
        QStringList names{QStringLiteral("quickOverlayRecording")};
        if (scenario == QLatin1String("hud-controls") || scenario == QLatin1String("hud-all"))
            names.append(QStringLiteral("quickOverlayQuickControls"));
        if (scenario == QLatin1String("hud-all"))
            names.append(QStringLiteral("quickOverlayNotificationToast"));
        return names;
    }
    if (scenario.startsWith(QLatin1String("toast-")) || scenario == QLatin1String("notifications"))
        return {QStringLiteral("quickOverlayNotificationToast")};
    return {};
}

bool overlayImageHasVisibleContent(const QImage& image) {
    if (image.isNull())
        return false;
    if (!image.hasAlphaChannel())
        return true;
    const auto pixels = image.convertToFormat(QImage::Format_ARGB32);
    for (int y = 0; y < pixels.height(); ++y) {
        const auto* row = reinterpret_cast<const QRgb*>(pixels.constScanLine(y));
        for (int x = 0; x < pixels.width(); ++x)
            if (qAlpha(row[x]) > 0)
                return true;
    }
    return false;
}

bool visualOverlayWindowsReady(const QStringList& names) {
    for (const auto& name : names) {
        QQuickWindow* found = nullptr;
        for (auto* window : QGuiApplication::topLevelWindows())
            if (window && window->objectName() == name) {
                found = qobject_cast<QQuickWindow*>(window);
                break;
            }
        if (!found || !found->property("compositionRequested").toBool() || !found->isVisible() || found->width() <= 0 ||
            found->height() <= 0)
            return false;
        found->requestUpdate();
        if (!found->isSceneGraphInitialized() || !overlayImageHasVisibleContent(found->grabWindow()))
            return false;
    }
    return true;
}

bool prepareVisualRegionSelection(const QString& scenario) {
    if (scenario != QLatin1String("region-selection-empty") && scenario != QLatin1String("region-selection-drawn"))
        return true;
    for (auto* window : QGuiApplication::topLevelWindows()) {
        if (!window || window->objectName() != QLatin1String("quickOverlayRegionSelection"))
            continue;
        const QRectF selection =
            scenario == QLatin1String("region-selection-drawn") ? QRectF(0.15, 0.18, 0.6, 0.6) : QRectF();
        bool prepared = false;
        return QMetaObject::invokeMethod(window, "prepareVisualSelection", Q_RETURN_ARG(bool, prepared),
                                         Q_ARG(QRectF, selection)) &&
               prepared;
    }
    return false;
}

bool visualReleaseNotesReady(QQuickWindow* root, const QString& scenario) {
    if (scenario != QLatin1String("whats-new") && scenario != QLatin1String("whats-new-post-update"))
        return true;
    const auto* card = root ? root->findChild<QQuickItem*>(QStringLiteral("quickWhatsNewOverlay")) : nullptr;
    return card && card->isVisible() && card->width() > 0 && card->height() > 0 &&
           card->property("persistentVisible").toBool() == (scenario == QLatin1String("whats-new-post-update"));
}

bool visualNotificationPayloadReady(exosnap::quick::QuickApplication& application, const QString& scenario) {
    using Type = exosnap::notifications::NotificationType;
    QList<Type> expected;
    if (scenario == QLatin1String("toast-success"))
        expected = {Type::Saved};
    else if (scenario == QLatin1String("toast-caution"))
        expected = {Type::FramesDropped};
    else if (scenario == QLatin1String("toast-error"))
        expected = {Type::UnexpectedStop};
    else if (scenario == QLatin1String("toast-info"))
        expected = {Type::UpdateAvailable};
    else if (scenario == QLatin1String("hud-all"))
        expected = {Type::WindowCaptureStalled};
    else if (scenario == QLatin1String("notifications"))
        expected = {Type::LowStorage, Type::WindowCaptureStalled, Type::UpdateAvailable};
    else
        return true;

    const auto& events = application.notificationsAdapter()->manager().VisibleEvents();
    QStringList actual_payload;
    QStringList expected_types;
    for (const auto& event : events)
        actual_payload.append(QStringLiteral("%1:%2").arg(event.sequence).arg(static_cast<int>(event.type)));
    for (const auto type : expected)
        expected_types.append(QString::number(static_cast<int>(type)));
    const QString payload = scenario + QLatin1Char(' ') + actual_payload.join(QLatin1Char(','));
    static QString previous_payload;
    if (previous_payload != payload) {
        previous_payload = payload;
        qInfo("visual-notifications: expected types=%s; actual sequence:type=%s",
              qPrintable(expected_types.join(QLatin1Char(','))), qPrintable(actual_payload.join(QLatin1Char(','))));
    }
    if (events.size() != expected.size())
        return false;
    for (const auto type : expected)
        if (std::none_of(events.cbegin(), events.cend(), [type](const auto& event) { return event.type == type; }))
            return false;
    return true;
}

// Save each overlay separately. Compositing it into the main window would
// invent a layout that never appears. Only explicitly requested overlay
// compositions are required for the screenshot's success.
bool saveOverlayWindowGrabs(const QString& screenshot_path, const QStringList& required_names = {}) {
    const int dot = screenshot_path.lastIndexOf(QLatin1Char('.'));
    const QString stem = dot > 0 ? screenshot_path.left(dot) : screenshot_path;
    const QString suffix = dot > 0 ? screenshot_path.mid(dot) : QStringLiteral(".png");

    // Every candidate is REPORTED, grabbed or not. A capture-excluded overlay
    // that is simply not visible produces no file, and a silent short write is
    // how a scenario comes to cover four windows while its caller believes it
    // covered five -- the same failure the notification toast already caused
    // once by having no objectName at all.
    QSet<QString> seen;
    QSet<QString> saved_names;
    for (QWindow* window : QGuiApplication::topLevelWindows()) {
        if (window == nullptr || !window->objectName().startsWith(QLatin1String("quickOverlay")))
            continue;
        seen.insert(window->objectName());
        auto* quick_window = qobject_cast<QQuickWindow*>(window);
        if (quick_window == nullptr) {
            qInfo("overlay-grab: %s skipped (not a QQuickWindow)", qPrintable(window->objectName()));
            continue;
        }
        if (!window->isVisible()) {
            qInfo("overlay-grab: %s skipped (not visible) geometry=%dx%d", qPrintable(window->objectName()),
                  window->width(), window->height());
            continue;
        }
        const QString path = stem + QLatin1Char('.') + window->objectName() + suffix;
        const auto image = quick_window->grabWindow();
        if (!overlayImageHasVisibleContent(image)) {
            qInfo("overlay-grab: %s skipped (no visible content)", qPrintable(window->objectName()));
            continue;
        }
        const bool saved = image.save(path);
        if (saved)
            saved_names.insert(window->objectName());
        qInfo("overlay-grab: %s %s %dx%d", qPrintable(window->objectName()), saved ? "saved" : "SAVE FAILED",
              window->width(), window->height());
    }

    // Four of the five overlays are Loader-deferred (Main.qml) and may not have
    // been instantiated at all when this scenario ran. Reported by name rather
    // than left out of the log entirely -- the gap this whole function exists to
    // close was exactly a window silently missing from the evidence.
    for (const QString& object_name : exosnap::observability::AllOverlayObjectNames()) {
        if (seen.contains(object_name))
            continue;
        qInfo("overlay-grab: %s skipped (not instantiated)", qPrintable(object_name));
    }
    for (const auto& name : required_names)
        if (!saved_names.contains(name)) {
            qWarning("overlay-grab: required visual composition was not saved: %s", qPrintable(name));
            return false;
        }
    return true;
}

// A --visual-test capture that acts on the loaded page first lets the page's
// own layout passes settle, then waits out the transition of what it opened.
constexpr int kHarnessPageSettleMs = 300;
constexpr int kHarnessTransitionMs = 400;

// Only visible disclosure opt-ins participate. Nested Loader bodies can
// become visible after their parent opens, so the caller runs two passes.
int setVisibleDisclosureState(QQuickItem* item, bool expand) {
    if (item == nullptr || !item->isVisible())
        return 0;
    int opened = 0;
    const QMetaObject* meta = item->metaObject();
    const int expanded_index = meta->indexOfProperty("expanded");
    if (expanded_index >= 0) {
        const QMetaProperty expanded = meta->property(expanded_index);
        if (expanded.isWritable() && expanded.typeId() == QMetaType::Bool && expanded.read(item).toBool() != expand) {
            expanded.write(item, expand);
            ++opened;
        }
    }
    if (meta->indexOfMethod("harnessExpand()") >= 0) {
        if (expand) {
            if (QMetaObject::invokeMethod(item, "harnessExpand"))
                ++opened;
        } else if (meta->indexOfMethod("harnessCollapse()") >= 0) {
            if (QMetaObject::invokeMethod(item, "harnessCollapse"))
                ++opened;
        } else {
            const int open_index = meta->indexOfProperty("open");
            if (open_index >= 0) {
                const QMetaProperty open = meta->property(open_index);
                if (open.isWritable() && open.typeId() == QMetaType::Bool && open.write(item, false))
                    ++opened;
            }
        }
    }
    for (QQuickItem* child : item->childItems())
        opened += setVisibleDisclosureState(child, expand);
    return opened;
}

// The page scroller normally spans the shell. A requested recording profile
// instead uses its narrower inspector scroller.
// Nested lists and combo popups are narrower than the page and lose.
QQuickItem* pageFlickable(QQuickWindow* window) {
    if (window == nullptr || window->contentItem() == nullptr)
        return nullptr;
    QQuickItem* best = nullptr;
    const qreal min_width = window->width() / 2.0;
    const bool profile = !qEnvironmentVariable("EXOSNAP_VISUAL_PROFILE_SECTION").isEmpty();
    const std::function<void(QQuickItem*, bool)> visit = [&](QQuickItem* item, bool in_profile) {
        if (item == nullptr || !item->isVisible())
            return;
        in_profile = in_profile || item->objectName() == QLatin1String("recordingProfileScroll");
        if (item->inherits("QQuickFlickable") && (profile ? in_profile : item->width() >= min_width) &&
            (best == nullptr ||
             item->property("contentHeight").toDouble() > best->property("contentHeight").toDouble())) {
            best = item;
        }
        for (QQuickItem* child : item->childItems())
            visit(child, in_profile);
    };
    visit(window->contentItem(), false);
    return best;
}

// Harness-only (--visual-full-page): the window as if it were tall enough to
// show the active page's whole scrollable content. The part above the page's
// scroller (title bar, navigation, fixed page header) and the part below it
// come from the window grab; between them goes the scroller's complete
// content, rendered on its own. Scroll bars are not part of the result.
void saveFullPage(QQuickWindow* window, const QString& path, std::function<void(bool)> done) {
    QQuickItem* flickable = pageFlickable(window);
    auto* content = flickable != nullptr ? flickable->property("contentItem").value<QQuickItem*>() : nullptr;
    const QImage window_image = window->grabWindow();
    if (content == nullptr) {
        qWarning("--visual-full-page: no requested scrollable content was found");
        done(qEnvironmentVariable("EXOSNAP_VISUAL_PROFILE_SECTION").isEmpty() && window_image.save(path));
        return;
    }
    const qreal ratio = window->effectiveDevicePixelRatio();
    const QRectF viewport = flickable->mapRectToScene(QRectF(0, 0, flickable->width(), flickable->height()));
    const qreal content_height = std::max(flickable->property("contentHeight").toDouble(), viewport.height());
    const QSharedPointer<QQuickItemGrabResult> result =
        content->grabToImage((QSizeF(viewport.width(), content_height) * ratio).toSize());
    if (result == nullptr) {
        qWarning("--visual-full-page: the page content could not be rendered");
        done(false);
        return;
    }
    const QColor background = window->color();
    QObject::connect(
        result.data(), &QQuickItemGrabResult::ready, window,
        [result, path, background, window_image, viewport, content_height, ratio, done = std::move(done)]() {
            const int top = qRound(viewport.top() * ratio);
            const int bottom = qRound(viewport.bottom() * ratio);
            const int content_pixels = qRound(content_height * ratio);
            const int below = std::max(0, window_image.height() - bottom);
            QImage page(window_image.width(), top + content_pixels + below, QImage::Format_ARGB32_Premultiplied);
            page.fill(background);
            QPainter painter(&page);
            painter.drawImage(QPoint(0, 0), window_image, QRect(0, 0, window_image.width(), top));
            painter.drawImage(QPoint(qRound(viewport.left() * ratio), top), result->image());
            painter.drawImage(QPoint(0, top + content_pixels), window_image,
                              QRect(0, bottom, window_image.width(), below));
            painter.end();
            done(page.save(path));
        });
}

// ── --navigation-lifecycle-test (QCR-615) ───────────────────────────────────
//
// Settings, Diagnostics, Logs and About are loaded by URL rather than from an
// inline `sourceComponent`, which is the only reason their documents stay out of
// the startup compile. That mechanism removes two things a component reference
// used to give for free, and this test is where both are asserted:
//
//   * the pages are genuinely absent until they are navigated to. Nothing else
//     in the product observes it, and the whole point of the change is that they
//     are not there;
//   * `setSource()` carries initial property VALUES, not bindings and not signal
//     handlers. So every adapter a page requires has to have actually arrived,
//     and Diagnostics' two navigation signals have to still reach the shell even
//     though the shell no longer knows the page's type.
//
// Structural, never timed against a wall-clock deadline chosen for its own
// sake: the loaders are asynchronous, so a navigation's result is no longer
// observable in the same call, and waitForDestinationReady below pumps events
// until the shell itself reports the page ready rather than sleeping a guess.
struct NavigationDestination {
    int page = 0;
    // The StackLayout index the page occupies. The enum keeps its historical
    // values (LogsPage stays 3 for the legacy spelling), so the stack position
    // is no longer the page value.
    int stack_index = 0;
    const char* object_name = nullptr;
    const char* adapter_property = nullptr;
    QObject* adapter = nullptr;
};

int failNavigationLifecycle(const char* what) {
    qCritical().noquote() << QStringLiteral("navigation-lifecycle: ") + QString::fromLatin1(what);
    // AppLog's message handler replaces Qt's default one, and Qt hands a first
    // installer no previous handler to chain to -- so nothing reaches stderr and
    // the whole diagnosis lives in a log file inside a throwaway config dir. A
    // CTest failure has to state its reason where CTest captures it, or the gate
    // reports red without saying why.
    std::fprintf(stderr, "navigation-lifecycle: %s\n", what);
    return 5;
}

QObject* findShellPage(QQuickWindow* window, const char* object_name) {
    return window != nullptr ? window->findChild<QObject*>(QString::fromLatin1(object_name)) : nullptr;
}

// Polls AppShell::destinationReady() rather than sleeping a guessed duration.
// This target links neither QTest nor QSignalSpy, so the wait is a plain
// event-processing loop -- the incubation controller for an asynchronous
// Loader advances as part of ordinary event handling on a real, shown window,
// exactly as it would for a user waiting on the same navigation.
bool waitForDestinationReady(QObject* shell, int page, int timeout_ms) {
    QElapsedTimer timer;
    timer.start();
    for (;;) {
        bool ready = false;
        QMetaObject::invokeMethod(shell, "destinationReady", Q_RETURN_ARG(bool, ready), Q_ARG(int, page));
        if (ready)
            return true;
        if (timer.hasExpired(timeout_ms))
            return false;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    }
}

bool waitForCurrentPage(QObject* shell, int page, int timeout_ms) {
    QElapsedTimer timer;
    timer.start();
    while (shell->property("currentPage").toInt() != page) {
        if (timer.hasExpired(timeout_ms))
            return false;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    }
    return true;
}

// A logs request normalizes to the Diagnostics destination plus the logs
// section, so "the logs view is showing" is two properties, not one page value.
bool waitForLogsView(QObject* shell, int timeout_ms) {
    QElapsedTimer timer;
    timer.start();
    for (;;) {
        if (shell->property("currentPage").toInt() == static_cast<int>(exosnap::quick::ShellAdapter::DiagnosticsPage) &&
            shell->property("diagnosticsSection").toInt() ==
                static_cast<int>(exosnap::quick::ShellAdapter::DiagnosticsLogs))
            return true;
        if (timer.hasExpired(timeout_ms))
            return false;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    }
}

// Calls the shell's one navigation edge the way a tab, a shortcut or a
// notification action does. Resolved through the metaobject rather than by name
// alone, because a typed QML function (`navigateTo(page: int)`) publishes an
// int parameter and an untyped one publishes a QVariant -- and invoking with the
// wrong one fails with a warning instead of an error.
bool invokeNavigateTo(QObject* shell, int page) {
    const QMetaObject* meta = shell->metaObject();
    for (int index = 0; index < meta->methodCount(); ++index) {
        const QMetaMethod method = meta->method(index);
        if (method.name() != QByteArrayLiteral("navigateTo") || method.parameterCount() != 1)
            continue;
        if (method.parameterMetaType(0) == QMetaType::fromType<int>())
            return method.invoke(shell, Q_ARG(int, page));
        return method.invoke(shell, Q_ARG(QVariant, QVariant(page)));
    }
    return false;
}

// One nav-tab delegate. A Repeater's delegates are not QObject children of the
// window -- only the Repeater itself is -- so they are reached through itemAt().
QObject* navTabAt(QObject* repeater, int index) {
    QQuickItem* item = nullptr;
    if (!QMetaObject::invokeMethod(repeater, "itemAt", Q_RETURN_ARG(QQuickItem*, item), Q_ARG(int, index)))
        return nullptr;
    return item;
}

// Missing media exercises resident workspace navigation without opening a decoder.
exosnap::EditContext navigationTestEditContext() {
    exosnap::EditContext context;
    context.offline = true;
    context.output_path = QFileInfo(QStringLiteral("navigation-missing-media.mkv")).absoluteFilePath();
    context.duration = QStringLiteral("2:34");
    context.duration_seconds = 154.0;
    return context;
}

int checkLogsStartupLayout(QQuickWindow* window) {
    auto* page = window->findChild<QQuickItem*>(QStringLiteral("quickLogsPage"));
    auto* scroll = window->findChild<QQuickItem*>(QStringLiteral("quickStartupTraceScroll"));
    if (page == nullptr || scroll == nullptr)
        return failNavigationLifecycle("Logs startup trace surface is missing");

    const QSize original_size = window->size();
    const auto restore_size = qScopeGuard([window, original_size]() { window->resize(original_size); });
    for (const QSize size : {QSize(1280, 820), QSize(window->minimumWidth(), window->minimumHeight())}) {
        window->resize(size);
        const auto frame = page->grabToImage();
        if (!frame)
            return failNavigationLifecycle("Logs frame capture could not start");
        QElapsedTimer timer;
        timer.start();
        while (frame->image().isNull()) {
            if (timer.hasExpired(5000))
                return failNavigationLifecycle("Logs frame did not finish rendering");
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        }

        const qreal available_width = scroll->property("availableWidth").toReal();
        const qreal content_width = scroll->property("contentWidth").toReal();
        const QQmlListReference children(scroll, "contentChildren");
        auto* table = children.count() == 1 ? qobject_cast<QQuickItem*>(children.at(0)) : nullptr;
        if (!(available_width > 0 && available_width <= scroll->width()) || table == nullptr ||
            qAbs(content_width - available_width) > 0.5 || qAbs(table->width() - available_width) > 0.5)
            return failNavigationLifecycle("Logs startup trace width does not fit its viewport");

        auto* flickable = scroll->property("flickable").value<QQuickItem*>();
        if (flickable == nullptr || !(flickable->height() > 0) || !page->isVisible() || !scroll->isVisible())
            return failNavigationLifecycle("Logs startup trace viewport is not usable");
        const qreal maximum = qMax(0.0, flickable->property("contentHeight").toReal() - flickable->height());
        bool settled = false;
        if (!QMetaObject::invokeMethod(scroll, "scrollToEnd", Q_RETURN_ARG(bool, settled)) || !settled ||
            qAbs(flickable->property("contentY").toReal() - maximum) > 0.5)
            return failNavigationLifecycle("Logs startup trace cannot scroll to its end");
        if (!QMetaObject::invokeMethod(scroll, "scrollToHome", Q_RETURN_ARG(bool, settled)) || !settled ||
            qAbs(flickable->property("contentY").toReal()) > 0.5)
            return failNavigationLifecycle("Logs startup trace cannot scroll home");

        for (const auto& entry : exosnap::diagnostics::AppLog::history()) {
            if (entry.message.contains(QStringLiteral("binding loop"), Qt::CaseInsensitive) ||
                entry.message.contains(QStringLiteral("polish loop"), Qt::CaseInsensitive) ||
                entry.message.contains(QStringLiteral("polish() loop"), Qt::CaseInsensitive))
                return failNavigationLifecycle(qPrintable(entry.message));
        }
        qInfo("logs-layout: width=%d content_width=%.1f rendered=1", size.width(), content_width);
    }
    return 0;
}

int runDiagnosticsPrewarmTest(QQuickWindow* window) {
    auto* shell = window ? window->findChild<QObject*>(QStringLiteral("quickAppShell")) : nullptr;
    if (!shell || findShellPage(window, "quickDiagnosticsPage"))
        return failNavigationLifecycle("Diagnostics prewarm requires a cold shell");

    constexpr int page = exosnap::quick::ShellAdapter::DiagnosticsPage;
    if (!QMetaObject::invokeMethod(shell, "loadDestination", Q_ARG(int, page)) ||
        !waitForDestinationReady(shell, page, 20000))
        return failNavigationLifecycle("hidden Diagnostics did not finish loading");
    auto* overview = qobject_cast<QQuickItem*>(findShellPage(window, "quickDiagnosticsPage"));
    if (!overview || !overview->parentItem() || overview->parentItem()->inherits("QQuickLoader"))
        return failNavigationLifecycle("Diagnostics overview is not part of the workspace's own incubation");
    if (overview->isVisible() || findShellPage(window, "quickLogsPage"))
        return failNavigationLifecycle("Diagnostics prewarm revealed the overview or loaded the Logs view");
    return 0;
}

int runNavigationLifecycleTest(QQuickWindow* window, exosnap::quick::QuickApplication& application) {
    if (window == nullptr)
        return failNavigationLifecycle("no root window");
    QObject* shell = window->findChild<QObject*>(QStringLiteral("quickAppShell"));
    if (shell == nullptr)
        return failNavigationLifecycle("no quickAppShell");

    const std::array<NavigationDestination, 3> destinations{{
        {1, 2, "quickSettingsPage", "settings", application.settingsAdapter()},
        {2, 3, "quickDiagnosticsPage", "diagnostics", application.diagnosticsAdapter()},
        {4, 4, "quickAboutPage", "aboutViewModel", application.aboutViewModel()},
    }};

    // Startup built the page the user is looking at, and nothing else.
    if (findShellPage(window, "quickRecordPage") == nullptr)
        return failNavigationLifecycle("Record page missing after startup");
    for (const NavigationDestination& destination : destinations) {
        if (findShellPage(window, destination.object_name) != nullptr)
            return failNavigationLifecycle(destination.object_name);
    }

    // ui.navigate answers settled:true, and a runner's next command addresses the
    // page's own object. A first visit is still incubating when the navigation
    // request returns, so the automation edge has to have waited for it.
    //
    // "logs" is the legacy request spelling: the shell normalizes it to
    // Diagnostics plus the logs section, so the visible page is 2 and the
    // subview flag names the internal view. The old fifth destination no longer
    // exists, and this is where that contract is pinned.
    {
        exosnap::quick::QuickLiveVerifySource automation(application, window);
        QString error;
        if (!automation.Navigate(QStringLiteral("logs"), &error))
            return failNavigationLifecycle(qPrintable(error));
        bool logs_ready = false;
        QMetaObject::invokeMethod(shell, "destinationReady", Q_RETURN_ARG(bool, logs_ready), Q_ARG(int, 3));
        if (!logs_ready || findShellPage(window, "quickLogsPage") == nullptr)
            return failNavigationLifecycle("ui.navigate returned before its first-visit page was loaded");
        if (shell->property("currentPage").toInt() != 2 ||
            shell->property("diagnosticsSection").toInt() != exosnap::quick::ShellAdapter::DiagnosticsLogs)
            return failNavigationLifecycle("a logs navigation did not normalize to Diagnostics + logs");
        if (const int layout_result = checkLogsStartupLayout(window); layout_result != 0)
            return layout_result;
        if (automation.Reveal(QStringLiteral("logs"), QStringLiteral("no-such-target"), &error) !=
            exosnap::live_verify::LiveVerifySource::RevealOutcome::UnknownTarget)
            return failNavigationLifecycle("an unknown reveal target right after navigation was not reported as such");
        shell->setProperty("currentPage", 0);
    }

    // First visit: the page exists and holds the adapter it was handed.
    std::array<QObject*, 3> first_visit{};
    for (std::size_t index = 0; index < destinations.size(); ++index) {
        const NavigationDestination& destination = destinations.at(index);
        QElapsedTimer navigation_timer;
        navigation_timer.start();
        shell->setProperty("currentPage", destination.page);
        // The asynchronous Loader contract: incubation never completes within
        // the same call that starts it, so the very first destination (still
        // unvisited, still Loader.Null a moment ago) must report not-ready
        // here -- before this test ever waits for it to become so.
        if (index == 0) {
            bool ready_immediately = false;
            QMetaObject::invokeMethod(shell, "destinationReady", Q_RETURN_ARG(bool, ready_immediately),
                                      Q_ARG(int, destination.page));
            if (ready_immediately)
                return failNavigationLifecycle("an asynchronous loader was Ready before it had a chance to incubate");
            // The gap between the request and the page existing is where the
            // shell has to keep the PREVIOUS page on screen. Switching the stack
            // at once would show an empty Loader for as long as incubation
            // takes, which reads as a hang; and the Record preview follows what
            // is displayed, so a stack that jumped ahead blanked the preview
            // while the Record page was still visibly there. The stack index is
            // the one observable that says which of the two the shell did.
            if (shell->property("stackIndex").toInt() == destination.stack_index)
                return failNavigationLifecycle("the stack switched to a page that does not exist yet");
            if (shell->property("currentPage").toInt() != destination.page)
                return failNavigationLifecycle("the request itself was not recorded immediately");
        }
        // Generous on purpose: this test shares the machine with the rest of a
        // parallel CTest run (-j), and an asynchronous Loader's incubation is
        // scheduled as idle-time work -- it genuinely takes longer, not just
        // longer to observe, when every core is already busy with other tests.
        if (!waitForDestinationReady(shell, destination.page, 20000))
            return failNavigationLifecycle("page did not finish loading");
        // And once it exists, the stack follows -- through the same event
        // processing that delivered readiness, not a separate wait.
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        if (shell->property("stackIndex").toInt() != destination.stack_index)
            return failNavigationLifecycle("the stack did not advance to a page that is ready");
        QObject* page = findShellPage(window, destination.object_name);
        if (page == nullptr)
            return failNavigationLifecycle(destination.object_name);
        if (page->property(destination.adapter_property).value<QObject*>() != destination.adapter)
            return failNavigationLifecycle(destination.adapter_property);
        first_visit.at(index) = page;
        qInfo("navigation-timing: page=%s visit=first ready_ms=%.3f", destination.object_name,
              navigation_timer.nsecsElapsed() / 1e6);
    }

    // Diagnostics is the one page with a second required property, and the one
    // whose initial-property list could silently lose a member.
    QObject* diagnostics = first_visit.at(1);
    if (diagnostics->property("device").value<QObject*>() != application.deviceAdapter())
        return failNavigationLifecycle("device");

    // Second visit: the same instance, so a page still remembers where the user
    // was in it (the resident contract from QCR-602).
    for (std::size_t index = 0; index < destinations.size(); ++index) {
        shell->setProperty("currentPage", 0);
        QElapsedTimer navigation_timer;
        navigation_timer.start();
        shell->setProperty("currentPage", destinations.at(index).page);
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        qInfo("navigation-timing: page=%s visit=warm ready_ms=%.3f", destinations.at(index).object_name,
              navigation_timer.nsecsElapsed() / 1e6);
        if (findShellPage(window, destinations.at(index).object_name) != first_visit.at(index))
            return failNavigationLifecycle("page rebuilt on second visit");
    }

    // The two signals the shell used to handle inline on its sourceComponent and
    // that the Diagnostics workspace forwards from the overview page.
    if (!invokeNavigateTo(shell, 2))
        return failNavigationLifecycle("navigateTo is not invokable");
    if (shell->property("currentPage").toInt() != 2 ||
        shell->property("diagnosticsSection").toInt() != exosnap::quick::ShellAdapter::DiagnosticsOverview)
        return failNavigationLifecycle("the Diagnostics destination did not open on its overview");
    if (!QMetaObject::invokeMethod(diagnostics, "navigateToLogsRequested"))
        return failNavigationLifecycle("navigateToLogsRequested not invokable");
    if (!waitForLogsView(shell, 20000))
        return failNavigationLifecycle("navigateToLogsRequested did not navigate");
    if (!invokeNavigateTo(shell, 2))
        return failNavigationLifecycle("navigateTo is not invokable");
    if (shell->property("diagnosticsSection").toInt() != exosnap::quick::ShellAdapter::DiagnosticsOverview)
        return failNavigationLifecycle("re-entering Diagnostics did not restore the overview");
    if (!QMetaObject::invokeMethod(diagnostics, "navigateToSettingsRequested"))
        return failNavigationLifecycle("navigateToSettingsRequested not invokable");
    if (!waitForCurrentPage(shell, 1, 20000))
        return failNavigationLifecycle("navigateToSettingsRequested did not navigate");

    auto* session = application.editSessionAdapter();
    auto* exporter = application.editExportAdapter();
    if (!session || !exporter)
        return failNavigationLifecycle("no edit adapters");
    session->setEditContext(navigationTestEditContext());
    emit session->editPageRequested();
    if (!waitForCurrentPage(shell, 5, 20000) || !waitForDestinationReady(shell, 5, 20000))
        return failNavigationLifecycle("opening a recording did not land in Edit");
    QObject* workspace = findShellPage(window, "quickEditPage");
    if (!workspace || !workspace->property("visible").toBool())
        return failNavigationLifecycle("Edit destination is not visible");
    QObject* nav_tabs = findShellPage(window, "quickNavTabs");
    if (!nav_tabs)
        return failNavigationLifecycle("no navigation tabs");
    for (int tab = 0; tab < 5; ++tab) {
        auto* delegate = navTabAt(nav_tabs, tab);
        if (!delegate || !delegate->property("enabled").toBool())
            return failNavigationLifecycle("Edit blocked navigation");
    }
    auto* nav_strip = window->findChild<QQuickItem*>(QStringLiteral("quickNavStrip"));
    if (!nav_strip)
        return failNavigationLifecycle("no scrollable navigation strip");
    auto* navigation_brand = window->findChild<QQuickItem*>(QStringLiteral("quickBrandMark"));
    auto* navigation_close = window->findChild<QQuickItem*>(QStringLiteral("quickCloseButton"));
    if (!navigation_brand || !navigation_close)
        return failNavigationLifecycle("fixed navigation chrome missing");
    const QSize navigation_original_size = window->size();
    const std::array<QString, 5> german_labels{QStringLiteral("Aufnehmen"), QStringLiteral("Bearbeiten"),
                                               QStringLiteral("Einstellungen"), QStringLiteral("Diagnose"),
                                               QString::fromUtf8("Über")};
    std::array<QString, 5> original_labels;
    for (int tab = 0; tab < 5; ++tab) {
        auto* delegate = navTabAt(nav_tabs, tab);
        original_labels[tab] = delegate->property("text").toString();
        delegate->setProperty("text", german_labels[tab]);
    }
    const auto restore_navigation = qScopeGuard([&]() {
        for (int tab = 0; tab < 5; ++tab)
            navTabAt(nav_tabs, tab)->setProperty("text", original_labels[tab]);
        window->resize(navigation_original_size);
    });
    const auto verify_navigation = [&](const QSize& size) -> int {
        window->resize(size);
        QPointF brand_position;
        QPointF close_position;
        for (int tab = 4; tab >= 0; --tab) {
            auto* delegate = qobject_cast<QQuickItem*>(navTabAt(nav_tabs, tab));
            if (!delegate)
                return failNavigationLifecycle("missing navigation item");
            delegate->forceActiveFocus(Qt::TabFocusReason);
            QElapsedTimer navigation_timer;
            navigation_timer.start();
            bool fully_visible = false;
            while (!fully_visible && !navigation_timer.hasExpired(3000)) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
                const QPointF origin = delegate->mapToItem(nav_strip, QPointF());
                fully_visible = delegate->hasActiveFocus() && origin.x() >= -0.5 &&
                                origin.x() + delegate->width() <= nav_strip->width() + 0.5;
            }
            auto* label = delegate->property("contentItem").value<QQuickItem*>();
            if (!fully_visible || !label || label->property("truncated").toBool() ||
                label->width() + 0.5 < label->implicitWidth())
                return failNavigationLifecycle("focused navigation destination is clipped or truncated");
            if (tab == 4) {
                brand_position = navigation_brand->mapToScene(QPointF());
                close_position = navigation_close->mapToScene(QPointF());
            } else if (navigation_brand->mapToScene(QPointF()) != brand_position ||
                       navigation_close->mapToScene(QPointF()) != close_position) {
                return failNavigationLifecycle("scrolling destinations moved fixed window chrome");
            }
            if (!QMetaObject::invokeMethod(delegate, "clicked"))
                return failNavigationLifecycle("navigation action not invokable");
            if (!delegate->property("selected").toBool())
                return failNavigationLifecycle("navigation destination was not selected");
        }
        return 0;
    };
    auto* navigation_title = window->findChild<QQuickItem*>(QStringLiteral("quickTitleRow"));
    auto* navigation_wordmark = window->findChild<QQuickItem*>(QStringLiteral("quickBrandWordmark"));
    auto* navigation_left_fade = window->findChild<QQuickItem*>(QStringLiteral("quickNavLeftFade"));
    auto* navigation_right_fade = window->findChild<QQuickItem*>(QStringLiteral("quickNavRightFade"));
    if (!navigation_title || !navigation_wordmark || !navigation_left_fade || !navigation_right_fade)
        return failNavigationLifecycle("responsive navigation surfaces missing");
    const auto settle_navigation = [&]() {
        const auto frame = nav_strip->grabToImage();
        if (!frame)
            return false;
        QElapsedTimer timer;
        timer.start();
        while (frame->image().isNull() && !timer.hasExpired(3000))
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        return !frame->image().isNull();
    };
    const auto navigation_overflows = [&]() {
        return nav_strip->property("contentWidth").toReal() > nav_strip->width() + 0.5;
    };
    for (const QSize size : {QSize(window->minimumWidth(), window->minimumHeight()), QSize(1280, 820)}) {
        window->resize(size);
        if (!settle_navigation() || verify_navigation(size) != 0)
            return failNavigationLifecycle("German navigation reachability failed");
        if (!navigation_brand->isVisible())
            return failNavigationLifecycle("brand logo disappeared");
        if (size.width() == 1280 && (!navigation_wordmark->isVisible() || navigation_overflows() ||
                                     navigation_left_fade->isVisible() || navigation_right_fade->isVisible()))
            return failNavigationLifecycle("wide navigation lost full brand or shows overflow affordances");
    }
    window->resize(window->minimumWidth(), window->minimumHeight());
    if (!settle_navigation())
        return failNavigationLifecycle("minimum navigation frame did not settle");
    // Text expansion exercises overflow without violating the supported window minimum.
    for (int expansion = 1; expansion <= 3 && !navigation_overflows(); ++expansion) {
        for (int tab = 0; tab < 5; ++tab)
            navTabAt(nav_tabs, tab)->setProperty("text", german_labels[tab].repeated(expansion + 1));
        if (!settle_navigation())
            return failNavigationLifecycle("expanded navigation frame did not settle");
    }
    if (!navigation_overflows() || navigation_wordmark->isVisible() || !navigation_brand->isVisible() ||
        !navigation_title->property("compactBrand").toBool())
        return failNavigationLifecycle("narrow navigation did not compact brand before scrolling");
    if (verify_navigation(window->size()) != 0)
        return failNavigationLifecycle("overflowed navigation reachability failed");
    for (const bool at_end : {false, true}) {
        nav_strip->setProperty("contentX",
                               at_end ? nav_strip->property("contentWidth").toReal() - nav_strip->width() : 0);
        if (!settle_navigation() || navigation_left_fade->isVisible() != at_end ||
            navigation_right_fade->isVisible() == at_end)
            return failNavigationLifecycle("navigation fades do not indicate the scroll direction");
    }
    for (int attempt = 0; attempt < 4 && navigation_overflows(); ++attempt) {
        const int extra_width = static_cast<int>(nav_strip->property("contentWidth").toReal() - nav_strip->width()) + 8;
        window->resize(window->width() + extra_width, window->height());
        if (!settle_navigation())
            return failNavigationLifecycle("intermediate navigation frame did not settle");
    }
    if (navigation_overflows() || navigation_wordmark->isVisible() || !navigation_brand->isVisible() ||
        !navigation_title->property("compactBrand").toBool() || navigation_left_fade->isVisible() ||
        navigation_right_fade->isVisible())
        return failNavigationLifecycle("compact brand did not free width for complete navigation");
    if (verify_navigation(window->size()) != 0)
        return failNavigationLifecycle("compact navigation reachability failed");
    const qreal settled_navigation_width = nav_strip->width();
    for (int frame = 0; frame < 3; ++frame) {
        if (!settle_navigation() || navigation_wordmark->isVisible() ||
            !navigation_title->property("compactBrand").toBool() || nav_strip->width() != settled_navigation_width)
            return failNavigationLifecycle("responsive brand layout oscillates");
    }
    session->requestSeek(41000);
    const auto clips_before = session->workspace().clips();
    for (int page = 0; page <= 4; ++page) {
        if (!invokeNavigateTo(shell, page) || !waitForDestinationReady(shell, page, 20000))
            return failNavigationLifecycle("navigation away from Edit failed");
        if (session->workspace().clips() != clips_before || session->positionMs() != 41000)
            return failNavigationLifecycle("navigation discarded workspace state");
    }
    if (!invokeNavigateTo(shell, 5) || !waitForDestinationReady(shell, 5, 20000))
        return failNavigationLifecycle("returning to Edit failed");
    if (workspace != findShellPage(window, "quickEditPage") || session->workspace().clips() != clips_before)
        return failNavigationLifecycle("Edit page did not remain resident");
    // Export: a page change is not a cancel. The run lives on a thread the
    // adapter owns, so it is unaffected by which QML item is on screen -- this
    // pins that, using the harness state seam rather than a fake export.
    exporter->applyVisualState(exosnap::quick::EditExportAdapter::Running, 42, QString(), QString());
    if (!invokeNavigateTo(shell, 2))
        return failNavigationLifecycle("navigateTo is not invokable");
    if (!exporter->running() || exporter->progressPercent() != 42)
        return failNavigationLifecycle("navigating away disturbed a running export");
    if (!invokeNavigateTo(shell, 0))
        return failNavigationLifecycle("navigateTo is not invokable");
    if (!exporter->running() || exporter->progressPercent() != 42)
        return failNavigationLifecycle("returning to Record disturbed a running export");
    exporter->applyVisualState(exosnap::quick::EditExportAdapter::Options, 0, QString(), QString());

    // The alternative navigation path. ShellAdapter::navigateToPageRequested is
    // what a notification action, the Diagnostics blocker jump and the recording
    // error's log jump all emit; it used to write `currentPage` directly and so
    // obeyed a different contract than the tabs did.
    exosnap::quick::ShellAdapter* shell_adapter = application.shellAdapter();
    if (shell_adapter == nullptr)
        return failNavigationLifecycle("no shell adapter");
    emit shell_adapter->navigateToPageRequested(exosnap::quick::ShellAdapter::LogsPage);
    if (shell->property("currentPage").toInt() != static_cast<int>(exosnap::quick::ShellAdapter::DiagnosticsPage) ||
        shell->property("diagnosticsSection").toInt() !=
            static_cast<int>(exosnap::quick::ShellAdapter::DiagnosticsLogs))
        return failNavigationLifecycle("the adapter navigation path did not reach the shell");
    if (shell->property("editPageVisible").toBool() || workspace->property("visible").toBool())
        return failNavigationLifecycle("the adapter navigation path used a different edit contract");

    // A blocking surface still blocks — QCR-415 must not regress. Edit is not
    // one of them, which is the whole point of the block above.
    exosnap::quick::RecordingErrorAdapter* recording_error = application.recordingErrorAdapter();
    if (recording_error == nullptr)
        return failNavigationLifecycle("no recording error adapter");
    exosnap::models::RecordingFailureReport report;
    report.title = QStringLiteral("Recording stopped unexpectedly");
    report.summary = QStringLiteral("navigation-lifecycle fixture");
    recording_error->present(report, /*can_send_report=*/false);
    if (shell->property("navigationAllowed").toBool())
        return failNavigationLifecycle("a blocking surface left navigation allowed");
    const int blocked_page = shell->property("currentPage").toInt();
    // The same page -> visible-tab mapping the shell uses. The legacy LogsPage
    // value has no tab of its own; its normalized destination does.
    const auto tab_for_page = [](int page) {
        switch (page) {
        case 5:
            return 1;
        case 1:
            return 2;
        case 2:
        case 3:
            return 3;
        case 4:
            return 4;
        default:
            return 0;
        }
    };
    for (int tab = 0; tab < 5; ++tab) {
        QObject* delegate = navTabAt(nav_tabs, tab);
        if (delegate == nullptr)
            return failNavigationLifecycle("a navigation tab is missing");
        // The destination the user is already on is the one exception. A
        // blocking surface refuses every navigation, so greying the whole band
        // is right for the destinations the user would be leaving for -- but
        // the page underneath the surface stays enabled, and disabling it would
        // leave the band with no current destination at all. A recovery surface
        // raised at launch is the case that made it visible.
        const bool expected = tab == tab_for_page(blocked_page);
        if (delegate->property("enabled").toBool() != expected)
            return failNavigationLifecycle(expected ? "a blocking surface disabled the destination the user is on"
                                                    : "a blocking surface left an unselected navigation tab enabled");
    }
    (void)invokeNavigateTo(shell, 4);
    if (shell->property("currentPage").toInt() != blocked_page)
        return failNavigationLifecycle("navigation went through behind a blocking surface");
    recording_error->dismiss();
    if (!shell->property("navigationAllowed").toBool())
        return failNavigationLifecycle("dismissing the blocking surface did not restore navigation");

    session->close();
    if (!session->workspace().clips().empty())
        return failNavigationLifecycle("clearing the workspace retained clips");

    session->setEditContext(navigationTestEditContext());
    if (session->workspace().clips().empty())
        return failNavigationLifecycle("review navigation requires an existing editor timeline");
    if (!invokeNavigateTo(shell, 0) || !waitForDestinationReady(shell, 0, 5000))
        return failNavigationLifecycle("Record is unavailable for review navigation");
    auto* record_page = findShellPage(window, "quickRecordPage");
    auto* review = qobject_cast<exosnap::quick::RecordingReviewAdapter*>(
        record_page->property("recordingReview").value<QObject*>());
    if (!review)
        return failNavigationLifecycle("Record has no review adapter");
    review->open(navigationTestEditContext());
    review->session()->requestSeek(1234);
    const auto editor_revision = session->workspace().revision();
    const auto editor_selection = session->selectedClipIds();
    const auto editor_history = session->workspace().historyBytes();
    for (const auto destination : {exosnap::quick::ShellAdapter::SettingsPage, exosnap::quick::ShellAdapter::EditPage,
                                   exosnap::quick::ShellAdapter::DiagnosticsPage}) {
        if (!invokeNavigateTo(shell, destination) || !waitForCurrentPage(shell, destination, 5000) ||
            !waitForDestinationReady(shell, destination, 5000))
            return failNavigationLifecycle("review navigation failed");
        if (!review->active() || review->session()->positionMs() != 1234 || review->player()->playing())
            return failNavigationLifecycle("navigation lost or resumed the review session");
        if (session->workspace().revision() != editor_revision || session->selectedClipIds() != editor_selection ||
            session->workspace().historyBytes() != editor_history)
            return failNavigationLifecycle("normal navigation modified the editor workspace");
        if (!invokeNavigateTo(shell, 0) || !waitForCurrentPage(shell, 0, 5000))
            return failNavigationLifecycle("returning to the review failed");
        if (!review->active() || review->session()->positionMs() != 1234 || review->player()->playing())
            return failNavigationLifecycle("returning to Record replaced the paused review");
    }
    review->close();
    session->close();
    return 0;
}

// installTranslator does not take ownership, and the translator has to outlive
// every qsTr() that resolves through it -- so it is parented to the application
// and destroyed with it. The static analyser does not model Qt's parent
// ownership and reads the allocation as unowned; the suppression is scoped to
// this function so it can never cover an unrelated allocation.
// NOLINTBEGIN(clang-analyzer-cplusplus.NewDeleteLeaks)
void installPseudoLocalization(QApplication& app) {
    QCoreApplication::installTranslator(new exosnap::quick::PseudoLocalizationTranslator(&app));
}
// NOLINTEND(clang-analyzer-cplusplus.NewDeleteLeaks)

} // namespace

int main(int argc, char* argv[]) {
    // Must be the first statement: the DLL-search hardening has to precede any
    // LoadLibrary the Qt platform plugin triggers, and the interrupted-swap
    // repair has to precede anything that resolves a path inside the install
    // directory. See bootstrap/ProductionBootstrap.h.
    const exosnap::bootstrap::PreAppResult pre_app = exosnap::bootstrap::RunPreApplicationPhase();

    QStringList pre_application_arguments;
    pre_application_arguments.reserve(argc);
    for (int i = 0; i < argc; ++i)
        pre_application_arguments.push_back(QString::fromLocal8Bit(argv[i]));

    const bool isolated_edit_qualification = pre_application_arguments.contains(QStringLiteral("--auto-edit-qualify"));
    if (isolated_edit_qualification) {
#if defined(EXOSNAP_ENABLE_AUTO_RECORD_HARNESS)
        for (int i = 1; i < pre_application_arguments.size(); ++i) {
            const auto& argument = pre_application_arguments.at(i);
            if (argument.startsWith(QLatin1Char('-')) && !argument.startsWith(QStringLiteral("--auto-edit"))) {
                reportStartupError(QStringLiteral("--auto-edit-qualify accepts only --auto-edit options"));
                return 2;
            }
        }
        qputenv("QT_QPA_PLATFORM", "offscreen");
        qputenv("QT_QUICK_BACKEND", "software");
#else
        reportStartupError(QStringLiteral("--auto-edit-qualify requires a harness-enabled build"));
        return 2;
#endif
    }

#if defined(EXOSNAP_ENABLE_AUTO_RECORD_HARNESS)
    if (pre_application_arguments.contains(QStringLiteral("--auto-record-bare"))) {
        QCoreApplication app(argc, argv);
        const exosnap::bootstrap::PostAppResult post_app = exosnap::bootstrap::MarkApplicationConstructed();
        exosnap::bootstrap::ApplyApplicationMetadata();
        const QStringList arguments = QCoreApplication::arguments();

        QString flag_error;
        if (!exosnap::cli::ValidateCommandLine(arguments, &flag_error)) {
            reportStartupError(flag_error);
            return 2;
        }

        exosnap::auto_record::AutoRecordOptions options;
        QString parse_error;
        if (!exosnap::auto_record::ParseAutoRecordOptions(arguments, &options, &parse_error)) {
            reportStartupError(parse_error);
            return 2;
        }

        (void)exosnap::bootstrap::IsolateHarnessConfigDir(harnessConfigId(arguments));
        exosnap::bootstrap::BootstrapOptions bootstrap_options;
        bootstrap_options.suppress_single_instance = true;
        exosnap::bootstrap::ProductionBootstrap bootstrap(bootstrap_options);
        bootstrap.InitializeLogging(pre_app, post_app);
        bootstrap.InitializeCrashCapture();
        return exosnap::auto_record::RunAutoRecord(app, options);
    }
#else
    if (pre_application_arguments.contains(QStringLiteral("--auto-record-bare")) ||
        pre_application_arguments.contains(QStringLiteral("--capture-backend"))) {
        reportStartupError(QStringLiteral("--auto-record-bare and --capture-backend require a harness-enabled build"));
        return 2;
    }
#endif

    QQuickWindow::setGraphicsApi(isolated_edit_qualification ? QSGRendererInterface::Software
                                                             : QSGRendererInterface::Direct3D11);

    // No DWM redirection bitmap for this process's windows.
    //
    // A Qt Quick window renders nothing until it is visible, and between the two
    // DWM composes the window from a redirection bitmap nobody has written to --
    // an opaque, system near-white buffer. MEASURED before this line: a blank
    // block covering 68 % of the window rect for two to three frames at every
    // start. WS_EX_NOREDIRECTIONBITMAP removes the buffer itself, so there is
    // nothing to show; the same three-run measurement afterwards finds no frame
    // above the noise floor.
    //
    // The flag needs the flip swap-chain model and a D3D backend, which the line
    // above already pins. Set through Qt's own switch rather than by rewriting
    // the ex-style after creation: the style has to be present when the window is
    // CREATED, which is exactly the moment we would be too late for.
    //
    // qputenv, not a hard override: an operator debugging a compositing problem
    // can still force the redirection surface back on from the environment.
    if (!qEnvironmentVariableIsSet("QT_QPA_DISABLE_REDIRECTION_SURFACE"))
        qputenv("QT_QPA_DISABLE_REDIRECTION_SURFACE", "1");

#if defined(EXOSNAP_ENABLE_AUTO_RECORD_HARNESS) && !defined(QT_NO_DEBUG)
    if (qEnvironmentVariableIntValue("EXOSNAP_QML_PREVIEW") == 1) {
        QQmlDebuggingEnabler::enableDebugging(true);
    }
#endif
    QApplication app(argc, argv);
    exosnap::gamepad::RegisterInputMainThread();
#if defined(EXOSNAP_ENABLE_AUTO_RECORD_HARNESS) && !defined(QT_NO_DEBUG)
    if (qEnvironmentVariableIntValue("EXOSNAP_QML_PREVIEW") == 1) {
        // Qt snapshots debugger arguments on the first service-list assignment.
        QQmlDebuggingEnabler::setServices(
            {QStringLiteral("QmlPreview"), QStringLiteral("CanvasFrameRate"), QStringLiteral("EventReplay")});
    }
#endif
#if defined(EXOSNAP_ENABLE_AUTO_RECORD_HARNESS)
    if (qEnvironmentVariableIntValue("EXOSNAP_QML_PROFILE") == 1) {
        QQmlDebuggingEnabler::setServices(QQmlDebuggingEnabler::profilerServices());
        QQmlDebuggingEnabler::enableDebugging(true);
    }
#endif
    exosnap::engine::EnablePerformanceMeasurements(qEnvironmentVariableIntValue("EXOSNAP_PERFORMANCE_TRACE") == 1);
    // quitOnLastWindowClosed is deliberately left at Qt's default. Close-to-tray
    // REFUSES the close (requestClose() returns false) and only then hides the
    // window, which is structurally the same thing the Widgets shell does with
    // event->ignore() + hide(): a refused close never emits lastWindowClosed, so
    // hiding to the tray cannot quit the process out from under a recording.

    // The Qt Quick Controls style, pinned before a single line of QML loads.
    //
    // Without this call the style is whatever the platform default resolves to
    // — on Windows that is the Windows style, which in turn falls back to
    // Fusion for the controls it does not implement, while the files that
    // import QtQuick.Controls.Basic explicitly stay Basic. One binary would
    // then draw its controls from three different styles, and a Qt update
    // changing the platform default would silently restyle the application.
    //
    // Basic is the choice because that is what the ExoSnap design system is
    // built on: every visual decision lives in the Exo* components and the
    // theme tokens, so the style underneath must contribute as little of its
    // own opinion as possible.
    //
    // QQuickStyle::setStyle() outranks -style, QT_QUICK_CONTROLS_STYLE and
    // qtquickcontrols2.conf, so neither the environment nor a command line can
    // take the application somewhere else.
    QQuickStyle::setStyle(QStringLiteral("Basic"));

    // No Widgets style is chosen: the process draws no Widgets surface. The
    // tray menu, the one candidate, is a native Windows popup menu on this
    // platform (see NativeMenuAppearance.h), so a Widgets style could not have
    // reached it either way.

    const exosnap::bootstrap::PostAppResult post_app = exosnap::bootstrap::MarkApplicationConstructed();
    exosnap::bootstrap::ApplyApplicationMetadata();

    const QStringList arguments = QCoreApplication::arguments();

    // Before any parser looks at argv. Five parsers read the full argument list
    // and each skips what it does not own, which means a misspelled harness
    // option was ignored by all five: the run then succeeded without performing
    // the check it was asked for. Fail closed here instead, once, against the
    // registry of every option this binary understands.
    {
        QString flag_error;
        if (!exosnap::cli::ValidateCommandLine(arguments, &flag_error)) {
            reportStartupError(flag_error);
            return 2;
        }
    }

    if (arguments.contains(QStringLiteral("--visual-expand-all")) &&
        arguments.contains(QStringLiteral("--visual-collapse-all"))) {
        reportStartupError(QStringLiteral("--visual-expand-all and --visual-collapse-all are mutually exclusive"));
        return 2;
    }
    const QString profile_section = qEnvironmentVariable("EXOSNAP_VISUAL_PROFILE_SECTION");
    if (!visualOutputPath(arguments).isEmpty() && !profile_section.isEmpty() &&
        !QStringList{QStringLiteral("preset"), QStringLiteral("format"), QStringLiteral("quality"),
                     QStringLiteral("audio"), QStringLiteral("microphone"), QStringLiteral("audio-encoding"),
                     QStringLiteral("output"), QStringLiteral("webcam"), QStringLiteral("hotkeys")}
             .contains(profile_section)) {
        reportStartupError(QStringLiteral("--visual-test: unknown recording profile section %1").arg(profile_section));
        return 2;
    }
    const QString record_panel = qEnvironmentVariable("EXOSNAP_VISUAL_RECORD_PANEL");
    if (!visualOutputPath(arguments).isEmpty() && !record_panel.isEmpty() &&
        !QStringList{QStringLiteral("overlay-menu"), QStringLiteral("gamepad"), QStringLiteral("gamepad-hidden"),
                     QStringLiteral("gamepad-menu"), QStringLiteral("gamepad-device-menu"),
                     QStringLiteral("review-audio"), QStringLiteral("review-edit")}
             .contains(record_panel)) {
        reportStartupError(QStringLiteral("--visual-test: unknown recording panel %1").arg(record_panel));
        return 2;
    }
    // The Live Verify control channel. Explicit argv opt-in and nothing else: no
    // Debug default, no environment variable, no "looks like a developer
    // machine" heuristic. A malformed option is fatal rather than ignored — a
    // runner that believes it armed the channel and silently got a normal
    // application would report acceptance for a process it never drove.
    //
    // Deliberately NOT part of `diagnostic_mode` below: a verification launch
    // must be the real application, with the real single-instance guard, the
    // real tray and the real configuration directory. The runner isolates
    // configuration by setting EXOSNAP_CONFIG_DIR itself when a check calls for
    // it, so which profile is in force stays the check's decision.
    const exosnap::live_verify::ControlOptions live_verify_options =
        exosnap::live_verify::ParseControlOptions(arguments);
    if (live_verify_options.requested && !live_verify_options.error.isEmpty()) {
        reportStartupError(live_verify_options.error);
        return 2;
    }

    // The dev feed override. Refused outright in an official build and refused
    // on a malformed value, because a test that believes it is pointed at a
    // fixture and is actually talking to the production feed reports the wrong
    // thing -- and could act on a real release.
    const exosnap::services::UpdateFeedOverride update_feed_override =
        exosnap::services::ParseUpdateFeedOverride(arguments);
    if (update_feed_override.requested && !update_feed_override.error.isEmpty()) {
        reportStartupError(update_feed_override.error);
        return 2;
    }

    const bool preview_mode = arguments.contains(QStringLiteral("--preview-smoke-test")) ||
                              arguments.contains(QStringLiteral("--preview-lifecycle-test")) ||
                              arguments.contains(QStringLiteral("--preview-visual-test")) ||
                              arguments.contains(QStringLiteral("--preview-benchmark")) ||
                              arguments.contains(QStringLiteral("--still-frame-validation")) ||
                              arguments.contains(QStringLiteral("--target-refresh-validation")) ||
                              arguments.contains(QStringLiteral("--hwnd-audit"));
#if defined(EXOSNAP_ENABLE_AUTO_RECORD_HARNESS)
    // The frontend A/B benchmark. Unlike every other harness above, the window
    // must be VISIBLE and normally composited — measuring an off-screen or
    // minimised frontend would measure nothing the user ever pays for — so it
    // only joins the config-isolation/single-instance exemptions, not the
    // off-screen placement.
    const bool auto_record_requested = exosnap::auto_record::HasAutoRecordRequest(arguments);
    exosnap::auto_record::AutoRecordOptions auto_record_options;
    if (auto_record_requested) {
        QString parse_error;
        if (!exosnap::auto_record::ParseAutoRecordOptions(arguments, &auto_record_options, &parse_error)) {
            reportStartupError(parse_error);
            return 2;
        }
    }
    // The Edit -> Export half of the product flow. Parsed alongside the recording
    // options so a malformed value is rejected before anything records for a
    // minute and only then discovers it has nowhere to export to.
    const bool auto_edit_requested = exosnap::quick::AutoEditRequested(arguments);
    exosnap::quick::AutoEditOptions auto_edit_options;
    if (auto_edit_requested) {
        QString parse_error;
        if (!exosnap::quick::ParseAutoEditOptions(arguments, &auto_edit_options, &parse_error)) {
            reportStartupError(parse_error);
            return 2;
        }
    }
#else
    constexpr bool auto_record_requested = false;
    constexpr bool auto_edit_requested = false;
#endif
    const bool diagnostics_prewarm_test = arguments.contains(QStringLiteral("--diagnostics-prewarm-test"));
    const bool navigation_lifecycle_test =
        diagnostics_prewarm_test || arguments.contains(QStringLiteral("--navigation-lifecycle-test"));
    // Isolated and exempt from the single-instance guard like every other
    // harness, but NOT started no-activate: the state it drives is the window
    // state, and a window Windows was told not to activate is not the window the
    // user maximizes.
    const bool maximize_cycle = arguments.contains(QStringLiteral("--window-maximize-cycle"));
    const bool diagnostic_mode =
        preview_mode || auto_record_requested || auto_edit_requested || navigation_lifecycle_test || maximize_cycle ||
        arguments.contains(QStringLiteral("--smoke-test")) || arguments.contains(QStringLiteral("--visual-test"));

    // A harness runs the *real* application, and the real application persists
    // its live configuration while it runs. Aimed at the developer's own config
    // directory it overwrites their settings with the scenario's synthetic ones,
    // so isolation is unconditional rather than an opt-in variable — forgetting
    // the variable is exactly the mistake that destroys data. Must happen before
    // loading startup settings or constructing QuickApplication.
    if (diagnostic_mode)
        (void)exosnap::bootstrap::IsolateHarnessConfigDir(harnessConfigId(arguments));

    // Unconditional, and deliberately not gated on `diagnostic_mode`: the case
    // that matters most is a caller — the release packaging smoke, CI — that set
    // EXOSNAP_CONFIG_DIR itself and expects the launch to leave the real user's
    // tree alone. The QML engine's cache is the one thing EXOSNAP_CONFIG_DIR
    // does not reach on its own. Must precede QuickApplication, which owns the
    // engine.
    const QString config_error = exosnap::settings::InitializePortableDataDir(QCoreApplication::applicationDirPath());
    if (!config_error.isEmpty()) {
        reportStartupError(config_error);
        QMessageBox::critical(nullptr, QCoreApplication::applicationName(), config_error);
        return 2;
    }
    (void)exosnap::bootstrap::AlignQmlDiskCacheWithConfigDir();

    exosnap::bootstrap::BootstrapOptions bootstrap_options;
    // Every harness stays out of the single-instance guard: beyond a second
    // instance exiting immediately, the guard calls SetForegroundWindow on the
    // running window, which would yank focus off whatever the developer is doing.
    bootstrap_options.suppress_single_instance = diagnostic_mode;
    exosnap::bootstrap::ProductionBootstrap bootstrap(bootstrap_options);
    bootstrap.InitializeLogging(pre_app, post_app);

    if (bootstrap.AcquireSingleInstance() == exosnap::bootstrap::SingleInstanceOutcome::AlreadyRunning)
        return 0;

    bootstrap.InitializeCrashCapture();
    if (bootstrap.RunSentryTestEventIfRequested() == exosnap::bootstrap::SentryTestEventOutcome::SentExitNow)
        return 0;

    const QIcon app_icon = exosnap::bootstrap::InstallApplicationIcon();

    // Startup-geometry measurement seam. Must be armed before load(), which is
    // where the persisted rect is resolved and the window is created. Also
    // available as EXOSNAP_WINDOW_TRACE=1 so a launch that cannot take extra argv
    // (a shortcut, the updater's relaunch) can still be traced.
    if (arguments.contains(QStringLiteral("--window-trace")) || maximize_cycle) {
        exosnap::quick::SetWindowGeometryTraceEnabled(true);
        // Before the window exists: the messages that decide its first rect are
        // sent during creation, so a filter installed afterwards would miss the
        // only part of the sequence worth measuring.
        exosnap::quick::InstallStartupMessageTrace();
        // The cycle happens after the first frame, which is where the trace
        // normally stops itself.
        if (maximize_cycle)
            exosnap::quick::SetStartupMessageTracePersistent(true);
    }

    // Harness-only: controlled text expansion for the 860x700 layout regression
    // pass (QCR-511). Installed BEFORE the engine loads, so every qsTr() in QML
    // resolves through it on its first evaluation and no retranslate() call is
    // needed. argv-only by design — see PseudoLocalization.h.
    // QSettings can share parsed values across readers without repeating an
    // earlier format error. Language and consent must use the same snapshot.
    auto startup_settings = exosnap::AppSettingsStore().Load();
    const int language_argument = arguments.indexOf(QStringLiteral("--ui-language"));
    const QString language = language_argument >= 0 && language_argument + 1 < arguments.size()
                                 ? arguments.at(language_argument + 1)
                                 : startup_settings.ui_language;
    exosnap::i18n::InstallLanguage(app, language);
    if (arguments.contains(QStringLiteral("--pseudo-localize")))
        installPseudoLocalization(app);

    exosnap::quick::QuickApplication quick_application(std::move(startup_settings));
    quick_application.applyVerifyUpdateReinstallMode(exosnap::services::HasVerifyUpdateReinstallRequest(arguments));
    quick_application.applyUpdateFeedOverride(update_feed_override.base_url);
    // The child updater gets an automation endpoint ONLY when this process has
    // one. Same run id, different role in the pipe name, so a runner
    // that is already driving this process can reach the updater it starts
    // without discovering anything.
    quick_application.applyUpdaterAutomationRunId(live_verify_options.requested ? live_verify_options.run_id
                                                                                : QString());
    // A --visual-test sweep is one process per scenario and a benchmark run
    // measures the frontend, not the notification area; neither should drop an
    // ExoSnap icon into the developer's tray. --smoke-test is deliberately NOT in
    // this list: it is what proves the tray still constructs and tears down
    // inside the real application.
    quick_application.applyTraySuppression(preview_mode || auto_record_requested || auto_edit_requested ||
                                           navigation_lifecycle_test ||
                                           arguments.contains(QStringLiteral("--visual-test")));

    if (isolated_edit_qualification)
        quick_application.applyIsolatedEditHarness();

    if (!quick_application.load(diagnostic_mode && !maximize_cycle))
        return -1;

    const auto roots = quick_application.engine().rootObjects();
    auto* root_window = roots.isEmpty() ? nullptr : qobject_cast<QQuickWindow*>(roots.constFirst());

    if (root_window != nullptr) {
        // The Qt-level window icon only covers what Qt itself draws; the taskbar
        // and Alt-Tab read the native ICON_SMALL/ICON_BIG slots, which stay empty
        // unless WM_SETICON is sent against the real HWND.
        if (!app_icon.isNull())
            root_window->setIcon(app_icon);
        exosnap::bootstrap::ApplyNativeWindowIcons(reinterpret_cast<void*>(root_window->winId()));

        // frameSwapped fires on the render thread; the milestone is recorded on
        // the GUI thread via the queued connection so AppLog and StartupTrace are
        // only ever touched from one thread. The elapsed value is read in the
        // slot, so it carries a few hundred microseconds of queue latency — far
        // below the resolution this milestone is read at.
        QObject::connect(root_window, &QQuickWindow::frameSwapped, &app, [&bootstrap]() {
            static bool recorded = false;
            if (recorded)
                return;
            recorded = true;
            bootstrap.RecordStartupMilestone(QStringLiteral("first-paint"),
                                             exosnap::diagnostics::StartupClock().elapsed());
        });

        // Idle-time pre-warm: incubates the four lazily-loaded destinations in
        // the background, Settings first (by far the most expensive), so a
        // user's first real click on any of them pays nothing. Off in every
        // harness/diagnostic run -- diagnostic_mode covers --visual-test and
        // --auto-record along with the rest -- because a deterministic run
        // must not have this extra, unaccounted-for work in flight.
        //
        // --cursor-audit is not part of diagnostic_mode (it deliberately keeps
        // the tray and the rest of a normal launch, unlike the others), but it
        // measures cursor shapes over live hover state and has no use for
        // unrelated background rendering competing with it either.
        const bool prewarm_suppressed = diagnostic_mode || arguments.contains(QStringLiteral("--cursor-audit"));
        if (!prewarm_suppressed) {
            QObject* shell = root_window->findChild<QObject*>(QStringLiteral("quickAppShell"));
            if (shell != nullptr) {
                QObject::connect(root_window, &QQuickWindow::frameSwapped, &app, [&app, &quick_application, shell]() {
                    static bool armed = false;
                    if (armed)
                        return;
                    armed = true;

                    auto queue = std::make_shared<QList<int>>(QList<int>{
                        exosnap::quick::ShellAdapter::SettingsPage, exosnap::quick::ShellAdapter::DiagnosticsPage,
                        exosnap::quick::ShellAdapter::LogsPage, exosnap::quick::ShellAdapter::AboutPage});

                    auto start_next = std::make_shared<std::function<void()>>();
                    auto poll_current = std::make_shared<std::function<void()>>();

                    // loadDestination() is idempotent by loader status, so this
                    // is harmless if the user already navigated there directly
                    // -- that navigation's own call already started the load,
                    // and this one finds it already under way or done.
                    *start_next = [shell, queue, poll_current]() {
                        if (queue->isEmpty())
                            return;
                        exosnap::diagnostics::AppLog::info(QStringLiteral("perf"),
                                                           QStringLiteral("prewarm-start page=%1 %2 ms")
                                                               .arg(queue->constFirst())
                                                               .arg(exosnap::diagnostics::StartupClock().elapsed()));
                        QMetaObject::invokeMethod(shell, "loadDestination", Q_ARG(int, queue->constFirst()));
                        (*poll_current)();
                    };
                    // Sequential on purpose: starting the next destination only
                    // once this one reports Loader.Ready keeps the pre-warm from
                    // competing with itself for the engine's incubation budget.
                    // A page the user navigates to directly is unaffected --
                    // that load runs immediately, on its own loader, whichever
                    // queue position this sequencer happens to be at.
                    *poll_current = [&app, shell, queue, poll_current, start_next]() {
                        if (queue->isEmpty())
                            return;
                        bool ready = false;
                        QMetaObject::invokeMethod(shell, "destinationReady", Q_RETURN_ARG(bool, ready),
                                                  Q_ARG(int, queue->constFirst()));
                        if (!ready) {
                            QTimer::singleShot(50, &app, *poll_current);
                            return;
                        }
                        exosnap::diagnostics::AppLog::info(QStringLiteral("perf"),
                                                           QStringLiteral("prewarm-ready page=%1 %2 ms")
                                                               .arg(queue->constFirst())
                                                               .arg(exosnap::diagnostics::StartupClock().elapsed()));
                        queue->removeFirst();
                        QTimer::singleShot(0, &app, *start_next);
                    };

                    // QuickApplication predates this sequencer and is not a
                    // QObject, so there is no signal to connect to for "the
                    // capability probe just finished" -- a short poll after the
                    // shell's first frame is the cheap equivalent.
                    auto wait_for_probe = std::make_shared<std::function<void()>>();
                    *wait_for_probe = [&app, &quick_application, start_next, wait_for_probe]() {
                        if (!quick_application.capabilityProbeFinished()) {
                            QTimer::singleShot(50, &app, *wait_for_probe);
                            return;
                        }
                        (*start_next)();
                    };
                    (*wait_for_probe)();
                });
            }
        }
    }

    // ---- Live Verify control channel ----------------------------------------
    // Declared after `quick_application` so it is destroyed BEFORE it: the pipe
    // worker hands requests to this thread and the source borrows the
    // application's adapters, so the endpoint has to be gone before any of that
    // is torn down. Both stay null on a normal launch — no pipe, no thread, no
    // log line.
    std::unique_ptr<exosnap::quick::QuickLiveVerifySource> live_verify_source;
    std::unique_ptr<exosnap::live_verify::LiveVerifyControlServer> live_verify_server;
    if (live_verify_options.requested) {
        // Replace the camera before anything can start recording. Only under the
        // control channel, and never persisted: a measurement of what the PiP
        // overlay does needs a webcam that cannot itself cause a recomposition,
        // and every real camera does on every delivered sample. Without the flag
        // the shipping path is untouched.
        if (arguments.contains(QStringLiteral("--live-verify-static-webcam"))) {
            if (auto* coordinator = quick_application.recordingCoordinator(); coordinator != nullptr) {
                coordinator->UseStaticVerificationWebcam(640, 360);
            }
        }
        live_verify_source = std::make_unique<exosnap::quick::QuickLiveVerifySource>(quick_application, root_window);
        live_verify_server = std::make_unique<exosnap::live_verify::LiveVerifyControlServer>(
            live_verify_source.get(), live_verify_options.run_id);
        QString control_error;
        if (!live_verify_server->Start(&control_error)) {
            qCritical().noquote() << QStringLiteral("Live Verify control endpoint unavailable: %1").arg(control_error);
            return 3;
        }

        auto* server = live_verify_server.get();
        auto* source = live_verify_source.get();

        // Events, not polling. Each one reuses an existing signal; none of them
        // introduces a second idea of the state it reports.
        //
        // The update child is the one event that is not a state change of THIS
        // process: it carries the pid, the staged binary and the endpoint of the
        // updater that was just started, so a runner attaches to a process it
        // caused instead of watching for a pipe to appear.
        if (auto* updates = quick_application.updateService()) {
            QObject::connect(updates, &exosnap::UpdateService::updaterLaunched, server, [server, source]() {
                server->EmitEvent(QStringLiteral("update.updaterLaunched"), source->UpdaterLaunchSnapshot());
            });
        }
        if (auto* record = quick_application.recordViewModelAdapter()) {
            auto last_state = std::make_shared<int>(record->state());
            QObject::connect(record, &exosnap::quick::RecordViewModelAdapter::changed, server,
                             [server, source, record, last_state]() {
                                 if (record->state() == *last_state)
                                     return;
                                 *last_state = record->state();
                                 server->EmitEvent(QStringLiteral("record.stateChanged"), source->RecordSnapshot());
                                 // Completed/Failed are the two states in which a
                                 // result exists to read. Emitted from the same
                                 // transition rather than from a second callback,
                                 // because the coordinator's result-callback slot
                                 // is single-occupancy and already owned.
                                 const bool terminal =
                                     record->state() == static_cast<int>(exosnap::UiRecordingState::Completed) ||
                                     record->state() == static_cast<int>(exosnap::UiRecordingState::Failed);
                                 if (terminal)
                                     server->EmitEvent(QStringLiteral("record.resultReady"), source->RecordResult());
                             });
        }
        if (root_window != nullptr) {
            QObject::connect(root_window, &QQuickWindow::screenChanged, server, [server, source](QScreen*) {
                server->EmitEvent(QStringLiteral("window.screenChanged"), source->WindowSnapshot());
            });
        }
        // Protocol 2's general settle signal. The source advances its revision
        // only when the observable state actually differs, so this fires on real
        // changes and not on every elapsed-time tick — which is what makes it
        // something a runner can wait on. It also gives the three blocking
        // surfaces their first observable transition: they had no event at all,
        // so a check could not even see the state that made record.start refuse.
        QObject::connect(
            source, &exosnap::quick::QuickLiveVerifySource::observableStateChanged, server, [server, source]() {
                server->EmitEvent(QStringLiteral("ui.stateChanged"),
                                  exosnap::live_verify::StateToJson(source->State(), source->StateRevision()));
            });
        // Queued so it lands after the event loop starts and the first frame is
        // on its way; a client connecting later simply reads the snapshots.
        QTimer::singleShot(
            0, server, [server, source]() { server->EmitEvent(QStringLiteral("app.ready"), source->AppSnapshot()); });
    }

    const HWND preview_pattern =
        arguments.contains(QStringLiteral("--desktop-pattern")) ? createPreviewPatternWindow() : nullptr;
    if (preview_pattern != nullptr) {
        QObject::connect(&app, &QCoreApplication::aboutToQuit, &app,
                         [preview_pattern]() { DestroyWindow(preview_pattern); });
    }
    const QSize requested_size = visualWindowSize(arguments);
    if (requested_size.isValid())
        quick_application.applyHarnessWindowSize(requested_size);

    // Harness-only: a --visual-test capture shows a test card where the live
    // preview would be. A live preview photographs whatever is on the
    // developer's screen and changes from run to run. --desktop-pattern is a
    // request for the real capture path, so it keeps it, as does the explicit
    // --visual-live-preview.
    if (!visualOutputPath(arguments).isEmpty() && !arguments.contains(QStringLiteral("--visual-live-preview")) &&
        !arguments.contains(QStringLiteral("--desktop-pattern"))) {
        if (auto* preview = quick_application.recordPreviewAdapter())
            preview->setHarnessTestCard(true);
    }

    // Harness-only: selects which navigation destination a --visual-test capture
    // renders. Nav indices follow the canonical product order (Record, Settings,
    // Diagnostics, Logs, About).
    const QString visual_page = profile_section.isEmpty() ? optionValue(arguments, QStringLiteral("--visual-page"))
                                                          : QString::number(exosnap::quick::ShellAdapter::SettingsPage);
    if (!visual_page.isEmpty()) {
        bool page_ok = false;
        const int page_index = visual_page.toInt(&page_ok);
        if (page_ok) {
            if (auto* shell = root_window != nullptr ? root_window->findChild<QObject*>(QStringLiteral("quickAppShell"))
                                                     : nullptr) {
                shell->setProperty("currentPage", page_index);
            }
        }
    }

    // Harness-only: opens one of the popups that is now built on first use
    // instead of at page load (QCR-601, QCR-610), so a --visual-test capture can
    // photograph it. Without this the two surfaces would only be reachable by
    // driving the running application, which is exactly what the harness exists
    // to avoid. Queued, so the shell has finished its first layout — the picker
    // measures itself against the overlay it centres in.
    const QString visual_popup = optionValue(arguments, QStringLiteral("--visual-popup"));
    const auto open_visual_popup = [root_window, &quick_application, visual_popup](QString& error) {
        if (visual_popup.isEmpty())
            return true;
        const bool picker_popup = visual_popup == QLatin1String("source-picker") ||
                                  visual_popup == QLatin1String("source-picker-windows") ||
                                  visual_popup == QLatin1String("source-picker-search") ||
                                  visual_popup == QLatin1String("source-picker-filters");
        if (picker_popup) {
            auto* page =
                root_window != nullptr ? root_window->findChild<QObject*>(QStringLiteral("quickRecordPage")) : nullptr;
            if (page == nullptr)
                return false;
            QMetaObject::invokeMethod(page, "openSourcePicker");
            auto* picker = root_window->findChild<QObject*>(QStringLiteral("recordSourcePicker"));
            if (picker == nullptr || !picker->property("visible").toBool())
                return false;
            if (visual_popup != QLatin1String("source-picker"))
                QMetaObject::invokeMethod(picker, "selectTab", Q_ARG(int, 1));
            if (visual_popup == QLatin1String("source-picker-search"))
                picker->setProperty("windowQuery", QStringLiteral("Task"));
            if (visual_popup == QLatin1String("source-picker-filters"))
                QMetaObject::invokeMethod(picker, "openWindowFilters");
            bool ready = false;
            return QMetaObject::invokeMethod(picker, "visibleThumbnailsReady", Q_RETURN_ARG(bool, ready)) && ready;
        }
        if (visual_popup == QLatin1String("notification-hub")) {
            auto* notifications = quick_application.notificationsAdapter();
            if (notifications == nullptr)
                return false;
            notifications->openHub();
            return notifications->hubOpen() && hasVisiblePopup(root_window, "QQuickPopup");
        }
        if (visual_popup == QLatin1String("gamepad")) {
            auto* popup = root_window != nullptr
                              ? root_window->findChild<QObject*>(QStringLiteral("gamepadOverlayPopup"))
                              : nullptr;
            return popup != nullptr && QMetaObject::invokeMethod(popup, "open") && popup->property("visible").toBool();
        }
        error = QStringLiteral("unknown popup %1").arg(visual_popup);
        return false;
    };
    // Harness-only: raises one of the modal surfaces that nothing but an
    // interaction reaches. Without it the confirm and preset dialogs could only
    // be reviewed by reading their source, which is how a Qt default dialog --
    // system buttons, no ExoSnap control anywhere on it -- went unnoticed inside
    // a product that styles everything else.
    //
    // Opened from the capture sequence below, after the active page's loader is
    // Ready, never from a timer of its own: the Settings page that hosts the
    // preset dialogs is loader-built, and a fixed delay loses to a slow load, so
    // the capture photographed the page with no dialog on it.
    const QString visual_dialog = optionValue(arguments, QStringLiteral("--visual-dialog"));
    const auto open_visual_dialog = [root_window, visual_dialog](QString& error) {
        if (visual_dialog.isEmpty())
            return true;
        if (root_window == nullptr)
            return false;
        if (!QStringList{QStringLiteral("preset-delete"), QStringLiteral("preset-rename"),
                         QStringLiteral("preset-save-as"), QStringLiteral("close-guard")}
                 .contains(visual_dialog)) {
            error = QStringLiteral("unknown dialog %1").arg(visual_dialog);
            return false;
        }
        const bool profile_dialog = visual_dialog.startsWith(QLatin1String("preset-"));
        if (profile_dialog) {
            if (auto* shell = root_window->findChild<QObject*>(QStringLiteral("quickAppShell")))
                shell->setProperty("currentPage", static_cast<int>(exosnap::quick::ShellAdapter::SettingsPage));
        }
        QObject* host = profile_dialog ? root_window->findChild<QObject*>(QStringLiteral("quickSettingsPage"))
                                       : static_cast<QObject*>(root_window);
        if (host == nullptr) {
            return false;
        }
        // Typed args, not QVariant: a QML function declared with a typed
        // signature registers a typed meta-method, and a QVariant call
        // against it fails to match and returns false without invoking
        // anything.
        bool opened = false;
        QMetaObject::invokeMethod(host, "openHarnessDialog", Q_RETURN_ARG(bool, opened), Q_ARG(QString, visual_dialog));
        const bool name_popup =
            visual_dialog == QLatin1String("preset-save-as") || visual_dialog == QLatin1String("preset-rename");
        return opened && hasVisiblePopup(root_window, name_popup ? "QQuickPopup" : "QQuickDialog");
    };

    // Harness-only: renders a --visual-test capture in the named appearance and
    // accent.
    //
    // Driven through the settings adapter rather than straight into the token
    // singleton, so the Appearance card's own controls agree with the colours
    // the capture shows — a screenshot in Light whose segmented control reads
    // "Dark" is worse evidence than no screenshot.
    //
    // A capture WITHOUT these options is pinned to the product default rather
    // than left at whatever is in the scratch config dir. The harness config dir
    // is scratch, but it is not fresh: it survives between runs and the running
    // application persists its appearance into it, so a capture taken after a
    // `--visual-appearance light` run silently came out Light while claiming to
    // be the default. A screenshot whose colours depend on which capture ran
    // before it is not evidence of anything.
    const QString visual_appearance = optionValue(arguments, QStringLiteral("--visual-appearance"));
    const QString visual_accent = optionValue(arguments, QStringLiteral("--visual-accent"));
    if (!visualOutputPath(arguments).isEmpty()) {
        const QString appearance = visual_appearance.isEmpty() ? QStringLiteral("dark") : visual_appearance;
        const QString accent = visual_accent.isEmpty() ? QStringLiteral("aqua") : visual_accent;
        if (auto* settings = quick_application.settingsAdapter()) {
            settings->setAppearanceId(appearance);
            settings->setAccentId(accent);
        } else if (auto* tokens = quick_application.engine().singletonInstance<exosnap::quick::QuickThemeTokens*>(
                       QStringLiteral("ExoSnap.Quick"), QStringLiteral("QuickThemeTokens"))) {
            tokens->setAppearance(appearance, accent);
        }

        // Harness-only: the desktop toast resolves its own colours from
        // services::ShellAppearanceId, which reads the machine's real registry
        // key rather than anything --visual-appearance touches -- so without
        // this, a capture asking for the Light shell silently got whatever
        // this machine's own taskbar theme happens to be. Applied AFTER the
        // settings write above, which re-derives the shell appearance from the
        // real registry as a side effect of applyThemeFromSettings() and would
        // otherwise overwrite this override immediately.
        const QString visual_shell_appearance = optionValue(arguments, QStringLiteral("--visual-shell-appearance"));
        if (!visual_shell_appearance.isEmpty()) {
            if (auto* tokens = quick_application.engine().singletonInstance<exosnap::quick::QuickThemeTokens*>(
                    QStringLiteral("ExoSnap.Quick"), QStringLiteral("QuickThemeTokens"))) {
                tokens->setShellAppearance(visual_shell_appearance);
            }
        }
    }

    // Harness-only: scrolls the Settings page to its end so a capture can reach
    // the cards below the fold. Appearance is the last of them, and no window
    // height on a real display reaches it — the window is clamped to the screen
    // work area long before the content ends.
    // Harness-only: Expert mode, for a capture of the surfaces that have two
    // arrangements. Settings and Diagnostics both key off the SAME product
    // setting, so this is one switch rather than one per page -- and it goes
    // through the settings adapter, which is what the Appearance card's own
    // controls read, so a capture cannot show an Expert page under a toggle that
    // says Simple.
    //
    // Applied in BOTH directions, always. The harness config directory is scratch
    // but it is not fresh: it survives between runs and the application persists
    // Expert mode into it, so a capture taken after a --visual-expert run came out
    // in Expert while claiming to be the default view. Same trap the appearance
    // options already document, and the same fix -- pin it rather than leave it.
    {
        const bool expert = arguments.contains(QStringLiteral("--visual-expert"));
        QTimer::singleShot(0, &app,
                           [&quick_application, expert]() { quick_application.applyHarnessExpertMode(expert); });
    }

    // Harness-only: where a long page is scrolled, as a fraction of its own
    // scrollable height. A page that needs three screens to show its sections
    // cannot be reviewed from one capture of its top, and a reviewer given only
    // the top reports the rest as missing.
    //
    // Applied from the capture sequence below, like --visual-dialog: the page is
    // loader-built and its contentHeight is only final once its sections are
    // laid out, and a fixed delay loses to a slow load and photographs the top.
    const QString visual_scroll = optionValue(arguments, QStringLiteral("--visual-scroll"));
    const auto apply_visual_scroll = [root_window, visual_scroll]() {
        bool fraction_ok = false;
        const double fraction = visual_scroll.toDouble(&fraction_ok);
        if (!fraction_ok || root_window == nullptr || root_window->contentItem() == nullptr)
            return;
        // The VISUAL tree, not findChildren(): a page built by a Loader is
        // not a QObject child of the shell, and a QObject walk from the
        // content item never reaches the flickable that holds it. Same
        // reason --cursor-audit walks childItems().
        int scrolled = 0;
        const std::function<void(QQuickItem*)> visit = [&](QQuickItem* item) {
            if (item == nullptr)
                return;
            if (item->inherits("QQuickFlickable")) {
                const double content = item->property("contentHeight").toDouble();
                const double range = content - item->height();
                if (range > 0.0) {
                    item->setProperty("contentY", std::clamp(fraction, 0.0, 1.0) * range);
                    ++scrolled;
                }
            }
            for (QQuickItem* child : item->childItems())
                visit(child);
        };
        visit(root_window->contentItem());
        if (scrolled == 0)
            qWarning("--visual-scroll: nothing on this page scrolls");
    };

    // Harness-only: scrolls Settings to its last card, which no window height on
    // a real display reaches. Applied from the capture sequence for the same
    // reason as --visual-scroll.
    const bool settings_visual_bottom = arguments.contains(QStringLiteral("--settings-visual-bottom"));
    const auto apply_settings_bottom = [root_window]() {
        auto* page =
            root_window != nullptr ? root_window->findChild<QObject*>(QStringLiteral("quickSettingsPage")) : nullptr;
        if (page == nullptr) {
            qWarning("--settings-visual-bottom: no quickSettingsPage; is --visual-page set to Settings?");
            return;
        }
        QMetaObject::invokeMethod(page, "scrollToBottom");
    };

    const QString record_visual_state = optionValue(arguments, QStringLiteral("--record-visual-state"));
    if (!record_visual_state.isEmpty()) {
        if (auto* shell =
                root_window != nullptr ? root_window->findChild<QObject*>(QStringLiteral("quickAppShell")) : nullptr) {
            shell->setProperty("currentPage", 0);
        }
        QTimer::singleShot(0, &app, [&quick_application, record_visual_state]() {
            if (!quick_application.applyRecordVisualScenario(record_visual_state))
                qWarning("--record-visual-state: no state named %s", qPrintable(record_visual_state));
        });

        // The scenario forces the Record page, because that is what it is a
        // scenario OF. An explicit --visual-page has to win anyway: "Settings
        // while a recording is running" is a state of the Settings page, and
        // without this it could only be described, never photographed. Queued
        // after the scenario's own singleShot, which is the only ordering that
        // survives it.
        if (!visual_page.isEmpty()) {
            QTimer::singleShot(0, &app, [root_window, visual_page]() {
                bool page_ok = false;
                const int page_index = visual_page.toInt(&page_ok);
                if (!page_ok)
                    return;
                if (auto* shell = root_window != nullptr
                                      ? root_window->findChild<QObject*>(QStringLiteral("quickAppShell"))
                                      : nullptr) {
                    shell->setProperty("currentPage", page_index);
                }
            });
        }
    }

    // Harness-only: seeds one of the runtime overlay surfaces (recovery,
    // recording error, crash report) so a --visual-test capture can photograph
    // it without a real crash or a real failed recording on this machine.
    const QString overlay_visual_state = optionValue(arguments, QStringLiteral("--overlay-visual-state"));
    if (!overlay_visual_state.isEmpty()) {
        const bool visual_capture = arguments.contains(QStringLiteral("--visual-test"));
        QTimer::singleShot(0, &app, [&app, &quick_application, overlay_visual_state, visual_capture]() {
            if (!quick_application.applyOverlayVisualScenario(overlay_visual_state)) {
                if (visual_capture) {
                    reportStartupError(
                        QStringLiteral("--overlay-visual-state: no state named %1").arg(overlay_visual_state));
                    app.exit(2);
                    return;
                }
                qWarning("--overlay-visual-state: no state named %s", qPrintable(overlay_visual_state));
            }
        });
    }

    if (arguments.contains(QStringLiteral("--smoke-test")))
        QTimer::singleShot(150, &app, &QCoreApplication::quit);

    // Queued rather than immediate: the shell's own Component.onCompleted is what
    // loads the landing destination, and the assertions below start from "nothing
    // but Record exists" — running before that completes would test a half-built
    // shell and pass for the wrong reason.
    if (navigation_lifecycle_test) {
        QTimer::singleShot(0, &app, [&app, root_window, &quick_application, diagnostics_prewarm_test]() {
            app.exit(diagnostics_prewarm_test ? runDiagnosticsPrewarmTest(root_window)
                                              : runNavigationLifecycleTest(root_window, quick_application));
        });
    }

    if (arguments.contains(QStringLiteral("--preview-smoke-test"))) {
        auto* deadline = new QTimer(&app);
        deadline->setInterval(50);
        int* attempts = new int(0);
        QObject::connect(deadline, &QTimer::timeout, &app, [&app, &quick_application, deadline, attempts]() {
            ++*attempts;
            if (quick_application.recordPreviewAdapter()->frameReady() || *attempts >= 120) {
                const bool ready = quick_application.recordPreviewAdapter()->frameReady();
                deadline->stop();
                delete attempts;
                app.exit(ready ? 0 : 3);
            }
        });
        deadline->start();
    }

    if (arguments.contains(QStringLiteral("--preview-lifecycle-test"))) {
        auto* shell =
            root_window != nullptr ? root_window->findChild<QObject*>(QStringLiteral("quickAppShell")) : nullptr;
        auto* lifecycle = new QTimer(&app);
        lifecycle->setInterval(50);
        int* state = new int(0);
        int* attempts = new int(0);
        QObject::connect(lifecycle, &QTimer::timeout, &app,
                         [&app, &quick_application, root_window, shell, lifecycle, state, attempts]() {
                             auto fail = [&app, lifecycle, state, attempts]() {
                                 lifecycle->stop();
                                 delete state;
                                 delete attempts;
                                 app.exit(5);
                             };
                             ++*attempts;
                             if (shell == nullptr || root_window == nullptr || *attempts > 300) {
                                 fail();
                                 return;
                             }
                             auto* adapter = quick_application.recordPreviewAdapter();
                             switch (*state) {
                             case 0:
                                 if (!adapter->frameReady())
                                     return;
                                 shell->setProperty("currentPage", 5);
                                 *state = 1;
                                 *attempts = 0;
                                 return;
                             case 1:
                                 if (adapter->active() || adapter->frameReady())
                                     return;
                                 shell->setProperty("currentPage", 0);
                                 *state = 2;
                                 *attempts = 0;
                                 return;
                             case 2:
                                 if (!adapter->frameReady())
                                     return;
                                 root_window->resize(root_window->width() + 96, root_window->height() + 54);
                                 root_window->showMinimized();
                                 *state = 3;
                                 *attempts = 0;
                                 return;
                             case 3:
                                 if (*attempts < 8)
                                     return;
                                 // Force destruction of the scene-graph-owned
                                 // D3D11 wrappers while the producer remains
                                 // alive. Restore must reopen the retained NT
                                 // handle instead of waiting for a new source.
                                 root_window->releaseResources();
                                 root_window->showNormal();
                                 root_window->requestActivate();
                                 *state = 4;
                                 *attempts = 0;
                                 return;
                             case 4:
                                 if (!adapter->frameReady())
                                     return;
                                 lifecycle->stop();
                                 delete state;
                                 delete attempts;
                                 app.exit(0);
                                 return;
                             default:
                                 fail();
                             }
                         });
        lifecycle->start();
    }

    const QString preview_visual_path = optionValue(arguments, QStringLiteral("--preview-visual-test"));
    if (!preview_visual_path.isEmpty()) {
        auto* wait_for_visual = new QTimer(&app);
        wait_for_visual->setInterval(50);
        int* attempts = new int(0);
        QObject::connect(
            wait_for_visual, &QTimer::timeout, &app,
            [&app, &quick_application, root_window, preview_visual_path, wait_for_visual, attempts]() {
                ++*attempts;
                if (!quick_application.recordPreviewAdapter()->frameReady()) {
                    if (*attempts < 200)
                        return;
                    wait_for_visual->stop();
                    delete attempts;
                    app.exit(3);
                    return;
                }
                wait_for_visual->stop();
                delete attempts;
                if (root_window != nullptr) {
                    if (QObject* page = root_window->findChild<QObject*>(QStringLiteral("quickRecordPage")))
                        page->setProperty("showMetricsOverlay", true);
                    root_window->setProperty("benchmarkInteractionActive", true);
                }
                QTimer::singleShot(1500, &app, [&app, root_window, preview_visual_path]() {
                    const bool saved = root_window != nullptr && root_window->grabWindow().save(preview_visual_path);
                    app.exit(saved ? 0 : 2);
                });
            });
        wait_for_visual->start();
    }

    if (arguments.contains(QStringLiteral("--hwnd-audit"))) {
        QTimer::singleShot(800, &app, [&app, root_window]() {
            const HWND hwnd = root_window != nullptr ? reinterpret_cast<HWND>(root_window->winId()) : nullptr;
            const int children = hwnd != nullptr ? childWindowCount(hwnd) : -1;
            qInfo("quick-hwnd-audit: child_hwnds=%d", children);

            // Second signal, same instrument: the frameless shell is only really
            // frameless if Windows reserves no non-client area. Without this the
            // audit could pass on a build that draws a native caption above our
            // own 40 px band — two title bars, zero child HWNDs.
            const LONG_PTR style = hwnd != nullptr ? GetWindowLongPtrW(hwnd, GWL_STYLE) : 0;
            const LONG_PTR ex_style = hwnd != nullptr ? GetWindowLongPtrW(hwnd, GWL_EXSTYLE) : 0;
            const NonClientInset inset = hwnd != nullptr ? nonClientInset(hwnd) : NonClientInset{};
            qInfo("quick-hwnd-audit: style=0x%08llx exstyle=0x%08llx caption=%d thickframe=%d border=%d "
                  "maximizebox=%d minimizebox=%d sysmenu=%d",
                  static_cast<unsigned long long>(style), static_cast<unsigned long long>(ex_style),
                  (style & WS_CAPTION) == WS_CAPTION ? 1 : 0, (style & WS_THICKFRAME) != 0 ? 1 : 0,
                  (style & WS_BORDER) != 0 ? 1 : 0, (style & WS_MAXIMIZEBOX) != 0 ? 1 : 0,
                  (style & WS_MINIMIZEBOX) != 0 ? 1 : 0, (style & WS_SYSMENU) != 0 ? 1 : 0);
            qInfo("quick-hwnd-audit: nonclient_inset=%d,%d,%d,%d native_titlebar=%d", inset.left, inset.top,
                  inset.right, inset.bottom, inset.top > 0 ? 1 : 0);

            // What Qt BELIEVES the frame to be. Windows reserves nothing (the
            // inset above is all zeroes), so any difference here is a frame that
            // exists only in Qt's own bookkeeping — and that difference is what
            // gets added to the window every time a persisted geometry is
            // restored, then persisted again.
            if (root_window != nullptr) {
                const QRect client = root_window->geometry();
                const QRect frame = root_window->frameGeometry();
                qInfo("quick-hwnd-audit: qt_geometry=%d,%d %dx%d qt_frame=%d,%d %dx%d qt_frame_margins=%d,%d,%d,%d",
                      client.x(), client.y(), client.width(), client.height(), frame.x(), frame.y(), frame.width(),
                      frame.height(), client.left() - frame.left(), client.top() - frame.top(),
                      frame.right() - client.right(), frame.bottom() - client.bottom());
            }

            // Two assertions, both of them invisible in a screenshot:
            //
            // The non-client area must be empty — a window whose title band is
            // its own must have Windows reserve nothing outside its client rect,
            // or a native caption is being drawn above the product's.
            //
            // The gesture style bits must be present. They are asserted rather
            // than only reported: WS_THICKFRAME carries the native resize drag,
            // Aero Snap and Win+Arrow; WS_MAXIMIZEBOX carries
            // double-click-to-maximize, drag-to-top and the Snap Layouts flyout;
            // WS_MINIMIZEBOX and WS_SYSMENU carry Win+Down and the window menu.
            // None of them look wrong in a screenshot, and WS_THICKFRAME went
            // missing silently once before -- Qt rewrites the whole style when it
            // applies Qt::FramelessWindowHint, and the bit was being set before
            // that rather than after. The old objection to asserting it (that Qt
            // then believes the window has an 8/31 px frame and misplaces it) does
            // not survive measurement: with the frameless hint applied Qt reports
            // frame margins of 0,0,0,0 with the bits set, which is what
            // qt_frame_margins above exists to keep honest.
            exosnap::quick::TraceWindowGeometry("settled", root_window);

            constexpr LONG_PTR kGestureStyles = WS_THICKFRAME | WS_MAXIMIZEBOX | WS_MINIMIZEBOX | WS_SYSMENU;
            const bool chrome_clean = hwnd != nullptr && inset.isEmpty() && (style & kGestureStyles) == kGestureStyles;
            app.exit(children == 0 && chrome_clean ? 0 : 1);
        });
    }

    // Harness-only: does a declared pointing hand actually reach the desktop?
    //
    // Every clickable control in this product declares
    // `HoverHandler { cursorShape: Qt.PointingHandCursor }`, and a QML test can
    // only confirm that the declaration exists. The cursor a user sees is set by
    // SetCursor() inside Qt's Windows plugin, which runs only while the platform
    // layer believes the pointer is inside the window -- and it learns that from
    // real mouse messages, not from a delivered QMouseEvent. So the audit walks
    // the live scene, reports the pointer over each hand-declaring control with
    // WM_MOUSEMOVE, and compares two answers: what Qt thinks the window cursor is
    // and what the OS is actually carrying. A control where those disagree is the
    // defect; a control where both say arrow is a declaration that never fires.
    //
    // WM_MOUSEMOVE is SENT to our own window. It moves no pointer, takes no focus
    // and synthesizes no input, which is the same trade --window-maximize-cycle
    // already makes with WM_NCHITTEST.
    if (arguments.contains(QStringLiteral("--cursor-audit"))) {
        QTimer::singleShot(2500, &app, [&app, root_window]() {
            const HWND hwnd = root_window != nullptr ? reinterpret_cast<HWND>(root_window->winId()) : nullptr;
            if (hwnd == nullptr || root_window->contentItem() == nullptr) {
                qWarning("cursor-audit: FAIL no window to probe");
                app.exit(2);
                return;
            }

            const HCURSOR hand = LoadCursorW(nullptr, IDC_HAND);
            const HCURSOR arrow = LoadCursorW(nullptr, IDC_ARROW);
            const HCURSOR entry_cursor = GetCursor();
            const double dpr = root_window->devicePixelRatio();
            auto* shell = root_window->findChild<QObject*>(QStringLiteral("quickAppShell"));

            const auto settle = [](int ms) {
                QElapsedTimer timer;
                timer.start();
                while (!timer.hasExpired(ms))
                    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            };

            // A QQuickItem's own class name is usually QQuickItem or a generated
            // QMLTYPE, neither of which names a control. The nearest ancestor that
            // came from a .qml file does.
            const auto describe = [](QQuickItem* item) {
                for (QQuickItem* node = item; node != nullptr; node = node->parentItem()) {
                    if (!node->objectName().isEmpty())
                        return node->objectName();
                    const QString type = QString::fromLatin1(node->metaObject()->className());
                    if (type.startsWith(QLatin1String("Exo")) || type.startsWith(QLatin1String("Record")) ||
                        type.startsWith(QLatin1String("Settings")) || type.startsWith(QLatin1String("Edit")) ||
                        type.startsWith(QLatin1String("Notification")) ||
                        type.startsWith(QLatin1String("Diagnostics"))) {
                        return type.section(QLatin1Char('_'), 0, 0);
                    }
                }
                return QStringLiteral("unnamed");
            };

            struct Probe {
                QQuickItem* item = nullptr;
                QString name;
            };

            int total = 0;
            int agreed = 0;
            int disabled = 0;
            int clipped = 0;
            int qt_only = 0;
            int neither = 0;

            // Every navigation destination, because the pages are built on first
            // use: an audit that only ever sees Record reports on a fifth of the
            // product's controls and calls that clean.
            const QStringList page_names{QStringLiteral("record"),      QStringLiteral("settings"),
                                         QStringLiteral("diagnostics"), QStringLiteral("logs"),
                                         QStringLiteral("about"),       QStringLiteral("edit")};
            for (int page = 0; page < page_names.size(); ++page) {
                if (shell != nullptr)
                    shell->setProperty("currentPage", page);
                // A destination is loaded asynchronously, so a fixed settle audits
                // whatever happens to be on screen when it expires: the previous
                // page's controls, already hidden, read as controls that lost their
                // pointing hand. Wait for the page the shell was asked for.
                if (shell == nullptr || !waitForDestinationReady(shell, page, 20000)) {
                    qWarning("cursor-audit: FAIL page=%s never finished loading", qPrintable(page_names.at(page)));
                    app.exit(2);
                    return;
                }
                settle(300);

                QList<Probe> probes;
                // The VISUAL tree, not findChildren(): an item created by a Loader,
                // a Repeater or a page document is not a QObject child of the shell,
                // and a QObject walk from the content item sees a fraction of the
                // scene. Handlers are QObject children of the item they act on, so
                // the two walks have to be nested.
                const std::function<void(QQuickItem*)> visit = [&](QQuickItem* item) {
                    if (item == nullptr)
                        return;
                    for (QObject* object : item->children()) {
                        if (object == nullptr || !object->inherits("QQuickHoverHandler"))
                            continue;
                        if (object->property("cursorShape").toInt() != static_cast<int>(Qt::PointingHandCursor))
                            continue;
                        if (!item->isVisible() || item->width() <= 0.0 || item->height() <= 0.0)
                            continue;
                        probes.append(Probe{item, describe(item)});
                        break;
                    }
                    for (QQuickItem* child : item->childItems())
                        visit(child);
                };
                visit(root_window->contentItem());

                int page_probed = 0;
                int page_failed = 0;
                for (const Probe& probe : probes) {
                    const QPointF centre =
                        probe.item->mapToScene(QPointF(probe.item->width() / 2.0, probe.item->height() / 2.0));
                    if (centre.x() < 0.0 || centre.y() < 0.0 || centre.x() >= root_window->width() ||
                        centre.y() >= root_window->height()) {
                        continue;
                    }
                    // Inside the window rect is not the same as on screen. A row
                    // scrolled past the end of its view still reports a scene
                    // position over the page, and hovering it reaches whatever is
                    // actually drawn there -- which is a scrolled-away control, not
                    // a cursor defect.
                    bool clipped_away = false;
                    for (QQuickItem* node = probe.item->parentItem(); node != nullptr; node = node->parentItem()) {
                        if (!node->clip())
                            continue;
                        if (!node->contains(node->mapFromScene(centre))) {
                            clipped_away = true;
                            break;
                        }
                    }
                    if (clipped_away) {
                        ++clipped;
                        continue;
                    }
                    const auto x = static_cast<WORD>(std::lround(centre.x() * dpr));
                    const auto y = static_cast<WORD>(std::lround(centre.y() * dpr));
                    const auto probeOnce = [&]() {
                        SendMessageW(hwnd, WM_MOUSEMOVE, 0, MAKELPARAM(x, y));
                        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
                    };
                    probeOnce();

                    Qt::CursorShape qt_shape = root_window->cursor().shape();
                    HCURSOR os_cursor = GetCursor();
                    // GetCursor() reads state the machine's real pointer also
                    // writes: a developer moving the mouse across another window
                    // mid-run lands as a one-probe disagreement. A second reading
                    // costs nothing on a clean run and removes that whole class of
                    // false report; a real defect fails both times.
                    if (qt_shape != Qt::PointingHandCursor || os_cursor != hand) {
                        settle(60);
                        probeOnce();
                        qt_shape = root_window->cursor().shape();
                        os_cursor = GetCursor();
                    }
                    const bool qt_hand = qt_shape == Qt::PointingHandCursor;
                    const bool os_hand = os_cursor == hand;
                    ++total;
                    ++page_probed;
                    // A disabled control is not a defect with the arrow on it: Qt
                    // delivers no hover to a disabled item, and the arrow is what
                    // the product wants there anyway. Counted, so a page that went
                    // entirely disabled cannot pass as a page that was audited.
                    if (!probe.item->isEnabled()) {
                        ++disabled;
                        if (os_hand)
                            qWarning("cursor-audit: %s/%s at %.0f,%.0f is DISABLED but shows a pointing hand",
                                     qPrintable(page_names.at(page)), qPrintable(probe.name), centre.x(), centre.y());
                        continue;
                    }
                    if (qt_hand && os_hand) {
                        ++agreed;
                        continue;
                    }
                    // Only the disagreements are named. A clean run over two hundred
                    // controls is a summary line, not a wall of evidence nobody reads.
                    ++page_failed;
                    if (qt_hand)
                        ++qt_only;
                    else
                        ++neither;
                    qWarning("cursor-audit: %s/%s at %.0f,%.0f qt_shape=%d os=%s verdict=%s",
                             qPrintable(page_names.at(page)), qPrintable(probe.name), centre.x(), centre.y(),
                             static_cast<int>(qt_shape),
                             os_cursor == hand    ? "IDC_HAND"
                             : os_cursor == arrow ? "IDC_ARROW"
                                                  : "other",
                             qt_hand ? "os-lost-it" : "never-fired");
                }
                qInfo("cursor-audit: page=%s probed=%d failed=%d", qPrintable(page_names.at(page)), page_probed,
                      page_failed);
            }

            // The pointer is not really here, so whatever the desktop was carrying
            // before this ran is what it must carry after.
            if (entry_cursor != nullptr)
                SetCursor(entry_cursor);

            if (total == 0) {
                qWarning("cursor-audit: FAIL no visible control declares a pointing hand");
                app.exit(3);
                return;
            }
            qInfo("cursor-audit: probes=%d agreed=%d disabled=%d clipped=%d os_lost_it=%d never_fired=%d", total,
                  agreed, disabled, clipped, qt_only, neither);
            app.exit(qt_only == 0 && neither == 0 ? 0 : 1);
        });
    }

    // Harness-only: drives the product's own maximize/restore path and checks the
    // result against Windows rather than against Qt.
    //
    // The window state is the one part of the chrome no fixture can reach.
    // QT_QPA_PLATFORM=offscreen has no HWND, so IsZoomed, WINDOWPLACEMENT and the
    // WS_MAXIMIZE bit -- the only authoritative answers to "is this window
    // maximized" -- do not exist there. The alternative is a developer performing
    // the gesture by hand, which is not a regression check.
    //
    // argv-configured, never input synthesis: the toggle is the same QML function
    // the Maximize button calls, so a run exercises the shipped path.
    if (arguments.contains(QStringLiteral("--window-maximize-cycle"))) {
        struct CycleState {
            int step = 0;
            int windowed_edges = 0;
            RECT baseline{};
        };
        auto state = std::make_shared<CycleState>();
        auto* cycle = new QTimer(&app);
        cycle->setInterval(700);
        QObject::connect(cycle, &QTimer::timeout, &app, [&app, root_window, cycle, state]() {
            const HWND hwnd = root_window != nullptr ? reinterpret_cast<HWND>(root_window->winId()) : nullptr;
            if (hwnd == nullptr) {
                cycle->stop();
                app.exit(3);
                return;
            }
            const auto sameRect = [](const RECT& a, const RECT& b) {
                return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
            };
            // WM_NCHITTEST sent straight to the window, which is how the resize
            // gating becomes observable without a mouse: the message reaches the
            // same filter a real drag would, moves no cursor and takes no focus.
            const auto hitTest = [hwnd](LONG x, LONG y) {
                return static_cast<LRESULT>(
                    SendMessageW(hwnd, WM_NCHITTEST, 0, MAKELPARAM(static_cast<WORD>(x), static_cast<WORD>(y))));
            };
            const auto resizeEdgeCount = [&hitTest](const RECT& rect) {
                const LONG mid_x = (rect.left + rect.right) / 2;
                const LONG mid_y = (rect.top + rect.bottom) / 2;
                const POINT probes[] = {{mid_x, rect.top + 1},         {mid_x, rect.bottom - 2},
                                        {rect.left + 1, mid_y},        {rect.right - 2, mid_y},
                                        {rect.left + 1, rect.top + 1}, {rect.right - 2, rect.bottom - 2}};
                int edges = 0;
                for (const POINT& probe : probes) {
                    const LRESULT code = hitTest(probe.x, probe.y);
                    if (code >= HTLEFT && code <= HTBOTTOMRIGHT)
                        ++edges;
                }
                return edges;
            };
            const auto report = [hwnd](const char* stage, RECT* normal_out) {
                RECT rect{};
                GetWindowRect(hwnd, &rect);
                WINDOWPLACEMENT placement{};
                placement.length = sizeof(placement);
                const bool have_placement = GetWindowPlacement(hwnd, &placement) != FALSE;
                const RECT& normal = placement.rcNormalPosition;
                // restore_to_max is printed as "-" unless showCmd is
                // SW_SHOWMINIMIZED. WPF_RESTORETOMAXIMIZED is documented as
                // valid ONLY then, so reporting the raw bit in any other state
                // publishes a number that carries no meaning -- and a reader
                // (this one included) will reason from it anyway.
                const bool restore_flag_valid = have_placement && placement.showCmd == SW_SHOWMINIMIZED;
                const char* restore_to_max =
                    !restore_flag_valid ? "-" : ((placement.flags & WPF_RESTORETOMAXIMIZED) != 0 ? "1" : "0");
                qInfo("window-cycle: %s zoomed=%d iconic=%d show_cmd=%u ws_maximize=%d restore_to_max=%s "
                      "window=%ld,%ld %ldx%ld restore=%ld,%ld %ldx%ld",
                      stage, IsZoomed(hwnd) != FALSE ? 1 : 0, IsIconic(hwnd) != FALSE ? 1 : 0,
                      have_placement ? placement.showCmd : 0u,
                      (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_MAXIMIZE) != 0 ? 1 : 0, restore_to_max, rect.left,
                      rect.top, rect.right - rect.left, rect.bottom - rect.top, normal.left, normal.top,
                      normal.right - normal.left, normal.bottom - normal.top);
                if (normal_out != nullptr)
                    *normal_out = normal;
                return rect;
            };

            switch (state->step) {
            case 0: {
                // Normalisation, not the path under test: the previous run may
                // have persisted a maximized window, and the cycle has to start
                // from a known windowed state either way.
                ShowWindow(hwnd, SW_RESTORE);
                // Placed on a rect that is deliberately NOT the work area. A
                // persisted window that already fills it makes the round-trip
                // assertion below true whatever the restore does.
                MONITORINFO monitor_info{};
                monitor_info.cbSize = sizeof(monitor_info);
                const HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
                if (monitor != nullptr && GetMonitorInfoW(monitor, &monitor_info) != FALSE) {
                    const RECT& work = monitor_info.rcWork;
                    SetWindowPos(hwnd, nullptr, work.left + 120, work.top + 80, (work.right - work.left) / 2,
                                 (work.bottom - work.top) / 2, SWP_NOZORDER | SWP_NOACTIVATE);
                }
                break;
            }
            case 1:
                state->baseline = report("baseline", nullptr);
                if (IsZoomed(hwnd) != FALSE) {
                    qWarning("window-cycle: FAIL the window is still zoomed after SW_RESTORE");
                    cycle->stop();
                    app.exit(4);
                    return;
                }
                // Asserted in BOTH states, because "no resize edge while maximized"
                // is worthless on its own: a hit test that answered HTCLIENT
                // everywhere would satisfy it and leave the window unresizable.
                state->windowed_edges = resizeEdgeCount(state->baseline);
                qInfo("window-cycle: windowed resize edges=%d/6", state->windowed_edges);
                if (state->windowed_edges != 6) {
                    qWarning("window-cycle: FAIL a windowed window must answer all six resize probes");
                    cycle->stop();
                    app.exit(5);
                    return;
                }
                QMetaObject::invokeMethod(root_window, "toggleMaximized");
                break;
            case 2: {
                RECT normal{};
                const RECT maximized = report("maximized", &normal);
                // Checked against Windows, not against Window.visibility: a QML
                // state that no Win32 fact agrees with is exactly the defect this
                // harness exists to catch, and reading it back from QML would
                // report success on it.
                if (IsZoomed(hwnd) == FALSE) {
                    qWarning("window-cycle: FAIL the window is not zoomed after toggleMaximized() "
                             "(%ldx%ld, still SW_SHOWNORMAL)",
                             maximized.right - maximized.left, maximized.bottom - maximized.top);
                    cycle->stop();
                    app.exit(1);
                    return;
                }
                // The restore rect has to survive the maximize untouched. It is a
                // separate assertion from the round trip below because it fails
                // earlier and says why: a window that resizes into the maximized
                // state instead of entering it overwrites this rect on the way in.
                if (!sameRect(normal, state->baseline)) {
                    qWarning("window-cycle: FAIL the restore rect became %ld,%ld %ldx%ld while maximizing "
                             "(it was %ld,%ld %ldx%ld)",
                             normal.left, normal.top, normal.right - normal.left, normal.bottom - normal.top,
                             state->baseline.left, state->baseline.top, state->baseline.right - state->baseline.left,
                             state->baseline.bottom - state->baseline.top);
                    cycle->stop();
                    app.exit(2);
                    return;
                }
                const int maximized_edges = resizeEdgeCount(maximized);
                qInfo("window-cycle: maximized resize edges=%d/6", maximized_edges);
                if (maximized_edges != 0) {
                    qWarning("window-cycle: FAIL a maximized window answered %d resize probes", maximized_edges);
                    cycle->stop();
                    app.exit(5);
                    return;
                }
                // Minimize and un-minimize WHILE STILL MAXIMIZED. The taskbar
                // button sends exactly the SC_RESTORE used below, so the sequence
                // is the real one without any input: Windows must bring a window
                // that was maximized back MAXIMIZED, which it decides from
                // WPF_RESTORETOMAXIMIZED in the placement.
                // The shell's own function, not QWindow::showMinimized(): that is
                // the path the Minimize button takes.
                QMetaObject::invokeMethod(root_window, "minimizeWindow");
                break;
            }
            case 3: {
                report("minimized", nullptr);
                if (IsIconic(hwnd) == FALSE) {
                    qWarning("window-cycle: FAIL the window is not iconic after showMinimized()");
                    cycle->stop();
                    app.exit(6);
                    return;
                }
                SendMessageW(hwnd, WM_SYSCOMMAND, SC_RESTORE, 0);
                break;
            }
            case 4: {
                report("un-minimized", nullptr);
                if (IsZoomed(hwnd) == FALSE) {
                    qWarning("window-cycle: FAIL a window minimized while maximized came back windowed");
                    cycle->stop();
                    app.exit(6);
                    return;
                }
                QMetaObject::invokeMethod(root_window, "toggleMaximized");
                break;
            }
            case 5: {
                const RECT restored = report("restored", nullptr);
                cycle->stop();
                if (!sameRect(restored, state->baseline)) {
                    qWarning("window-cycle: FAIL restored to %ld,%ld %ldx%ld but the window started at %ld,%ld %ldx%ld",
                             restored.left, restored.top, restored.right - restored.left,
                             restored.bottom - restored.top, state->baseline.left, state->baseline.top,
                             state->baseline.right - state->baseline.left,
                             state->baseline.bottom - state->baseline.top);
                    app.exit(2);
                    return;
                }
                if (IsZoomed(hwnd) != FALSE) {
                    qWarning("window-cycle: FAIL the window is still zoomed after the second toggleMaximized()");
                    app.exit(1);
                    return;
                }
                qInfo("window-cycle: PASS maximize and restore round-tripped");
                app.exit(0);
                return;
            }
            default:
                break;
            }
            ++state->step;
        });
        cycle->start();
    }

    const auto performance_report = qScopeGuard([] {
        if (qEnvironmentVariableIntValue("EXOSNAP_PERFORMANCE_TRACE") == 1) {
            for (size_t i = 0; i < static_cast<size_t>(exosnap::engine::PerformanceStage::Count); ++i) {
                const auto m =
                    exosnap::engine::ReadPerformanceMeasurement(static_cast<exosnap::engine::PerformanceStage>(i));
                qInfo("performance-stage: name=%s calls=%llu total_ms=%.3f max_ms=%.3f",
                      exosnap::engine::kPerformanceStageNames[i], static_cast<unsigned long long>(m.calls),
                      m.total_ns / 1e6, m.max_ns / 1e6);
            }
        }
    });

    const QString benchmark_path = optionValue(arguments, QStringLiteral("--preview-benchmark"));
    if (!benchmark_path.isEmpty()) {
        bool duration_ok = false;
        const int requested_duration =
            optionValue(arguments, QStringLiteral("--benchmark-seconds")).toInt(&duration_ok);
        const int duration_seconds = duration_ok ? std::clamp(requested_duration, 2, 120) : 10;
        const QString benchmark_state = qEnvironmentVariable("EXOSNAP_PREVIEW_BENCHMARK_STATE", "record");
        if (benchmark_state != QStringLiteral("record") && benchmark_state != QStringLiteral("settings") &&
            benchmark_state != QStringLiteral("minimized"))
            return 2;
        const bool animate = !qEnvironmentVariableIsSet("EXOSNAP_PREVIEW_BENCHMARK_ANIMATION") ||
                             qEnvironmentVariableIntValue("EXOSNAP_PREVIEW_BENCHMARK_ANIMATION") != 0;
        if (qEnvironmentVariableIsSet("EXOSNAP_PREVIEW_BENCHMARK_RATE"))
            quick_application.recordPreviewAdapter()->setPreviewFrameRate(
                qEnvironmentVariableIntValue("EXOSNAP_PREVIEW_BENCHMARK_RATE"));
        if (benchmark_state == QStringLiteral("settings"))
            emit quick_application.shellAdapter()->navigateToPageRequested(exosnap::quick::ShellAdapter::SettingsPage);
        if (benchmark_state == QStringLiteral("minimized") && root_window)
            root_window->showMinimized();
        auto* wait_for_frame = new QTimer(&app);
        wait_for_frame->setInterval(50);
        int* attempts = new int(0);
        QObject::connect(
            wait_for_frame, &QTimer::timeout, &app,
            [&app, &quick_application, root_window, benchmark_path, duration_seconds, wait_for_frame, attempts,
             benchmark_state, animate]() {
                ++*attempts;
                if (*attempts < 40)
                    return;
                if (benchmark_state == QStringLiteral("record") &&
                    quick_application.recordPreviewAdapter()->previewFrameRate() > 0 &&
                    !quick_application.recordPreviewAdapter()->frameReady()) {
                    if (*attempts < 200)
                        return;
                    wait_for_frame->stop();
                    delete attempts;
                    app.exit(3);
                    return;
                }

                wait_for_frame->stop();
                delete attempts;
                quick_application.recordPreviewAdapter()->resetMetrics();
                if (root_window != nullptr)
                    root_window->setProperty("benchmarkInteractionActive", animate);
                const quint64 cpu_start = processCpuTime100ns();
                QTimer::singleShot(
                    duration_seconds * 1000, &app,
                    [&app, &quick_application, root_window, benchmark_path, duration_seconds, cpu_start,
                     benchmark_state, animate]() {
                        QVariantMap values = quick_application.recordPreviewAdapter()->benchmarkSnapshot();
                        QJsonObject report = QJsonObject::fromVariantMap(values);
                        report.insert(QStringLiteral("duration_seconds"), duration_seconds);
                        report.insert(QStringLiteral("gpu"), defaultAdapterName());
                        if (QScreen* screen = QGuiApplication::primaryScreen()) {
                            report.insert(QStringLiteral("display_width"), screen->size().width());
                            report.insert(QStringLiteral("display_height"), screen->size().height());
                            report.insert(QStringLiteral("display_refresh_hz"), screen->refreshRate());
                            report.insert(QStringLiteral("device_pixel_ratio"), screen->devicePixelRatio());
                        }
                        SYSTEM_INFO system_info{};
                        GetSystemInfo(&system_info);
                        const quint64 cpu_delta = processCpuTime100ns() - cpu_start;
                        const double cpu_percent = system_info.dwNumberOfProcessors > 0
                                                       ? static_cast<double>(cpu_delta) /
                                                             (static_cast<double>(duration_seconds) * 10'000'000.0 *
                                                              system_info.dwNumberOfProcessors) *
                                                             100.0
                                                       : 0.0;
                        report.insert(QStringLiteral("process_cpu_percent"), cpu_percent);
                        report.insert(QStringLiteral("gpu_usage_percent"),
                                      QStringLiteral("unavailable: no in-process GPU counter"));
                        report.insert(QStringLiteral("qml_overlay_animation"), animate);
                        report.insert(QStringLiteral("preview_state"), benchmark_state);
                        report.insert(QStringLiteral("preview_rate"),
                                      quick_application.recordPreviewAdapter()->previewFrameRate());
                        QJsonObject surfaces;
                        QJsonObject unknown_surface_counts;
                        bool surface_bytes_complete = true;
                        for (size_t i = 0; i < exosnap::engine::kGpuSurfaceOwnerNames.size(); ++i) {
                            const auto usage =
                                exosnap::engine::ReadGpuSurfaceUsage(static_cast<exosnap::engine::GpuSurfaceOwner>(i));
                            surfaces.insert(QLatin1String(exosnap::engine::kGpuSurfaceOwnerNames[i]),
                                            static_cast<double>(usage.bytes));
                            unknown_surface_counts.insert(QLatin1String(exosnap::engine::kGpuSurfaceOwnerNames[i]),
                                                          static_cast<double>(usage.unknown_byte_surfaces));
                            surface_bytes_complete = surface_bytes_complete && usage.unknown_byte_surfaces == 0;
                        }
                        report.insert(QStringLiteral("logical_surface_bytes"), surfaces);
                        report.insert(QStringLiteral("logical_surface_unknown_byte_counts"), unknown_surface_counts);
                        report.insert(QStringLiteral("logical_surface_bytes_complete"), surface_bytes_complete);
                        report.insert(QStringLiteral("scene_graph_api"), QStringLiteral("Direct3D 11"));
                        report.insert(QStringLiteral("qt_version"), QString::fromLatin1(qVersion()));
                        report.insert(QStringLiteral("child_hwnd_count"),
                                      root_window != nullptr
                                          ? childWindowCount(reinterpret_cast<HWND>(root_window->winId()))
                                          : -1);

                        QFile output(benchmark_path);
                        const bool saved = output.open(QIODevice::WriteOnly | QIODevice::Truncate) &&
                                           output.write(QJsonDocument(report).toJson()) >= 0;
                        output.close();
                        app.exit(saved ? 0 : 4);
                    });
            });
        wait_for_frame->start();
    }

#if defined(EXOSNAP_ENABLE_AUTO_RECORD_HARNESS)
    // Replaces the former --preview-recording-benchmark path, which built its own
    // recording configuration, its own timing and its own report shape and
    // therefore could not be compared with a Widgets run. Everything meaningful
    // now comes from the shared drive loop.
    if (auto_record_requested) {
        // `bootstrap` is a stack object: its destructor performs the same clean-exit
        // marking and crash-capture shutdown every other early return here relies on.
        exosnap::benchmark::RunOutcome record_outcome;
        const int record_exit = exosnap::quick::RunQuickAutoRecord(app, quick_application, root_window,
                                                                   auto_record_options, &record_outcome);
        if (!auto_edit_requested || record_exit != 0)
            return record_exit;
        // Chained Record -> Edit -> Export, in one process: a second process would
        // edit a file this one had already forgotten about.
        //
        // The clip is handed over explicitly rather than through the application's
        // own Record -> Editor handoff. The drive loop takes the coordinator's
        // single result-callback slot for itself, so the view model never learns a
        // recording completed and openEditorForCurrentRecording() has nothing to
        // open. What the outcome carries -- the real output path and the measured
        // media duration -- is the same information that handoff would have used.
        if (auto_edit_options.media_path.isEmpty()) {
            auto_edit_options.media_path = record_outcome.output_path;
            auto_edit_options.media_duration_seconds = record_outcome.media_duration_seconds;
        }
        return exosnap::quick::RunQuickAutoEdit(app, quick_application, root_window, auto_edit_options);
    }

    if (auto_edit_requested)
        return exosnap::quick::RunQuickAutoEdit(app, quick_application, root_window, auto_edit_options);
#endif

    const QString still_validation_path = optionValue(arguments, QStringLiteral("--still-frame-validation"));
    if (!still_validation_path.isEmpty()) {
        struct StillValidationState {
            enum class Phase {
                WaitingForReadyFrame,
                CapturingReady,
                WaitingForRecording,
                CapturingRecording,
                WaitingForPaused,
                CapturingPaused,
                WaitingForResult,
            };
            Phase phase = Phase::WaitingForReadyFrame;
            exosnap::engine::CaptureTarget target;
            QJsonArray frames;
            int attempts = 0;
        };
        auto state = std::make_shared<StillValidationState>();
        auto* coordinator = quick_application.recordingCoordinator();
        QString preparation_error;
        bool target_found = false;
        if (coordinator != nullptr && quick_application.prepareRecordingBenchmark(60, preparation_error)) {
            for (const auto& target : coordinator->EnumerateTargets()) {
                if (target.kind == exosnap::engine::CaptureTarget::Kind::Monitor) {
                    state->target = target;
                    target_found = true;
                    break;
                }
            }
        }

        const auto write_report = [still_validation_path](QJsonObject report) {
            QFile output(still_validation_path);
            const bool saved = output.open(QIODevice::WriteOnly | QIODevice::Truncate) &&
                               output.write(QJsonDocument(report).toJson()) >= 0;
            output.close();
            return saved;
        };
        if (!target_found) {
            QJsonObject report{{QStringLiteral("success"), false},
                               {QStringLiteral("error"), preparation_error.isEmpty()
                                                             ? QStringLiteral("No monitor target is available")
                                                             : preparation_error}};
            const bool saved = write_report(report);
            QTimer::singleShot(0, &app, [&app, saved]() { app.exit(saved ? 6 : 4); });
        } else {
            const auto fail = [&app, state, write_report](QString error) {
                QJsonObject report{{QStringLiteral("success"), false},
                                   {QStringLiteral("error"), std::move(error)},
                                   {QStringLiteral("frames"), state->frames}};
                const bool saved = write_report(report);
                app.exit(saved ? 7 : 4);
            };
            coordinator->SetFrameCapturedCallback(
                [&app, coordinator, state, fail](bool success, const QString& path, const QString& error) {
                    QMetaObject::invokeMethod(
                        &app,
                        [coordinator, state, fail, success, path, error]() {
                            if (!success) {
                                fail(error.isEmpty() ? QStringLiteral("Still-frame capture failed") : error);
                                return;
                            }
                            const QImage image(path);
                            if (image.isNull()) {
                                fail(QStringLiteral("Captured PNG could not be decoded: %1").arg(path));
                                return;
                            }
                            QString phase;
                            switch (state->phase) {
                            case StillValidationState::Phase::CapturingReady:
                                phase = QStringLiteral("ready");
                                state->phase = StillValidationState::Phase::WaitingForRecording;
                                {
                                    exosnap::capability::AudioUiState no_audio;
                                    no_audio.target_kind = exosnap::capability::CaptureTargetKind::Display;
                                    coordinator->StartRecording(state->target, no_audio);
                                }
                                break;
                            case StillValidationState::Phase::CapturingRecording:
                                phase = QStringLiteral("recording");
                                state->phase = StillValidationState::Phase::WaitingForPaused;
                                coordinator->PauseRecording();
                                break;
                            case StillValidationState::Phase::CapturingPaused:
                                phase = QStringLiteral("paused");
                                state->phase = StillValidationState::Phase::WaitingForResult;
                                coordinator->StopRecording();
                                break;
                            default:
                                fail(QStringLiteral("Unexpected still-frame callback phase"));
                                return;
                            }
                            state->attempts = 0;
                            state->frames.append(QJsonObject{{QStringLiteral("phase"), phase},
                                                             {QStringLiteral("path"), path},
                                                             {QStringLiteral("width"), image.width()},
                                                             {QStringLiteral("height"), image.height()}});
                        },
                        Qt::QueuedConnection);
                });
            coordinator->SetResultReadyCallback([&app, &quick_application, root_window, state,
                                                 write_report](const exosnap::UiRecordingResult& result) {
                QMetaObject::invokeMethod(
                    &app,
                    [&app, &quick_application, root_window, state, write_report, result]() {
                        const bool three_frames = state->frames.size() == 3;
                        QJsonObject report{
                            {QStringLiteral("success"), result.succeeded && three_frames},
                            {QStringLiteral("frames"), state->frames},
                            {QStringLiteral("recording_succeeded"), result.succeeded},
                            {QStringLiteral("recording_output"), QString::fromStdWString(result.output_path)},
                            {QStringLiteral("recording_dropped_frames"),
                             static_cast<qint64>(quick_application.recordPreviewAdapter()->recordingDroppedFrames())},
                            {QStringLiteral("child_hwnd_count"),
                             root_window != nullptr ? childWindowCount(reinterpret_cast<HWND>(root_window->winId()))
                                                    : -1}};
                        if (!result.succeeded)
                            report.insert(QStringLiteral("error"), QString::fromStdWString(result.error_detail));
                        const bool saved = write_report(report);
                        app.exit(saved && result.succeeded && three_frames ? 0 : 8);
                    },
                    Qt::QueuedConnection);
            });

            auto* still_timer = new QTimer(&app);
            still_timer->setInterval(50);
            QObject::connect(still_timer, &QTimer::timeout, &app,
                             [&app, &quick_application, coordinator, state, still_timer, fail]() {
                                 if (++state->attempts > 1200) {
                                     still_timer->stop();
                                     fail(QStringLiteral("Still-frame validation timed out"));
                                     return;
                                 }
                                 switch (state->phase) {
                                 case StillValidationState::Phase::WaitingForReadyFrame:
                                     if (!quick_application.recordPreviewAdapter()->frameReady())
                                         return;
                                     state->phase = StillValidationState::Phase::CapturingReady;
                                     state->attempts = 0;
                                     coordinator->CaptureFrame();
                                     break;
                                 case StillValidationState::Phase::WaitingForRecording:
                                     if (coordinator->State() != exosnap::UiRecordingState::Recording)
                                         return;
                                     state->phase = StillValidationState::Phase::CapturingRecording;
                                     state->attempts = 0;
                                     coordinator->CaptureFrame();
                                     break;
                                 case StillValidationState::Phase::WaitingForPaused:
                                     if (coordinator->State() != exosnap::UiRecordingState::Paused)
                                         return;
                                     state->phase = StillValidationState::Phase::CapturingPaused;
                                     state->attempts = 0;
                                     coordinator->CaptureFrame();
                                     break;
                                 case StillValidationState::Phase::WaitingForResult:
                                 case StillValidationState::Phase::CapturingReady:
                                 case StillValidationState::Phase::CapturingRecording:
                                 case StillValidationState::Phase::CapturingPaused:
                                     break;
                                 }
                             });
            still_timer->start();
        }
    }

    const QString target_validation_path = optionValue(arguments, QStringLiteral("--target-refresh-validation"));
    if (!target_validation_path.isEmpty()) {
        struct TargetValidationState {
            bool armed = false;
            bool probe_seen = false;
            int initial_displays = 0;
            int initial_windows = 0;
            int maximum_windows = 0;
            QJsonArray events;
        };
        auto state = std::make_shared<TargetValidationState>();
        auto* adapter = quick_application.recordViewModelAdapter();
        const auto write_target_report = [target_validation_path, state](bool success, QString error = {}) {
            QJsonObject report{{QStringLiteral("success"), success},
                               {QStringLiteral("initial_display_count"), state->initial_displays},
                               {QStringLiteral("initial_window_count"), state->initial_windows},
                               {QStringLiteral("maximum_window_count"), state->maximum_windows},
                               {QStringLiteral("probe_seen"), state->probe_seen},
                               {QStringLiteral("events"), state->events}};
            if (!error.isEmpty())
                report.insert(QStringLiteral("error"), std::move(error));
            QFile output(target_validation_path);
            const bool saved = output.open(QIODevice::WriteOnly | QIODevice::Truncate) &&
                               output.write(QJsonDocument(report).toJson()) >= 0;
            output.close();
            return saved;
        };
        QObject::connect(adapter, &exosnap::quick::RecordViewModelAdapter::targetOptionsChanged, &app,
                         [&app, adapter, state, write_target_report]() {
                             if (!state->armed)
                                 return;
                             const int displays = adapter->displayTargetOptions().size();
                             const int windows = adapter->windowTargetOptions().size();
                             const bool probe_present =
                                 std::ranges::any_of(adapter->windowTargetOptions(), [](const QVariant& option) {
                                     return option.toMap()
                                         .value(QStringLiteral("label"))
                                         .toString()
                                         .contains(QStringLiteral("ExoSnap Target Refresh Probe"), Qt::CaseInsensitive);
                                 });
                             state->maximum_windows = std::max(state->maximum_windows, windows);
                             state->events.append(QJsonObject{{QStringLiteral("display_count"), displays},
                                                              {QStringLiteral("window_count"), windows},
                                                              {QStringLiteral("probe_present"), probe_present}});
                             if (probe_present)
                                 state->probe_seen = true;
                             if (state->probe_seen && !probe_present) {
                                 const bool saved = write_target_report(true);
                                 app.exit(saved ? 0 : 4);
                             }
                         });
        QTimer::singleShot(1000, &app, [adapter, state]() {
            state->initial_displays = adapter->displayTargetOptions().size();
            state->initial_windows = adapter->windowTargetOptions().size();
            state->maximum_windows = state->initial_windows;
            state->armed = true;
        });
        QTimer::singleShot(30000, &app, [&app, state, write_target_report]() {
            const bool saved = write_target_report(false, QStringLiteral("Target refresh validation timed out"));
            app.exit(saved ? 9 : 4);
        });
    }

    const QString screenshot_path = visualOutputPath(arguments);
    if (!screenshot_path.isEmpty()) {
        constexpr int kVisualReadyTimeoutMs = 8000;
        const bool full_page = arguments.contains(QStringLiteral("--visual-full-page"));
        const bool expand_all = arguments.contains(QStringLiteral("--visual-expand-all"));
        const bool collapse_all = arguments.contains(QStringLiteral("--visual-collapse-all"));
        const bool open_countdown_menu = arguments.contains(QStringLiteral("--record-visual-menu"));
        const auto required_overlays = expectedVisualOverlayNames(overlay_visual_state);
        const auto grab = [&app, root_window, screenshot_path, full_page, required_overlays]() {
            if (full_page && root_window != nullptr) {
                saveFullPage(root_window, screenshot_path, [&app, screenshot_path, required_overlays](bool saved) {
                    const bool overlays_saved = saveOverlayWindowGrabs(screenshot_path, required_overlays);
                    app.exit(saved && overlays_saved ? 0 : 2);
                });
                return;
            }
            const bool saved = root_window != nullptr && root_window->grabWindow().save(screenshot_path);
            const bool overlays_saved = saveOverlayWindowGrabs(screenshot_path, required_overlays);
            app.exit(saved && overlays_saved ? 0 : 2);
        };
        const auto prepare = [&app, &quick_application, root_window, profile_section, record_panel, expand_all,
                              open_visual_popup, open_visual_dialog, open_countdown_menu, apply_visual_scroll,
                              settings_visual_bottom, apply_settings_bottom, grab, required_overlays,
                              overlay_visual_state]() {
            auto countdown_opened = std::make_shared<bool>(false);
            waitForVisualCondition(
                app, QStringLiteral("requested visual state"), kVisualReadyTimeoutMs,
                [&quick_application, root_window, profile_section, record_panel, expand_all, open_visual_popup,
                 open_visual_dialog, open_countdown_menu, countdown_opened, required_overlays,
                 overlay_visual_state](QString& error) {
                    if (!prepareVisualRegionSelection(overlay_visual_state) ||
                        !visualReleaseNotesReady(root_window, overlay_visual_state) ||
                        !visualNotificationPayloadReady(quick_application, overlay_visual_state))
                        return false;
                    if (!visualOverlayWindowsReady(required_overlays))
                        return false;
                    if (!quick_application.applyEditVisualLayout()) {
                        error = quick_application.editVisualScenarioError();
                        return false;
                    }
                    if (!record_panel.isEmpty()) {
                        QObject* page = root_window != nullptr
                                            ? root_window->findChild<QObject*>(QStringLiteral("quickRecordPage"))
                                            : nullptr;
                        if (page == nullptr)
                            return false;
                        bool prepared = false;
                        if (!QMetaObject::invokeMethod(page, "prepareRecordingPanelVisual",
                                                       Q_RETURN_ARG(bool, prepared), Q_ARG(QString, record_panel))) {
                            error = QStringLiteral("recording workspace preparation is unavailable");
                            return false;
                        }
                        if (!prepared)
                            return false;
                    }
                    if (!profile_section.isEmpty()) {
                        QObject* page = root_window != nullptr
                                            ? root_window->findChild<QObject*>(QStringLiteral("quickSettingsPage"))
                                            : nullptr;
                        if (page == nullptr)
                            return false;
                        bool prepared = false;
                        if (!QMetaObject::invokeMethod(page, "prepareProfileVisual", Q_RETURN_ARG(bool, prepared),
                                                       Q_ARG(bool, expand_all), Q_ARG(QString, profile_section))) {
                            error = QStringLiteral("recording profile preparation is unavailable");
                            return false;
                        }
                        if (!prepared)
                            return false;
                        int revealed = 0;
                        if (!QMetaObject::invokeMethod(page, "revealAutomationTarget", Q_RETURN_ARG(int, revealed),
                                                       Q_ARG(QString, profile_section)) ||
                            revealed < 0) {
                            error = QStringLiteral("recording profile section is unavailable: %1").arg(profile_section);
                            return false;
                        }
                        if (revealed != 1)
                            return false;
                    }
                    if (!open_visual_popup(error) || !open_visual_dialog(error))
                        return false;
                    if (open_countdown_menu && !*countdown_opened) {
                        auto* split = root_window != nullptr
                                          ? root_window->findChild<QObject*>(QStringLiteral("quickRecordSplitButton"))
                                          : nullptr;
                        if (split == nullptr)
                            return false;
                        if (!QMetaObject::invokeMethod(split, "openCountdownMenu")) {
                            error = QStringLiteral("recording countdown menu is unavailable");
                            return false;
                        }
                        *countdown_opened = true;
                    }
                    return !open_countdown_menu || hasVisiblePopup(root_window, "QQuickMenu");
                },
                [&app, apply_visual_scroll, settings_visual_bottom, apply_settings_bottom, grab]() {
                    apply_visual_scroll();
                    if (settings_visual_bottom)
                        apply_settings_bottom();
                    QTimer::singleShot(kHarnessTransitionMs, &app, grab);
                });
        };
        const auto act_on_page = [&app, root_window, expand_all, collapse_all, prepare, profile_section]() {
            if (!profile_section.isEmpty()) {
                QTimer::singleShot(kHarnessPageSettleMs, &app, prepare);
                return;
            }
            QTimer::singleShot(kHarnessPageSettleMs, &app, [&app, root_window, expand_all, collapse_all, prepare]() {
                if ((!expand_all && !collapse_all) || root_window == nullptr) {
                    prepare();
                    return;
                }
                setVisibleDisclosureState(root_window->contentItem(), expand_all);
                // Nested bodies may be Loader-built and need a second layout pass.
                QTimer::singleShot(kHarnessTransitionMs, &app, [&app, root_window, expand_all, prepare]() {
                    setVisibleDisclosureState(root_window->contentItem(), expand_all);
                    QTimer::singleShot(kHarnessTransitionMs, &app, prepare);
                });
            });
        };
        QTimer::singleShot(visualCaptureDelayMs(arguments), &app, [&app, root_window, act_on_page]() {
            waitForActiveDestinationReady(app, root_window, 20000, act_on_page);
        });
    }
    const int exit_code = app.exec();
    return exit_code;
}

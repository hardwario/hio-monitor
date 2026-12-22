#include "viewmodels/device_tab_view_model.h"

#include "gui_log.h"
#include "hwio/core/error.h"
#include "hwio/core/json.h"
#include "hwio/core/result.h"
#include "hwio/device/console_line.h"
#include "hwio/device/console_log.h"
#include "hwio/device/device_info.h"
#include "hwio/device/device_info_watcher.h"
#include "hwio/device/device_session.h"
#include "hwio/device/profile.h"
#include "hwio/device/session_events.h"
#include "hwio/device/shell_query.h"
#include "hwio/device/sim_session.h"
#include "hwio/hw/jlink/library_locator.h"
#include "hwio/hw/nrfutil/nrfutil.h"
#include "hwio/hw/sim/sim_address.h"
#include "settings_store.h"
#include "viewmodels/connection_view_model.h"
#include "viewmodels/page_registry.h"
#include "viewmodels/probe_picker_view_model.h"

#include <QLoggingCategory>
#include <QMetaObject>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringLiteral>
#include <QVariantMap>
#include <QtContainerFwd>
#include <QtCore/qnamespace.h>

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>

namespace hwio::gui {

namespace {

// Plan 0029 (ADR-0213): reads the developer/simulator setting; the SettingsStore outlives the tabs.
std::function<bool()> simulatorSetting(const SettingsStore* settings) {
    return [settings] {
        return settings != nullptr &&
               settings->value(QStringLiteral("developer/simulator")).toBool();
    };
}

} // namespace

DeviceTabViewModel::DeviceTabViewModel(TabContext context, QObject* parent)
    : QObject(parent), m_context(std::move(context)),
      m_consoleLog(std::make_shared<device::ConsoleLog>()) {
    // 0021 (ADR-0175): silent shell queries of this tab; none while a page is busy. Qt parent
    // ownership: this tab (created first, so the pages can use it).
    m_queries = new device::ShellQueryQueue( // NOLINT(cppcoreguidelines-owning-memory)
        [this] { return isBusy(); }, this);
    const auto profiles = device::ProfileRegistry::all();
    if (!profiles.empty()) {
        m_profile = profiles.front();
        if (!m_profile->targets.empty()) {
            m_targetId = toQString(m_profile->targets.front().id);
        }
    }

    // Qt parent ownership: the picker and the connection view model are children of this tab.
    m_picker = new ProbePickerViewModel( // NOLINT(cppcoreguidelines-owning-memory)
        m_context.scanner,
        [this](std::uint32_t serial) {
            return m_context.tabUsingProbe ? m_context.tabUsingProbe(serial, this) : -1;
        },
        simulatorSetting(m_context.settings), this);
    connect(m_picker, &ProbePickerViewModel::tabActivationRequested, this,
            &DeviceTabViewModel::tabActivationRequested);
    connect(m_picker, &ProbePickerViewModel::connectRequested, this,
            [this](std::uint32_t serial, const QString& product, const QString& profileId,
                   const QString& targetId) {
                if (configure(profileId, targetId, serial, product)) {
                    connectDevice();
                }
            });
    connect(m_picker, &ProbePickerViewModel::simulatorConnectRequested, this,
            [this](const QString& profileId, const QString& address) {
                if (configureSim(profileId, address)) {
                    connectDevice();
                }
            });
    m_connection = new ConnectionViewModel( // NOLINT(cppcoreguidelines-owning-memory)
        this, m_context.settings);
    // A dismissed error clears the tab's red dot too (S10).
    connect(m_connection, &ConnectionViewModel::errorChanged, this,
            &DeviceTabViewModel::updateState);

    if (m_context.pages != nullptr) {
        for (const PageDescriptor& page : m_context.pages->pages()) {
            if (page.global) {
                continue;
            }
            QObject* viewModel = page.createViewModel ? page.createViewModel(this) : nullptr;
            if (viewModel != nullptr && viewModel->parent() == nullptr) {
                viewModel->setParent(this); // Qt parent ownership (contract: parent = tab)
            }
            m_pageViewModels.append(viewModel);
            m_pageIds.append(page.id);
            m_pageNeedsJLink.append(page.needsJLink);
            if (m_currentPage.isEmpty()) {
                m_currentPage = page.id;
            }
        }
    }
}

DeviceTabViewModel::~DeviceTabViewModel() { shutdown(); }

DeviceTabViewModel::State DeviceTabViewModel::state() const { return m_state; }

bool DeviceTabViewModel::hasError() const { return m_hasError; }

QString DeviceTabViewModel::title() const {
    if (m_choosing || (!m_serial && !m_simAddress)) {
        return tr("New device");
    }
    const QString name = m_profile != nullptr ? toQString(m_profile->displayName) : QString();
    if (m_simAddress) {
        return tr("%1 · simulator %2").arg(name, *m_simAddress);
    }
    return QStringLiteral("%1 %2 · %3").arg(name, m_targetId).arg(*m_serial);
}

bool DeviceTabViewModel::pageAvailable(const QString& pageId) const {
    const auto index = m_pageIds.indexOf(pageId);
    return index >= 0 && !(m_simAddress && m_pageNeedsJLink.at(index));
}

void DeviceTabViewModel::setCurrentPage(const QString& pageId) {
    if (pageId == m_currentPage || !pageAvailable(pageId)) {
        return;
    }
    m_currentPage = pageId;
    currentPageChanged(); // signal
}

QString DeviceTabViewModel::busyPage() const { return m_busy ? m_busy->pageId : QString(); }

QString DeviceTabViewModel::busyText() const { return m_busy ? m_busy->text : QString(); }

QString DeviceTabViewModel::busyConfirmText() const {
    return m_busy ? m_busy->confirmText : QString();
}

QObject* DeviceTabViewModel::pageViewModel(const QString& pageId) const {
    const auto index = m_pageIds.indexOf(pageId);
    return index >= 0 ? m_pageViewModels.at(index) : nullptr;
}

device::DeviceSession* DeviceTabViewModel::session() const { return m_jlink; }

device::ConsoleSession* DeviceTabViewModel::consoleSession() const { return m_session.get(); }

const device::DeviceProfile& DeviceTabViewModel::profile() const { return *m_profile; }

QString DeviceTabViewModel::profileId() const {
    return m_profile != nullptr ? toQString(m_profile->id) : QString();
}

QString DeviceTabViewModel::consoleTargetId() const { return m_targetId; }

const std::shared_ptr<device::ConsoleLog>& DeviceTabViewModel::consoleLog() const {
    return m_consoleLog;
}

bool DeviceTabViewModel::configure(const QString& profileId, const QString& targetId,
                                   std::uint32_t serial, const QString& product) {
    const device::DeviceProfile* profile = device::ProfileRegistry::find(toStdString(profileId));
    if (profile == nullptr || device::findTarget(*profile, toStdString(targetId)) == nullptr ||
        serial == 0) {
        qCWarning(lcGui) << "Tab: unknown configuration" << profileId << targetId << serial;
        return false;
    }
    if (m_session && (m_serial != serial || m_simAddress)) {
        releaseSession();
    }
    m_profile = profile;
    m_targetId = targetId;
    m_serial = serial;
    m_simAddress.reset();
    m_connection->setSimulator(QString());
    m_product = product;
    m_choosing = false;
    m_connection->setProduct(product);
    m_connection->setOpenError(std::nullopt);
    m_connection->loadOptions(m_serial, *device::findTarget(*profile, toStdString(targetId)));
    m_picker->setActive(false);
    titleChanged();         // signal
    configurationChanged(); // signal
    updateState();
    return true;
}

bool DeviceTabViewModel::configureSim(const QString& profileId, const QString& address) {
    const device::DeviceProfile* profile = device::ProfileRegistry::find(toStdString(profileId));
    const QString trimmed = address.trimmed();
    if (profile == nullptr || !profile->sim || trimmed.isEmpty() ||
        device::findTarget(*profile, profile->sim->consoleTargetId) == nullptr) {
        qCWarning(lcGui) << "Tab: unknown simulator configuration" << profileId << address;
        return false;
    }
    if (m_session && m_simAddress != trimmed) {
        releaseSession();
    }
    m_profile = profile;
    m_targetId = toQString(profile->sim->consoleTargetId);
    m_serial.reset();
    m_simAddress = trimmed;
    m_product.clear();
    m_choosing = false;
    m_connection->setSimulator(trimmed);
    m_connection->loadOptions(std::nullopt,
                              *device::findTarget(*profile, profile->sim->consoleTargetId));
    m_connection->setOpenError(std::nullopt);
    m_picker->setActive(false);
    if (!pageAvailable(m_currentPage) && !m_pageIds.isEmpty()) {
        // ADR-0214: a J-Link page is hidden in a simulator tab; the first available one shows.
        for (const QString& id : m_pageIds) {
            if (pageAvailable(id)) {
                m_currentPage = id;
                currentPageChanged(); // signal
                break;
            }
        }
    }
    titleChanged();         // signal
    configurationChanged(); // signal
    updateState();
    return true;
}

void DeviceTabViewModel::setConsoleTarget(const QString& targetId) {
    if (m_simAddress) {
        return; // the simulator has one console target (SimProfile::consoleTargetId)
    }
    if (targetId == m_targetId || isBusy() || (m_session && !sessionFailed()) ||
        m_profile == nullptr) {
        return;
    }
    const device::TargetProfile* target = device::findTarget(*m_profile, toStdString(targetId));
    if (target == nullptr) {
        return;
    }
    releaseSession(); // a stopped session of the old target (S1)
    m_targetId = targetId;
    m_connection->loadOptions(m_serial, *target);
    m_connection->setOpenError(std::nullopt);
    titleChanged();         // signal
    configurationChanged(); // signal
    updateState();
}

bool DeviceTabViewModel::sessionFailed() const {
    // Stopped with an error = a fatal error (dead). Stopped without one is a deliberate suspend()
    // and still a working session (review S18).
    return m_session && m_session->connection().state == device::ConnectionState::Stopped &&
           m_session->connection().error.has_value();
}

Status DeviceTabViewModel::ensureSession(bool connectTarget) {
    if (m_busy) {
        return std::unexpected(makeError(ErrorCode::InternalBusy, "the tab is busy"));
    }
    if (m_simAddress && !connectTarget) {
        // A probe-only session (a wizard's Diagnose) needs a J-Link (ADR-0214).
        return std::unexpected(
            makeError(ErrorCode::UsageInvalidArgument, "the simulator has no probe"));
    }
    if (m_session && !sessionFailed()) {
        // M4 (ADR-0069): a probe-only session is promoted when a page needs the target.
        if (connectTarget && m_jlink != nullptr &&
            m_session->connection().state == device::ConnectionState::ProbeOpen) {
            return promoteSession();
        }
        return {};
    }
    // A stopped session (fatal error) is replaced by a new one (S1).
    releaseSession();
    return openSession(connectTarget);
}

Status DeviceTabViewModel::promoteSession() {
    const device::TargetProfile* target =
        m_profile != nullptr ? device::findTarget(*m_profile, toStdString(m_targetId)) : nullptr;
    const bool attachRtt = target != nullptr && !target->rttTerminal.empty();
    if (m_jlink == nullptr) {
        return std::unexpected(makeError(ErrorCode::InternalUnexpected, "not a J-Link session"));
    }
    return m_jlink->startConnection(attachRtt);
}

void DeviceTabViewModel::openWizard(const QString& wizardId) {
    if (m_context.openWizard) {
        m_context.openWizard(wizardId, this);
    }
}

Status DeviceTabViewModel::openSession(bool connectTarget) {
    if (m_simAddress) {
        return openSimSession(); // a simulator session always connects (no probe-only mode)
    }
    if (m_choosing || !m_serial || m_profile == nullptr) {
        return std::unexpected(makeError(ErrorCode::UsageInvalidArgument, "no probe chosen"));
    }
    const std::string targetId = toStdString(m_targetId);
    const device::TargetProfile* target = device::findTarget(*m_profile, targetId);
    if (target == nullptr) {
        return std::unexpected(
            makeError(ErrorCode::UsageInvalidArgument, "unknown target '" + targetId + "'"));
    }
    if (m_context.registry == nullptr) {
        return std::unexpected(makeError(ErrorCode::InternalUnexpected, "no session registry"));
    }
    const jlink::LocatorOptions locatorOptions =
        m_context.locatorOptions ? m_context.locatorOptions() : jlink::LocatorOptions{};
    auto location = jlink::locateLibrary(locatorOptions);
    if (!location) {
        return std::unexpected(std::move(location).error());
    }

    const ConnectionOptions& options = m_connection->options();
    device::SessionOptions sessionOptions;
    sessionOptions.profile = m_profile;
    sessionOptions.targetId = target->id;
    sessionOptions.probeSn = m_serial;
    sessionOptions.speedKhz = options.sessionSpeedKhz(); // nullopt = automatic (ADR-0111)
    sessionOptions.latencyMs = options.latencyMs;
    sessionOptions.autoReconnect = options.autoReconnect;
    sessionOptions.resetOnOpen = options.resetOnOpen;
    // A target without an RTT console (CHESTER lte) connects without RTT.
    sessionOptions.attachRtt = !target->rttTerminal.empty();
    sessionOptions.connectTarget = connectTarget; // false: a wizard's probe-only session
    // nullopt = the default console file; an empty path = none.
    if (!options.logToFile) {
        sessionOptions.consoleFile = std::filesystem::path();
    }
    sessionOptions.consoleLog = m_consoleLog;
    // ADR-0114: nRF Util is located with the settings at the time a modem update is requested, so
    // a path changed in Settings (or by the setup wizard) reaches an open session. Called on this
    // (GUI) thread; the SettingsStore outlives the tabs and their sessions.
    sessionOptions.nrfUtilProvider = [settings = m_context.settings] {
        return nrfutil::defaultLocatorOptions(std::nullopt,
                                              settings != nullptr ? settings->settings() : nullptr);
    };

    auto opened =
        device::DeviceSession::open(*m_context.registry, *location, std::move(sessionOptions));
    if (!opened) {
        return std::unexpected(std::move(opened).error());
    }
    device::DeviceSession* jlink = opened->get();
    adoptSession(std::move(*opened), jlink);
    m_connection->touchRememberedProbe();
    return {};
}

// Plan 0029 (ADR-0214): a SimSession on the tab's address (no J-Link library needed).
Status DeviceTabViewModel::openSimSession() {
    if (m_choosing || !m_simAddress || m_profile == nullptr || !m_profile->sim) {
        return std::unexpected(makeError(ErrorCode::UsageInvalidArgument, "no simulator chosen"));
    }
    if (m_context.registry == nullptr) {
        return std::unexpected(makeError(ErrorCode::InternalUnexpected, "no session registry"));
    }
    auto address = sim::parseSimAddress(toStdString(*m_simAddress));
    if (!address) {
        return std::unexpected(std::move(address).error());
    }
    const ConnectionOptions& options = m_connection->options();
    device::SimSessionOptions sessionOptions;
    sessionOptions.profile = m_profile;
    sessionOptions.address = *address;
    sessionOptions.autoReconnect = options.autoReconnect;
    if (!options.logToFile) {
        sessionOptions.consoleFile = std::filesystem::path();
    }
    sessionOptions.consoleLog = m_consoleLog;
    auto opened = device::SimSession::open(*m_context.registry, std::move(sessionOptions));
    if (!opened) {
        return std::unexpected(std::move(opened).error());
    }
    adoptSession(std::move(*opened), nullptr);
    return {};
}

void DeviceTabViewModel::adoptSession(std::unique_ptr<device::ConsoleSession> session,
                                      device::DeviceSession* jlink) {
    m_session = std::move(session);
    m_jlink = jlink;
    m_queries->setSession(m_session.get());
    // Plan 0028 (D7): `info show` on every Connected (0021 ADR-0166), the console file name.
    m_infoWatcher = std::make_unique<device::DeviceInfoWatcher>(*m_session, *m_queries);
    connect(m_infoWatcher.get(), &device::DeviceInfoWatcher::infoChanged, this,
            &DeviceTabViewModel::deviceInfoChanged);
    connect(m_infoWatcher.get(), &device::DeviceInfoWatcher::answered, this,
            &DeviceTabViewModel::deviceInfoQueried);
    // Review round 1 (R6): the identity the session adopted (`info show` or the boot banner).
    connect(m_session.get(), &device::ConsoleSession::firmwareIdentityAdopted, this, [this] {
        if (m_session) {
            m_lastIdentity = m_session->adoptedIdentity();
        }
    });
    connect(m_session.get(), &device::ConsoleSession::connectionChanged, this,
            &DeviceTabViewModel::onConnectionChanged);
    connect(m_session.get(), &device::ConsoleSession::warning, this,
            [this](const Error& warning) { m_connection->setWarning(warning); });
    m_connection->setOpenError(std::nullopt);
    m_connection->setConnection(m_session->connection());
    sessionChanged(); // signal
    updateState();
}

void DeviceTabViewModel::releaseSession() {
    if (!m_session) {
        return;
    }
    m_session->disconnect(this);
    m_queries->setSession(nullptr);
    resetInfoWatcher();
    // Joins the worker, releases the probe lock and the registry slot. The worker unloads its
    // library copy under the process-wide load lock (ADR-0093): this can wait for a library load
    // of the probe scanner in progress (review S19, see probe_scanner.h).
    m_session->close();
    m_jlink = nullptr;
    m_retiredSessions.push_back(std::move(m_session));
    QMetaObject::invokeMethod(this, [this] { m_retiredSessions.clear(); }, Qt::QueuedConnection);
    m_connection->setConnection(std::nullopt);
    sessionChanged(); // signal
    updateState();
}

void DeviceTabViewModel::connectDevice() {
    if (m_choosing || isBusy()) {
        return;
    }
    if (m_session) {
        const device::ConnectionState current = m_session->connection().state;
        if (current == device::ConnectionState::Connected ||
            current == device::ConnectionState::Connecting) {
            return;
        }
        if (current == device::ConnectionState::ProbeOpen && m_jlink != nullptr) {
            // M4 (ADR-0069): promote the probe-only session; the probe lock stays held.
            Status promoted = promoteSession();
            if (promoted) {
                return;
            }
            if (promoted.error().code == ErrorCode::InternalBusy) {
                // An operation (a wizard's Diagnose) runs on the session (review V4): keep it and
                // show why; Connect works again when the operation has finished.
                qCInfo(lcGui) << "Connect refused:" << toQString(promoted.error().detail);
                m_connection->setOpenError(std::move(promoted).error());
                updateState();
                return;
            }
        }
        // A stopped or failed session is replaced by a fresh one (new options apply).
        releaseSession();
    }
    if (Status status = openSession(); !status) {
        qCInfo(lcGui) << "Connect failed:" << toQString(idOf(status.error().code))
                      << toQString(status.error().detail);
        addMarker(tr("— disconnected: %1 —").arg(ConnectionViewModel::shortCause(status.error())));
        m_connection->setOpenError(std::move(status).error());
        updateState();
    }
}

void DeviceTabViewModel::disconnectDevice() {
    if (isBusy()) {
        return;
    }
    const bool hadSession = static_cast<bool>(m_session);
    releaseSession();
    m_connection->setOpenError(std::nullopt);
    if (hadSession) {
        addMarker(tr("— disconnected —"));
    }
    updateState();
}

void DeviceTabViewModel::reconnect() {
    if (isBusy() || m_choosing) {
        return;
    }
    if (m_session && m_session->connection().state == device::ConnectionState::Disconnected) {
        if (const Status status = m_session->reconnect(); status) {
            return;
        }
    }
    if (m_session && m_session->connection().state == device::ConnectionState::Connected) {
        if (const Status status = m_session->reconnect(); status) {
            return;
        }
    }
    connectDevice();
}

void DeviceTabViewModel::chooseAnotherProbe() {
    if (isBusy()) {
        return;
    }
    releaseSession();
    m_lastIdentity.reset(); // plan 0028 (D14): another device
    if (m_simAddress) {
        m_simAddress.reset();
        m_connection->setSimulator(QString());
    }
    m_connection->setOpenError(std::nullopt);
    m_choosing = true;
    titleChanged();         // signal
    configurationChanged(); // signal
    updateState();
    m_picker->updateFromScanner();
}

void DeviceTabViewModel::onConnectionChanged(const device::ConnectionEvent& event) {
    m_connection->setConnection(event);
    switch (event.state) {
    case device::ConnectionState::Connected:
        addMarker(tr("— connected —"));
        consoleAttached(); // signal (`info show`: m_infoWatcher, plan 0028)
        break;
    case device::ConnectionState::Disconnected:
    case device::ConnectionState::Stopped:
        addMarker(
            event.error
                ? tr("— disconnected: %1 —").arg(ConnectionViewModel::shortCause(*event.error))
                : tr("— disconnected —"));
        break;
    case device::ConnectionState::Connecting:
    case device::ConnectionState::ProbeOpen: // a wizard's probe-only session (ADR-0069)
        break;
    }
    updateState();
    if (event.state == device::ConnectionState::Stopped && event.error) {
        // A fatally stopped session is released on the next event-loop turn (never inside its own
        // signal): the probe lock, the library copy and the registry slot are freed, so another
        // program (hwio) can use the probe. Its error stays in the ConnectionViewModel (S18).
        const QPointer<device::ConsoleSession> failed(m_session.get());
        QMetaObject::invokeMethod(
            this,
            [this, failed] {
                if (failed && m_session.get() == failed.data() && sessionFailed()) {
                    releaseSession();
                }
            },
            Qt::QueuedConnection);
    }
}

// ---- 0021: the firmware in the device (ADR-0166)
// --------------------------------------------------

const device::DeviceInfo& DeviceTabViewModel::deviceInfoFields() const noexcept {
    static const device::DeviceInfo none;
    return m_infoWatcher ? m_infoWatcher->info() : none;
}

QVariantMap DeviceTabViewModel::deviceInfo() const {
    const device::DeviceInfo& info = deviceInfoFields();
    const bool valid = info.hasFirmware();
    return {
        {QStringLiteral("valid"), valid},
        {QStringLiteral("fwName"), toQString(info.fwName())},
        {QStringLiteral("fwVersion"), toQString(info.fwVersion())},
        {QStringLiteral("text"),
         valid ? QStringLiteral("%1 %2").arg(toQString(info.fwName()), toQString(info.fwVersion()))
               : QString()}};
}

void DeviceTabViewModel::refreshDeviceInfo() {
    if (m_infoWatcher) {
        m_infoWatcher->refresh();
    }
}

// The session goes away: its watcher too (the device info of the tab is cleared).
void DeviceTabViewModel::resetInfoWatcher() {
    if (!m_infoWatcher) {
        return;
    }
    const bool hadInfo = !m_infoWatcher->info().fields.empty();
    m_infoWatcher.reset();
    if (hadInfo) {
        deviceInfoChanged(); // signal
    }
}

void DeviceTabViewModel::addMarker(const QString& text) {
    m_consoleLog->appendMarker(device::Channel::Shell, toStdString(text));
    m_consoleLog->appendMarker(device::Channel::Log, toStdString(text));
}

void DeviceTabViewModel::setBusy(const QString& pageId, QString busyText, QString confirmText,
                                 std::function<void()> cancel) {
    if (m_busy && m_busy->pageId != pageId) {
        qCWarning(lcGui) << "Tab: page" << pageId << "cannot be busy while" << m_busy->pageId
                         << "is busy; ignored";
        return;
    }
    const bool wasBusy = m_busy.has_value();
    m_busy = BusyState{.pageId = pageId,
                       .text = std::move(busyText),
                       .confirmText = std::move(confirmText),
                       .cancel = std::move(cancel),
                       .cancelled = false};
    if (!wasBusy) {
        addMarker(tr("— paused: %1 —").arg(m_busy->text));
    }
    busyChanged(); // signal
    m_connection->refresh();
    updateState();
}

void DeviceTabViewModel::clearBusy(const QString& pageId) {
    if (!m_busy || m_busy->pageId != pageId) {
        return;
    }
    m_busy.reset();
    if (!m_closePending) {
        addMarker(tr("— resumed —"));
    }
    busyChanged(); // signal
    m_connection->refresh();
    updateState();
    if (m_closePending) {
        // Queued: the page may call clearBusy() inside one of the session's signals.
        QMetaObject::invokeMethod(this, [this] { closeReady(); }, Qt::QueuedConnection);
    }
}

void DeviceTabViewModel::cancelBusy(bool close) {
    if (!m_busy) {
        return;
    }
    if (close) {
        m_closePending = true;
    }
    if (!m_busy->cancelled) {
        m_busy->cancelled = true;
        if (m_busy->cancel) {
            // A copy: the callback may call clearBusy(), which resets m_busy.
            const std::function<void()> cancel = m_busy->cancel;
            cancel();
        }
    }
}

// NOLINTNEXTLINE(readability-make-member-function-const): page contract (plan 0004)
void DeviceTabViewModel::showToast(QString text) {
    if (m_context.showToast) {
        m_context.showToast(std::move(text));
    }
}

// NOLINTNEXTLINE(readability-make-member-function-const): page contract (plan 0004)
void DeviceTabViewModel::copyToClipboard(const QString& text, const QString& toast) {
    if (m_context.copyToClipboard) {
        m_context.copyToClipboard(text, toast);
    }
}

void DeviceTabViewModel::shutdown() {
    if (m_picker != nullptr) {
        m_picker->setActive(false);
    }
    if (m_session) {
        // Pages drop their pointers on sessionChanged (contract), before the session is deleted.
        std::unique_ptr<device::ConsoleSession> session = std::move(m_session);
        m_jlink = nullptr;
        session->disconnect(this);
        m_queries->setSession(nullptr);
        resetInfoWatcher();
        session->close();
        sessionChanged(); // signal
    }
    m_retiredSessions.clear();
}

void DeviceTabViewModel::retranslate() {
    titleChanged(); // signal
    m_connection->refresh();
    m_picker->retranslate();
}

void DeviceTabViewModel::updateState() {
    State state = Disconnected;
    bool error = false;
    if (m_choosing) {
        state = ChoosingDevice;
    } else if (m_busy) {
        state = Busy;
    } else if (m_session) {
        switch (m_session->connection().state) {
        case device::ConnectionState::Connecting:
        case device::ConnectionState::Disconnected: // auto-reconnecting
            state = Connecting;
            break;
        case device::ConnectionState::Connected:
            state = Connected;
            break;
        case device::ConnectionState::ProbeOpen: // the target is not connected (ADR-0069)
        case device::ConnectionState::Stopped:
            state = Disconnected;
            break;
        }
    }
    if (!m_choosing) {
        error = m_connection->error().valid();
    }
    if (state != m_state || error != m_hasError) {
        m_state = state;
        m_hasError = error;
        stateChanged(); // signal
    }
}

} // namespace hwio::gui

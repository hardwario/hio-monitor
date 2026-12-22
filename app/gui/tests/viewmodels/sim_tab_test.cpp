// Plan 0029 (ADR-0213, ADR-0214): a simulator tab against the fake simulator - connect, the J-Link
// pages hidden, the J-Link session view empty, ui/tabs save and restore, the picker row.

#include "fake_simulator.h"
#include "gui_test_support.h"
#include "settings_store.h"
#include "viewmodels/app_view_model.h"
#include "viewmodels/connection_view_model.h"
#include "viewmodels/device_tab_view_model.h"
#include "viewmodels/probe_picker_view_model.h"

#include <QString>
#include <QStringLiteral>
#include <QVariant>

#include <gtest/gtest.h>

#include <memory>

namespace {

using hwio::gui::AppViewModel;
using hwio::gui::DeviceTabViewModel;
using hwio::gui::ProbePickerViewModel;
using hwio::gui::test::waitFor;
using hwio::sim::testing::FakeSimulator;

const QString simulatorKey = QStringLiteral("developer/simulator");

class SimTabTest : public hwio::gui::test::GuiTest {
protected:
    void SetUp() override {
        GuiTest::SetUp();
        m_app = makeApp();
    }
    void TearDown() override {
        m_app.reset();
        GuiTest::TearDown();
    }

    [[nodiscard]] AppViewModel& app() { return *m_app; }
    [[nodiscard]] DeviceTabViewModel& tab() { return *m_app->currentTabViewModel(); }
    void enableSimulator(bool on) {
        ASSERT_TRUE(m_app->settingsStore()->setValue(simulatorKey, on));
    }
    void restart() {
        m_app.reset();
        m_app = makeApp();
    }
    [[nodiscard]] static QString addressOf(const FakeSimulator& simulator) {
        return QStringLiteral("127.0.0.1:%1").arg(simulator.port());
    }

private:
    std::unique_ptr<AppViewModel> m_app;
};

TEST_F(SimTabTest, ConnectsWithoutJLinkAndHidesJLinkPages) {
    FakeSimulator simulator;
    ASSERT_TRUE(tab().configureSim(QStringLiteral("chester"), addressOf(simulator)));
    EXPECT_TRUE(tab().simulator());
    EXPECT_FALSE(tab().pageAvailable(QStringLiteral("flash")));
    EXPECT_TRUE(tab().pageAvailable(QStringLiteral("console")));
    EXPECT_TRUE(tab().connection()->simulator());
    EXPECT_TRUE(tab().connection()->actionEnabled());
    EXPECT_FALSE(tab().connection()->canChangeTarget());

    tab().connectDevice();
    ASSERT_TRUE(waitFor([&] { return tab().state() == DeviceTabViewModel::Connected; }));
    EXPECT_EQ(tab().session(), nullptr); // no J-Link session
    ASSERT_NE(tab().consoleSession(), nullptr);
    // A probe-only session (a wizard's Diagnose) needs a J-Link.
    EXPECT_FALSE(tab().ensureSession(false));

    tab().disconnectDevice();
    EXPECT_EQ(tab().consoleSession(), nullptr);
    EXPECT_EQ(tab().state(), DeviceTabViewModel::Disconnected);
}

TEST_F(SimTabTest, RefusedConnectShowsTheError) {
    QString address;
    {
        FakeSimulator closed;
        address = addressOf(closed);
    } // nothing listens there any more
    ASSERT_TRUE(tab().configureSim(QStringLiteral("chester"), address));
    tab().connectDevice();
    ASSERT_TRUE(waitFor([&] { return tab().hasError(); }));
    EXPECT_NE(tab().state(), DeviceTabViewModel::Connected);
}

TEST_F(SimTabTest, InvalidConfigurationIsRefused) {
    EXPECT_FALSE(tab().configureSim(QStringLiteral("chester"), QStringLiteral("  ")));
    EXPECT_FALSE(tab().configureSim(QStringLiteral("nope"), QStringLiteral("127.0.0.1:4242")));
    EXPECT_FALSE(tab().simulator());
}

TEST_F(SimTabTest, RestoredOnlyWithTheDeveloperSetting) {
    enableSimulator(true);
    ASSERT_TRUE(tab().configureSim(QStringLiteral("chester"), QStringLiteral("127.0.0.1:4242")));
    restart();
    EXPECT_TRUE(tab().simulator());
    EXPECT_EQ(tab().simAddress(), QStringLiteral("127.0.0.1:4242"));
    EXPECT_EQ(tab().state(), DeviceTabViewModel::Disconnected); // never connects at start

    enableSimulator(false);
    app().saveState();
    restart();
    EXPECT_FALSE(tab().simulator()); // skipped: a Choose device tab instead
    EXPECT_TRUE(tab().choosing());
}

TEST_F(SimTabTest, PickerOffersTheSimulatorRowWithTheSetting) {
    ProbePickerViewModel& picker = *tab().picker();
    picker.setActive(true);
    const auto hasSimulatorRow = [&picker] {
        for (int row = 0; row < picker.count(); ++row) {
            if (picker.data(picker.index(row), ProbePickerViewModel::SimulatorRole).toBool()) {
                return row;
            }
        }
        return -1;
    };
    EXPECT_EQ(hasSimulatorRow(), -1);

    enableSimulator(true);
    picker.setActive(false);
    picker.setActive(true); // re-reads the setting
    ASSERT_TRUE(waitFor([&] { return hasSimulatorRow() >= 0; }));
    picker.choose(hasSimulatorRow());
    EXPECT_TRUE(picker.simulatorSelected());
    EXPECT_EQ(picker.simAddress(), QString::fromLatin1(ProbePickerViewModel::defaultSimAddress));
    EXPECT_TRUE(picker.canConnect());
    picker.setSimAddress(QStringLiteral(" "));
    EXPECT_FALSE(picker.canConnect());

    FakeSimulator simulator;
    picker.setSimAddress(addressOf(simulator));
    picker.connectSelected();
    EXPECT_TRUE(tab().simulator());
    ASSERT_TRUE(waitFor([&] { return tab().state() == DeviceTabViewModel::Connected; }));
}

} // namespace

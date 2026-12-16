// Copyright (c) 2009-2014 The Bitcoin developers
// Copyright (c) 2014-2015 The Dash developers
// Copyright (c) 2015-2021 The PIVX Core developers
// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#if defined(HAVE_CONFIG_H)
#include "config/pivx-config.h"
#endif

#include "chainparams.h"
#include <sodium.h>
#include "util/system.h"
#include "chartutilstests.h"
#include "governance_dialog_tests.h"
#include "guiconstants.h"
#include "guiutil.h"
#include "uritests.h"
#include "pqwidgettests.h"

#include <QApplication>
#include <QObject>
#include <QTest>

#if defined(QT_STATICPLUGIN)
#include <QtPlugin>
#if defined(QT_TEST_QPA_PLATFORM_OFFSCREEN)
Q_IMPORT_PLUGIN(QOffscreenIntegrationPlugin);
#endif
#if defined(QT_QPA_PLATFORM_MINIMAL)
Q_IMPORT_PLUGIN(QMinimalIntegrationPlugin);
#endif
#if defined(QT_QPA_PLATFORM_XCB)
Q_IMPORT_PLUGIN(QXcbIntegrationPlugin);
#elif defined(QT_QPA_PLATFORM_WINDOWS)
Q_IMPORT_PLUGIN(QWindowsIntegrationPlugin);
#elif defined(QT_QPA_PLATFORM_COCOA)
Q_IMPORT_PLUGIN(QCocoaIntegrationPlugin);
#endif
// Match the application's static image support when exercising wallet icons.
Q_IMPORT_PLUGIN(QJpegPlugin);
Q_IMPORT_PLUGIN(QICOPlugin);
Q_IMPORT_PLUGIN(QSvgPlugin);
Q_IMPORT_PLUGIN(QSvgIconPlugin);
Q_IMPORT_PLUGIN(QGifPlugin);
#endif

extern void noui_connect();

// This is all you need to run all the tests
#include <wallet/pqprover.h>

int main(int argc, char *argv[])
{
#if defined(ENABLE_WALLET) && defined(ENABLE_PQ_SHIELDED_EXPERIMENT)
    if (argc == 2 && std::string(argv[1]) == "--pq-proof-worker") return pqshwallet::WorkerMain();
#endif
    if (sodium_init() < 0)
        return 1;
    SetupEnvironment();
    if (!SetupNetworking())
        return 1;
    SelectParams(CBaseChainParams::MAIN);
    bool fInvalid = false;
    Q_INIT_RESOURCE(organiclife);
    Q_INIT_RESOURCE(organiclife_locale);

    // Don't remove this, it's needed to access
    // QApplication:: in the tests
    QApplication app(argc, argv);
    GUIUtil::EnsureReadableQtFonts();
    // Native Windows settings require an organization, as in real wallet startup.
    app.setOrganizationName(QAPP_ORG_NAME);
    app.setOrganizationDomain(QAPP_ORG_DOMAIN);
    app.setApplicationName("OrganicLife-test");
    qRegisterMetaType<CAmount>("CAmount");

    // Allow focused wallet regressions and visual previews without running unrelated suites.
    if (qEnvironmentVariable("OLC_QT_TEST_SUITE") == QStringLiteral("pq")) {
        PQWidgetTests tests;
        return QTest::qExec(&tests, argc, argv);
    }
    if (qEnvironmentVariable("OLC_QT_TEST_SUITE") == QStringLiteral("governance")) {
        GovernanceDialogTests tests;
        return QTest::qExec(&tests, argc, argv);
    }

    URITests test1;
    if (QTest::qExec(&test1) != 0)
        fInvalid = true;

    ChartUtilsTests test2;
    if (QTest::qExec(&test2) != 0)
        fInvalid = true;

    GovernanceDialogTests test3;
    if (QTest::qExec(&test3) != 0)
        fInvalid = true;

    PQWidgetTests pqTests;
    if (QTest::qExec(&pqTests) != 0)
        fInvalid = true;

    return fInvalid;
}

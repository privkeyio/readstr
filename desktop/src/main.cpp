// readstr: read RSS, Nostr long-form, and video subscriptions in an Omarchy window.

#include <QCoreApplication>
#include <QGuiApplication>
#include <QIcon>
#include <QLocale>
#include <QProcess>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QStandardPaths>
#include <QTextStream>
#include <QTimer>
#include <QUrl>
#include <cstdio>

#include "backend.h"
#include "cli.h"
#include "keystore.h"
#include "localnetwork.h"
#include "portalfilepicker.h"
#include "qrcode.h"
#include "theme.h"
#include "translator.h"

int main(int argc, char *argv[]) {
    QStringList arguments;
    for (int i = 1; i < argc; ++i)
        arguments << QString::fromLocal8Bit(argv[i]);

    // Headless commands must run without a display. They get a
    // QCoreApplication, which has the event loop the network needs but loads
    // no platform plugin (Omarchy's gtk3 platform theme exits the process when
    // no display is reachable), and the environment is left untouched, so
    // any helper process they start sees the user's own QT_QPA_* settings.
    if (!Cli::opensWindow(arguments)) {
        QCoreApplication app(argc, argv);
        app.setApplicationName("readstr");
        app.setApplicationVersion(Cli::version);
        // The CLI installs no translator and speaks English, so the numbers
        // in the messages it shares with the window (%L1) are plain too.
        QLocale::setDefault(QLocale::c());
        QTextStream out(stdout), err(stderr);
        const int code = Cli::finish(Cli::run(arguments, out, err), out, err);
        return std::fflush(stdout) != 0 || std::ferror(stdout) ? 1 : code;
    }

    QGuiApplication app(argc, argv);
    app.setApplicationName("readstr");
    app.setApplicationVersion(Cli::version);

    // Matches the window to readstr.desktop, so the compositor (Wayland app_id)
    // and the launcher pick up the installed icon.
    app.setDesktopFileName("readstr");
    app.setWindowIcon(QIcon::fromTheme("readstr"));

    QQuickStyle::setStyle("Material");

    // Installed before anything is translated, and every qsTr() binding is
    // re-evaluated when the Omarchy language changes.
    Translator translator;
    app.installTranslator(&translator);

    Theme theme;
    PortalFilePicker picker;
    // Before the backend, so it outlives the backend that uses it.
    SecretServiceKeyStore keyStore;
    Backend backend(&picker);
    backend.setKeyStore(&keyStore);

    // The Omarchy bar widget reads the unread count every minute; a change
    // made here asks it to read it now. `omarchy-shell -q` stays quiet and
    // succeeds when no shell or widget is listening, nothing waits for it,
    // and the timer turns a burst of reading into one call. The path found
    // here is the one run, so the call does not search PATH again. The
    // backend loaded the library, and may have migrated it, before this
    // connection existed, so the bar is asked once now as well: a widget
    // that refused the older schema would otherwise wait for its next poll.
    // A count still waiting on the timer when the app quits is sent at once,
    // because the timer is destroyed with main and would never fire. The
    // quit signal comes from inside app.exec(), while the timer and the path
    // are still alive.
    QTimer barRecount;
    const QString omarchyShell = QStandardPaths::findExecutable(QStringLiteral("omarchy-shell"));
    if (!omarchyShell.isEmpty()) {
        const auto recount = [omarchyShell] {
            QProcess::startDetached(omarchyShell, {"-q", "readstr", "recount"});
        };
        barRecount.setSingleShot(true);
        barRecount.setInterval(500);
        QObject::connect(&barRecount, &QTimer::timeout, recount);
        QObject::connect(&backend, &Backend::unreadChanged, &barRecount, qOverload<>(&QTimer::start));
        QObject::connect(&app, &QCoreApplication::aboutToQuit, &barRecount, [&barRecount, recount] {
            if (barRecount.isActive()) {
                barRecount.stop();
                recount();
            }
        });
        barRecount.start();
    }

    // Feeds are fetched in C++; QML reaches no network at all, so nothing in
    // an article can load a remote resource.
    LocalNetworkFactory localNetwork;
    QQmlApplicationEngine engine;
    engine.setNetworkAccessManagerFactory(&localNetwork);
    // The engine owns the provider. image://qr/ draws a nostrconnect://
    // link's QR code in process, so the link never leaves for a service.
    engine.addImageProvider(QStringLiteral("qr"), new QrImageProvider);
    QObject::connect(&translator, &Translator::changed, &engine, &QQmlEngine::retranslate);
    engine.rootContext()->setContextProperty("translator", &translator);
    engine.rootContext()->setContextProperty("theme", &theme);
    engine.rootContext()->setContextProperty("backend", &backend);
    engine.load(QUrl("qrc:/Main.qml"));
    if (engine.rootObjects().isEmpty())
        return 1;

    // Feeds refresh only while the window is open, as in omafeed.
    backend.startAutoRefresh();

    return app.exec();
}

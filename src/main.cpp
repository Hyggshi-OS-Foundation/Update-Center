#include <QApplication>
#include <QMessageBox>
#include <QFile>
#include <QTextStream>
#include <QProcess>
#include <QStandardPaths>
#include <QRegularExpression>
#include "aptmanager.h"
#include "mainwindow.h"

// ---------------------------------------------------------------------------
// Install the Hyggshi OS OTA client (runs the upstream install script through
// pkexec so polkit handles the privilege elevation).
// ---------------------------------------------------------------------------
static void installOtaClient()
{
    // We use pkexec bash -c "..." so that the curl | bash pipeline runs as
    // root while the GUI stays unprivileged.
    const QString script =
        QStringLiteral("curl -fsSL "
            "https://raw.githubusercontent.com/"
            "Hyggshi-OS-Research-Technology/Hyggshi-OS-Releases/"
            "main/hyggshi-os-ota/client/install.sh "
            "| bash");

    QProcess proc;
    proc.start(QStringLiteral("pkexec"),
               { QStringLiteral("bash"), QStringLiteral("-c"), script });
    proc.waitForFinished(-1);
}

int main(int argc, char* argv[])
{
    QApplication app(argc, argv);
    app.setApplicationName("Update Center");
    app.setOrganizationName("Hyggshi OS");
    app.setWindowIcon(QIcon(":/resources/updatecenter.svg"));

    // -----------------------------------------------------------------------
    // OTA client bootstrap — Hyggshi OS only (ID=hyggshios in os-release).
    // Update Center itself runs on any apt-based distro, but the OTA client
    // must never be installed or run on other distributions (Ubuntu, ...).
    // If the Hyggshi OTA client binary is not yet present, install it
    // automatically before opening the main window.
    // -----------------------------------------------------------------------
    if (AptManager::isHyggshiOS() &&
        !QFile::exists(QStringLiteral("/usr/bin/hyggshi-ota")) &&
        !QFile::exists(QStringLiteral("/usr/local/bin/hyggshi-ota"))) {
        QMessageBox infoBox;
        infoBox.setWindowTitle(QStringLiteral("Hyggshi OS Update Center"));
        infoBox.setIcon(QMessageBox::Information);
        infoBox.setText(QStringLiteral(
            "The Hyggshi OS OTA client is not installed on this system.\n"
            "It will be installed now. You may be asked to enter your password."));
        infoBox.setStandardButtons(QMessageBox::Ok | QMessageBox::Cancel);
        infoBox.setDefaultButton(QMessageBox::Ok);
        if (infoBox.exec() == QMessageBox::Ok) {
            installOtaClient();
        }
    }

    MainWindow window;
    window.setWindowIcon(QIcon(":/resources/updatecenter.svg"));
    window.show();

    return app.exec();
}

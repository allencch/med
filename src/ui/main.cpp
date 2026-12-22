#include <QApplication>
#include <QMetaType>
#include <QCommandLineParser>
#include <QCommandLineOption>
#include <vector>
#include <sys/types.h>
#include "ui/MainWindow.hpp"
#include "med/MemScanner.hpp"
#include "ui/MedWorker.hpp"

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    
    QCommandLineParser parser;
    parser.setApplicationDescription("Med memory editor");
    parser.addHelpOption();
    parser.addOption(QCommandLineOption(
        QStringLiteral("cpu-max"),
        QStringLiteral("Use all available CPU cores for scanning")));
    parser.process(app);
    use_max_threads() = parser.isSet(QStringLiteral("cpu-max"));

    qRegisterMetaType<std::vector<ScanResult>>();
    qRegisterMetaType<std::vector<WatchedAddress>>();
    qRegisterMetaType<ScanType>();
    qRegisterMetaType<ScanParser::OpType>();
    qRegisterMetaType<pid_t>();

    MainWindow window;
    window.show();
    return app.exec();
}

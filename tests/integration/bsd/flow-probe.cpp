// Runs the in-process BSD connection monitor headlessly for measure.py: one
// line per flow per snapshot, "proto local_port remote_port pid comm", each
// snapshot closed by "." — until stdin closes.
#include "backend/bsd/BsdConnectionMonitor.h"

#include <QCoreApplication>
#include <QSocketNotifier>

#include <cstdio>
#include <unistd.h>

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    qRegisterMetaType<QList<Connection>>();

    qiftop::backend::bsd::BsdConnectionMonitor mon;
    QObject::connect(&mon, &ConnectionMonitor::connectionsUpdated, &app,
                     [](const QList<Connection> &flows) {
        for (const Connection &c : flows)
            std::printf("%d %u %u %d %s\n", int(toIanaProto(c.proto)),
                        unsigned(c.local.port), unsigned(c.remote.port), c.process.pid,
                        qPrintable(c.process.valid() ? c.process.comm : QStringLiteral("-")));
        std::puts(".");
        std::fflush(stdout);
    });
    QSocketNotifier in(STDIN_FILENO, QSocketNotifier::Read);
    QObject::connect(&in, &QSocketNotifier::activated, &app, [] {
        char b[64];
        if (::read(STDIN_FILENO, b, sizeof(b)) <= 0)
            QCoreApplication::quit();
    });
    mon.start();
    return app.exec();
}

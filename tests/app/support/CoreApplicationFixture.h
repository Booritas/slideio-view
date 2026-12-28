#pragma once

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>

#include <functional>

/// The one QCoreApplication of the test process, created on first use. Sockets
/// deliver nothing without one, and Catch2 owns main().
inline QCoreApplication& coreApplication()
{
    static int argc = 1;
    static char name[] = "slideio-viewer-app-tests";
    static char* argv[] = {name, nullptr};
    static QCoreApplication application(argc, argv);
    return application;
}

/// Runs the event loop until done() holds. False when it still does not after
/// timeoutMs.
inline bool waitUntil(const std::function<bool()>& done, int timeoutMs)
{
    QElapsedTimer timer;
    timer.start();
    while (!done()) {
        if (timer.hasExpired(timeoutMs)) {
            return false;
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    }
    return true;
}

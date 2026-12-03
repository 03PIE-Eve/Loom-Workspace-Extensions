#pragma once

#include "workspace_extension_contract.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QStandardPaths>
#include <QThread>
#include <QUuid>
#include <stdexcept>

namespace workspace_test {
using namespace plugin_runtime;

inline void expect(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

template<class T>
T require(Result<T> result)
{
    if (!result.hasValue()) throw std::runtime_error(result.error().message);
    return std::move(result).value();
}

template<class T>
typename Task<T>::Snapshot wait(const Task<T>& task)
{
    QElapsedTimer timer;
    timer.start();
    while (!task.isReady()) {
        expect(timer.elapsed() < 15000, "timed out waiting for the extension service");
        QCoreApplication::processEvents();
        QThread::msleep(1);
    }
    auto result = task.tryResult();
    expect(bool(result), "the completed task has no result");
    return result;
}

struct LogSink final : workbench::DesktopRunLogSink {
    Result<std::uint64_t> write(std::string, ui::OutputLevel, ui::OutputDiagnostic) override
    {
        return Result<std::uint64_t>::success(1);
    }
};

inline QDir isolatedProfile(const QString& label)
{
    QStandardPaths::setTestModeEnabled(true);
    const auto name = label + QUuid::createUuid().toString(QUuid::WithoutBraces);
    QCoreApplication::setApplicationName(name);
    QDir profile(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation));
    if (!profile.isAbsolute() || profile.dirName() != name || profile.exists() ||
        !QDir().mkpath(profile.absolutePath()))
        throw std::runtime_error("cannot initialize isolated test profile " + profile.path().toStdString() +
                                 " for " + name.toStdString());
    return profile;
}

inline void removeProfile(QDir& profile)
{
    expect(profile.canonicalPath() == profile.absolutePath() && profile.removeRecursively(),
           "cannot remove the isolated test profile");
}
}

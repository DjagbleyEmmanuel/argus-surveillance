#pragma once

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QStandardPaths>
#include <QString>

#include <cstdlib>
#include <string>

namespace core {

// Root folder for clips + snapshots. A package launched from a desktop icon
// has an undefined working directory, so the old cwd-relative "recordings/"
// scattered media wherever the launcher happened to start. Resolution:
//   1. $ARGUS_MEDIA_DIR
//   2. the historical cwd-relative folders, if they already exist (so old
//      recordings stay visible after the upgrade)
//   3. <Movies>/Argus
inline QString defaultMediaRoot() {
    const char* env = std::getenv("ARGUS_MEDIA_DIR");
    if (env && *env) return QString::fromLocal8Bit(env);
    // Historical cwd-relative folders first (so old recordings stay visible),
    // then the home folder: a desktop launcher starts the app with cwd=$HOME,
    // which is where those clips actually ended up.
    if (QDir(QStringLiteral("recordings")).exists() ||
        QDir(QStringLiteral("snapshots")).exists())
        return QDir::currentPath();
    if (QDir(QDir::homePath() + QStringLiteral("/recordings")).exists() ||
        QDir(QDir::homePath() + QStringLiteral("/snapshots")).exists())
        return QDir::homePath();
    const QString movies = QStandardPaths::writableLocation(QStandardPaths::MoviesLocation);
    return (movies.isEmpty() ? QDir::homePath() : movies) + QStringLiteral("/Argus");
}

inline QString recordingsDir(const QString& root) {
    return QDir(root).filePath(QStringLiteral("recordings"));
}

inline QString snapshotsDir(const QString& root) {
    return QDir(root).filePath(QStringLiteral("snapshots"));
}

// Runtime models directory. Search order:
//   1. $ARGUS_ASSETS_DIR environment override
//   2. ARGUS_ASSETS_DIR compile definition (installed .deb location)
//   3. <appdir>/../share/argus/models   (installed .deb)
//   4. <appdir>/assets/models            (dev run from the build tree)
//   5. ./assets/models                   (legacy: run from repo/build cwd)
//   6. /usr/share/argus/models           (last resort)
// All but the last are only accepted if the directory actually exists.
inline std::string modelsDir() {
    const char* env = std::getenv("ARGUS_ASSETS_DIR");
    if (env && *env && QFileInfo::exists(QString::fromLocal8Bit(env)))
        return std::string(env);

#ifdef ARGUS_ASSETS_DIR
    if (QFileInfo::exists(QStringLiteral(ARGUS_ASSETS_DIR)))
        return std::string(ARGUS_ASSETS_DIR);
#endif

    const QString appdir = QCoreApplication::applicationDirPath();
    const QStringList candidates = {
        appdir + "/../share/argus/models",
        appdir + "/assets/models",
        QStringLiteral("assets/models"),
        QStringLiteral("/usr/share/argus/models"),
    };
    for (const QString& c : candidates) {
        if (QFileInfo::exists(c)) return c.toStdString();
    }
    return "assets/models";
}

}  // namespace core

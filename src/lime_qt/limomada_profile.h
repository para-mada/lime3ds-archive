// Copyright 2026 LimoMada3DS contributors
// Licensed under GPLv3 or any later version

#pragma once

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>

namespace LimoMadaIntegration {

// Only the previous installed LimoMada profile is a migration source. The title's
// format metadata belongs to the save archive (ArchiveSource_SDSaveData).
inline QString InitializeProfile(const QDir& install, const QDir& roaming, QDir& profile) {
    const auto portable = install.filePath(QStringLiteral("user"));
    if (QFileInfo(portable).isDir()) {
        profile = QDir(portable);
        return {};
    }

    profile = QDir(roaming.filePath(QStringLiteral("LimoMada3DS")));
    if (!profile.mkpath(QStringLiteral("."))) {
        return QStringLiteral("No se pudo crear el perfil de LimoMada en %1.").arg(profile.path());
    }
    QFile marker(profile.filePath(QStringLiteral(".sol-luna-import-v1")));
    if (marker.exists()) {
        return {};
    }

    const QDir legacy(roaming.filePath(QStringLiteral("Lime3DS")));
    for (const auto& title : {QStringLiteral("00164800"), QStringLiteral("00175e00")}) {
        const QString relative = QStringLiteral("sdmc/Nintendo 3DS/00000000000000000000000000000000/"
                                                 "00000000000000000000000000000000/title/00040000/") +
                                 title;
        const QDir source(legacy.filePath(relative + QStringLiteral("/data")));
        const QDir target(profile.filePath(relative));
        const auto main = QStringLiteral("00000001/main");
        const auto metadata = QStringLiteral("00000001.metadata");
        if (target.exists(QStringLiteral("data")) || !source.exists(main)) {
            continue;
        }

        // Publish the complete archive at once. A retry never replaces local progress.
        const auto error = QStringLiteral("No se pudo copiar la partida de %1 a %2. "
                                          "El original se conserva en %3.")
                               .arg(title == QStringLiteral("00164800") ? QStringLiteral("Sol")
                                                                         : QStringLiteral("Luna"),
                                    target.path(), source.path());
        if (!target.mkpath(QStringLiteral("."))) {
            return error;
        }
        QTemporaryDir staging(target.filePath(QStringLiteral(".import-XXXXXX")));
        if (!staging.isValid() || !QDir(staging.path()).mkdir(QStringLiteral("00000001")) ||
            !QFile::copy(source.filePath(main), staging.filePath(main)) ||
            !QFile::copy(source.filePath(metadata), staging.filePath(metadata)) ||
            !QDir().rename(staging.path(), target.filePath(QStringLiteral("data")))) {
            return error;
        }
        staging.setAutoRemove(false);
    }
    // Also record an empty first run so later saves from Lime3DS are never picked up.
    if (!marker.open(QIODevice::NewOnly | QIODevice::WriteOnly) && !marker.exists()) {
        return QStringLiteral("No se pudo registrar la importación en %1.").arg(profile.path());
    }
    return {};
}

} // namespace LimoMadaIntegration

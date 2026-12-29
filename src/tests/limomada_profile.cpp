// Copyright 2026 LimoMada3DS contributors
// Licensed under GPLv3 or any later version

// Standalone QtCore regression test. Run with assertions enabled.
#include <cassert>
#include "lime_qt/limomada_profile.h"

#ifdef NDEBUG
#error Enable assertions when building this test
#endif

static void Write(const QString& path, const QByteArray& data) {
    assert(QDir().mkpath(QFileInfo(path).absolutePath()));
    QFile file(path);
    assert(file.open(QIODevice::WriteOnly));
    assert(file.write(data) == data.size());
}

static QByteArray Read(const QString& path) {
    QFile file(path);
    assert(file.open(QIODevice::ReadOnly));
    return file.readAll();
}

int main() {
    using LimoMadaIntegration::InitializeProfile;
    QTemporaryDir temp;
    assert(temp.isValid());
    const QDir install(temp.filePath("program"));
    const QDir roaming(temp.filePath("datos de prueba"));
    const QDir old(roaming.filePath("Lime3DS"));
    const QDir local(roaming.filePath("LimoMada3DS"));
    const QString titles = "sdmc/Nintendo 3DS/00000000000000000000000000000000/"
                           "00000000000000000000000000000000/title/00040000/";
    const QString sun = titles + "00164800/data/";
    const QString moon = titles + "00175e00/data/";
    const QString main_file = "00000001/main";
    const QString metadata = "00000001.metadata";
    Write(old.filePath("config/qt-config.ini"), "old settings");
    Write(old.filePath("shaders/cache"), "cache");
    Write(old.filePath(sun + main_file), "sun");
    Write(old.filePath(sun + metadata), "sun format");
    Write(old.filePath(moon + main_file), "moon");
    Write(old.filePath(moon + main_file + ".bak"), "backup");
    Write(old.filePath(titles + "00123456/data/" + main_file), "other game");
    Write(roaming.filePath("Azahar/" + moon + main_file), "unrelated");

    QDir profile;
    // An incomplete archive must not be published or marked as imported.
    assert(!InitializeProfile(install, roaming, profile).isEmpty());
    assert(profile == local);
    assert(Read(local.filePath(sun + main_file)) == "sun");
    assert(Read(local.filePath(sun + metadata)) == "sun format");
    assert(!local.exists(moon));
    Write(local.filePath(sun + main_file), "local progress");
    Write(old.filePath(moon + metadata), "moon format");
    assert(InitializeProfile(install, roaming, profile).isEmpty());
    assert(Read(local.filePath(sun + main_file)) == "local progress");
    assert(Read(old.filePath(sun + main_file)) == "sun");
    assert(Read(local.filePath(moon + main_file)) == "moon");
    assert(Read(local.filePath(moon + metadata)) == "moon format");
    assert(!local.exists(moon + main_file + ".bak"));
    assert(!local.exists("config") && !local.exists("shaders"));
    assert(!local.exists(titles + "00123456"));
    assert(QDir(local.filePath(moon)).removeRecursively());
    assert(InitializeProfile(install, roaming, profile).isEmpty());
    assert(!local.exists(moon));

    const QDir fresh(temp.filePath("fresh"));
    Write(fresh.filePath("Azahar/" + sun + main_file), "other");
    assert(InitializeProfile(install, fresh, profile).isEmpty());
    Write(fresh.filePath("Lime3DS/" + sun + main_file), "late");
    Write(fresh.filePath("Lime3DS/" + sun + metadata), "late format");
    assert(InitializeProfile(install, fresh, profile).isEmpty());
    assert(!profile.exists("sdmc"));

    assert(install.mkpath("user"));
    assert(InitializeProfile(install, roaming, profile).isEmpty());
    assert(profile == QDir(install.filePath("user")));
    assert(!profile.exists("sdmc"));
}

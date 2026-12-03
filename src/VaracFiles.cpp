#include "VaracFiles.h"

#include <QDir>
#include <QFileInfo>

QStringList VaracFiles::wineRoots() {
    QStringList out;
#ifndef Q_OS_WIN
    QDir home(QDir::homePath());
    for (const QString &d : home.entryList({".wine*"}, QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot))
        if (QFileInfo::exists(home.filePath(d + "/drive_c"))) out << home.filePath(d + "/drive_c");
    QDir prefixes(home.filePath(".local/share/wineprefixes"));
    for (const QString &d : prefixes.entryList(QDir::Dirs | QDir::NoDotAndDotDot))
        if (QFileInfo::exists(prefixes.filePath(d + "/drive_c"))) out << prefixes.filePath(d + "/drive_c");
#endif
    return out;
}

QStringList VaracFiles::varacDirs() {
    QStringList out;
    QStringList roots;
#ifdef Q_OS_WIN
    roots << qEnvironmentVariable("SystemDrive", "C:") + "\\";
#else
    roots = wineRoots();
#endif
    for (const QString &r : roots) {
        QDir root(r);
        for (const QString &vd : root.entryList({"VarAC*"}, QDir::Dirs | QDir::NoDotAndDotDot))
            out << root.filePath(vd);
    }
    return out;
}

QStringList VaracFiles::settingsFiles() {
    QStringList out;
    for (const QString &vd : varacDirs()) {
        QDir d(vd);
        for (const QString &ini : d.entryList({"VarAC.ini", "VarAC - *.ini"}, QDir::Files)) {
            QString p = QFileInfo(d.filePath(ini)).absoluteFilePath();
            if (!out.contains(p)) out << p;
        }
    }
    return out;
}

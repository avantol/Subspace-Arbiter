#pragma once
// Where VarAC's settings files are on this PC, for the Setup text: the one setting
// the operator makes in them by hand (SafetyPTTOffEveryMinute=OFF) names the files.
// Nothing of VarAC's is read or written by the arbiter since 1.0.12 (the command log
// watch and the cluster lock went with the hold method).
#include <QString>
#include <QStringList>

namespace VaracFiles {
QStringList wineRoots();      // Linux: each Wine prefix's drive_c
QStringList varacDirs();      // each VarAC* folder at the drive root(s)
QStringList settingsFiles();  // VarAC.ini and "VarAC - <profile>.ini" in them
}

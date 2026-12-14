#include "storage.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QLockFile>
#include <QStandardPaths>
#include <cstdio>
#include <fcntl.h>

// A second launch may race us. Never replace a file or directory at the new path.
static bool move(const QString &from, const QString &to) {
    return QFileInfo::exists(from) && !QFileInfo(from).isSymLink()
        && QDir().mkpath(QFileInfo(to).absolutePath())
        && renameat2(AT_FDCWD,QFile::encodeName(from),AT_FDCWD,QFile::encodeName(to),RENAME_NOREPLACE)==0;
}

void migrateStorage() {
    const auto name=QCoreApplication::applicationName();
    for(auto location:{QStandardPaths::GenericConfigLocation,QStandardPaths::GenericDataLocation,QStandardPaths::GenericCacheLocation}) {
        const auto base=QStandardPaths::writableLocation(location);
        const auto old=base+"/omacom";
        if(base.isEmpty() || !QFileInfo(old).isDir() || QFileInfo(old).isSymLink()) continue;
        const auto from=old+"/"+name;
        const auto to=base+"/Omacom/"+name;
        if(location==QStandardPaths::GenericConfigLocation) {
            move(from+".conf",to+".conf");
        } else if(location==QStandardPaths::GenericCacheLocation) {
            move(from,to);
        } else if(!QFileInfo(from).isSymLink() && !QFileInfo(from+"/recordings").isSymLink()) {
            const QDir recordings(from+"/recordings");
            for(const auto &take:recordings.entryInfoList(QDir::Dirs|QDir::NoDotAndDotDot|QDir::NoSymLinks)) {
                // Older versions hold this lock throughout recording and editing.
                QLockFile lock(take.filePath()+"/.lock");
                lock.setStaleLockTime(0);
                if(!lock.tryLock(0)) continue;
                const auto destination=to+"/recordings/"+take.fileName();
                if(move(take.filePath(),destination)) QFile::remove(destination+"/.lock");
            }
            QDir().rmdir(recordings.path());
            QDir().rmdir(from);
        }
        QDir().rmdir(old);
    }
}

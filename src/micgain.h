/*
  harbour-micgain — MicGain
  Copyright (C) 2026  harbour-micgain contributors — GPLv3 or later.

  Reads and writes the persistent recording volume PulseAudio keeps for the
  stream restore id "source-output-by-application-name:Advanced Camera".

  Sailfish's module-stream-restore-nemo does not speak the standard
  ext-stream-restore protocol, so the database cannot be edited directly.
  Writing therefore briefly opens a real record stream whose application.name
  is "Advanced Camera" and sets its volume; the module persists the new value
  under the shared id. The microphone is active for a fraction of a second
  per write; no audio data is read or kept.

  Reading only parses the database file. It never touches PulseAudio or the
  microphone, so opening the app has no effect on the audio system.
*/
#ifndef MICGAIN_H
#define MICGAIN_H

#include <QHash>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariant>

class MicGain : public QObject
{
    Q_OBJECT
    // The application name whose stored volume is read/written. Each name
    // has its own independent entry in PulseAudio's stream-restore database.
    Q_PROPERTY(QString target READ target WRITE setTarget NOTIFY changed)
    // Stored value of the current target in percent; 0 = not known.
    Q_PROPERTY(int currentPercent READ currentPercent NOTIFY changed)
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    // Human-readable error of the last operation, "" if it succeeded.
    Q_PROPERTY(QString error READ error NOTIFY changed)
    // Progress of a running resetAll(): entries done / entries in total.
    // resetTotal is 0 when no reset is running.
    Q_PROPERTY(int resetDone READ resetDone NOTIFY changed)
    Q_PROPERTY(int resetTotal READ resetTotal NOTIFY changed)

public:
    explicit MicGain(QObject *parent = nullptr);

    QString target() const { return m_target; }
    void setTarget(const QString &name);
    int currentPercent() const { return m_percent; }
    bool busy() const { return m_busy; }
    QString error() const { return m_error; }
    int resetDone() const { return m_resetDone; }
    int resetTotal() const { return m_resetTotal; }

    Q_INVOKABLE void refresh();          // read the stored value from disk
    Q_INVOKABLE void apply(int percent); // set and persist a new value

    // Sets every recording entry found by scanTargets() back to 100 % —
    // including the hidden per-process QtPulseAudio:<pid> ones — one after
    // the other on a worker thread.
    Q_INVOKABLE void resetAll();

    // Application names that already have a recording entry in PulseAudio's
    // stream-restore database, i.e. every app that has ever recorded on this
    // device. Parsed straight from the on-disk database file.
    Q_INVOKABLE QStringList scanTargets() const;

    // Launcher icon for a stream's application name, matched against the
    // Name= entries of the installed .desktop files. Returns the Icon= value
    // (a theme icon name, or an absolute path) or "" when no app matches —
    // the QML side supplies a generic fallback then.
    Q_INVOKABLE QString iconFor(const QString &appName) const;

    // All launcher-visible installed apps as {name, icon} maps, sorted by
    // name. Used by the picker: selecting one creates the gain entry under
    // that app's name proactively — the value takes effect with the app's
    // first recording.
    Q_INVOKABLE QVariantList installedApps() const;

signals:
    void changed();
    // Internal: emitted from the worker thread, queued into the GUI thread.
    void workerWrote(const QString &name, int percent);
    void workerDone(const QString &error);
    void workerProgress(int done);

private slots:
    void onWorkerWrote(const QString &name, int percent);
    void onWorkerDone(const QString &error);
    void onWorkerProgress(int done);

private:
    // Stored percent for an app, 100 if it has no entry, -1 if unreadable.
    int storedPercent(const QString &name) const;

    struct Written { int percent; qint64 when; };
    // Values written in this session; they win over the file until
    // PulseAudio has saved it.
    QHash<QString, Written> m_written;

    QString m_target = QStringLiteral("Advanced Camera");
    int m_percent = 0;
    bool m_busy = false;
    QString m_error;
    int m_resetDone = 0;
    int m_resetTotal = 0;
    void ensureDesktopIndex() const;

    // Built lazily from /usr/share/applications on first use:
    // normalized desktop Name -> Icon value, plus the display list.
    mutable QHash<QString, QString> m_iconIndex;
    mutable QVariantList m_installedApps;
    mutable bool m_iconIndexBuilt = false;
};

#endif // MICGAIN_H

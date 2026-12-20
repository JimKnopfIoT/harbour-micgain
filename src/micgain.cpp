/*
  harbour-micgain — MicGain
  Copyright (C) 2026  harbour-micgain contributors — GPLv3 or later.
*/
#include "micgain.h"

#include <cstring>
#include <thread>

#include <QDateTime>
#include <QDir>
#include <QFile>

#include <pulse/pulseaudio.h>

namespace {

struct Ctx {
    pa_threaded_mainloop *ml = nullptr;
    pa_context *ctx = nullptr;
    pa_stream *stream = nullptr;
    int readPercent = -1;
    bool opOk = false;

    // Format of the microphone source, see sourceCb().
    bool haveSpec = false;
    bool specIsBuiltin = false;
    pa_sample_spec spec;
    pa_channel_map map;
};

void ctxState(pa_context *, void *ud)
{
    pa_threaded_mainloop_signal(static_cast<pa_threaded_mainloop *>(ud), 0);
}

void streamState(pa_stream *, void *ud)
{
    pa_threaded_mainloop_signal(static_cast<pa_threaded_mainloop *>(ud), 0);
}

void infoCb(pa_context *, const pa_source_output_info *i, int eol, void *ud)
{
    Ctx *c = static_cast<Ctx *>(ud);
    if (eol) {
        pa_threaded_mainloop_signal(c->ml, 0);
        return;
    }
    if (i->volume.channels > 0)
        c->readPercent =
            (int)((i->volume.values[0] * 100.0 / PA_VOLUME_NORM) + 0.5);
}

// Remembers the current format of the source our stream will land on: the
// droid source marked as built-in input, else the first real (non-monitor)
// source.
void sourceCb(pa_context *, const pa_source_info *i, int eol, void *ud)
{
    Ctx *c = static_cast<Ctx *>(ud);
    if (eol) {
        pa_threaded_mainloop_signal(c->ml, 0);
        return;
    }
    if (i->monitor_of_sink != PA_INVALID_INDEX
            || !pa_sample_spec_valid(&i->sample_spec)
            || !pa_channel_map_compatible(&i->channel_map, &i->sample_spec))
        return;
    const char *p = pa_proplist_gets(i->proplist, "droid.input.builtin");
    const bool builtin = p && strcmp(p, "true") == 0;
    if (c->haveSpec && (c->specIsBuiltin || !builtin))
        return;
    c->spec = i->sample_spec;
    c->map = i->channel_map;
    c->specIsBuiltin = builtin;
    c->haveSpec = true;
}

void successCb(pa_context *, int success, void *ud)
{
    Ctx *c = static_cast<Ctx *>(ud);
    c->opOk = success != 0;
    pa_threaded_mainloop_signal(c->ml, 0);
}

void waitOp(Ctx &c, pa_operation *o)
{
    if (!o)
        return;
    while (pa_operation_get_state(o) == PA_OPERATION_RUNNING)
        pa_threaded_mainloop_wait(c.ml);
    pa_operation_unref(o);
}

void teardown(Ctx &c, bool locked)
{
    if (!c.ml)
        return;
    if (!locked)
        pa_threaded_mainloop_lock(c.ml);
    if (c.stream) {
        pa_stream_disconnect(c.stream);
        pa_stream_unref(c.stream);
    }
    if (c.ctx) {
        pa_context_disconnect(c.ctx);
        pa_context_unref(c.ctx);
    }
    pa_threaded_mainloop_unlock(c.ml);
    pa_threaded_mainloop_stop(c.ml);
    pa_threaded_mainloop_free(c.ml);
    c.ml = nullptr;
}

// Blocking sequence, runs on a worker thread. Sets the volume and returns the
// read-back percent, or -1 with *error filled in.
// appName must match the target app's stream name byte for byte, spaces
// included — the stream restore id is keyed on it.
int writeVolume(const QByteArray &appName, int setPercent, QString *error)
{
    Ctx c;
    c.ml = pa_threaded_mainloop_new();

    pa_proplist *pl = pa_proplist_new();
    pa_proplist_sets(pl, PA_PROP_APPLICATION_NAME, appName.constData());
    c.ctx = pa_context_new_with_proplist(pa_threaded_mainloop_get_api(c.ml),
                                         appName.constData(), pl);
    pa_context_set_state_callback(c.ctx, ctxState, c.ml);

    pa_threaded_mainloop_start(c.ml);
    pa_threaded_mainloop_lock(c.ml);

    if (pa_context_connect(c.ctx, nullptr, PA_CONTEXT_NOFLAGS, nullptr) < 0) {
        *error = QStringLiteral("PulseAudio: %1")
                     .arg(pa_strerror(pa_context_errno(c.ctx)));
        pa_proplist_free(pl);
        teardown(c, true);
        return -1;
    }
    for (;;) {
        pa_context_state_t st = pa_context_get_state(c.ctx);
        if (st == PA_CONTEXT_READY)
            break;
        if (!PA_CONTEXT_IS_GOOD(st)) {
            *error = QStringLiteral("PulseAudio: %1")
                         .arg(pa_strerror(pa_context_errno(c.ctx)));
            pa_proplist_free(pl);
            teardown(c, true);
            return -1;
        }
        pa_threaded_mainloop_wait(c.ml);
    }

    // Use the format the microphone source already has. The format does not
    // matter for the volume, but a different one makes Sailfish's droid
    // source close and reopen the input in the Android audio HAL.
    waitOp(c, pa_context_get_source_info_list(c.ctx, sourceCb, &c));
    if (!c.haveSpec) {
        c.spec.format = PA_SAMPLE_S16LE;
        c.spec.rate = 48000;
        c.spec.channels = 1;
        pa_channel_map_init_mono(&c.map);
    }
    c.stream = pa_stream_new_with_proplist(c.ctx, "Record Stream", &c.spec,
                                           &c.map, pl);
    pa_proplist_free(pl);
    if (!c.stream) {
        *error = QStringLiteral("PulseAudio: %1")
                     .arg(pa_strerror(pa_context_errno(c.ctx)));
        teardown(c, true);
        return -1;
    }
    pa_stream_set_state_callback(c.stream, streamState, c.ml);

    pa_buffer_attr attr;
    memset(&attr, 0xff, sizeof(attr));
    attr.fragsize = (uint32_t)pa_usec_to_bytes(10 * PA_USEC_PER_MSEC, &c.spec);
    // nullptr device: the default source; Sailfish's routing policy puts
    // record streams on the active input anyway, and the restore entry is
    // keyed by name, not by device.
    if (pa_stream_connect_record(c.stream, nullptr, &attr,
                                 PA_STREAM_NOFLAGS) < 0) {
        *error = QStringLiteral("PulseAudio: %1")
                     .arg(pa_strerror(pa_context_errno(c.ctx)));
        teardown(c, true);
        return -1;
    }
    for (;;) {
        pa_stream_state_t st = pa_stream_get_state(c.stream);
        if (st == PA_STREAM_READY)
            break;
        if (!PA_STREAM_IS_GOOD(st)) {
            *error = QStringLiteral("PulseAudio: %1")
                         .arg(pa_strerror(pa_context_errno(c.ctx)));
            teardown(c, true);
            return -1;
        }
        pa_threaded_mainloop_wait(c.ml);
    }

    uint32_t idx = pa_stream_get_index(c.stream);

    pa_cvolume v;
    pa_cvolume_init(&v);
    pa_cvolume_set(&v, 1,
                   (pa_volume_t)(PA_VOLUME_NORM * (double)setPercent / 100.0));
    waitOp(c, pa_context_set_source_output_volume(c.ctx, idx, &v,
                                                  successCb, &c));
    if (!c.opOk) {
        *error = QStringLiteral("PulseAudio: setting the volume failed");
        teardown(c, true);
        return -1;
    }

    waitOp(c, pa_context_get_source_output_info(c.ctx, idx, infoCb, &c));
    int result = c.readPercent;
    teardown(c, true);
    if (result < 0)
        *error = QStringLiteral("PulseAudio: reading the volume failed");
    return result;
}

// Recording entries carry this key prefix, followed by the app name.
const char kPrefix[] = "source-output-by-application-name:";

// PulseAudio writes database changes to disk up to 10 s late.
const qint64 kSaveDelayMs = 15000;

// Walks all records of PulseAudio's "simple database" files: a flat sequence
// of [u32 keylen][key][u32 datalen][data], lengths little endian (host order
// of the phone; verified against the real file). Newest file first. Returns
// false if no file could be read.
template <typename F>
bool forEachRecord(F callback)
{
    bool any = false;
    const QDir dir(QDir::homePath() + QStringLiteral("/.config/pulse"));
    const QStringList files = dir.entryList(
        QStringList() << QStringLiteral("*-stream-volumes.simple"),
        QDir::Files, QDir::Time);
    for (const QString &fn : files) {
        QFile f(dir.filePath(fn));
        if (!f.open(QIODevice::ReadOnly))
            continue;
        any = true;
        const QByteArray d = f.readAll();
        int pos = 0;
        auto readLen = [&](quint32 *len) -> bool {
            if (pos + 4 > d.size())
                return false;
            const uchar *p = reinterpret_cast<const uchar *>(d.constData() + pos);
            *len = quint32(p[0]) | (quint32(p[1]) << 8)
                 | (quint32(p[2]) << 16) | (quint32(p[3]) << 24);
            pos += 4;
            // Keys and volume payloads are tiny; a huge length means we lost
            // sync (or the format changed) — stop rather than misparse.
            return *len <= 4096;
        };
        for (;;) {
            quint32 keyLen = 0, dataLen = 0;
            if (!readLen(&keyLen) || pos + (int)keyLen > d.size())
                break;
            const QByteArray key = d.mid(pos, keyLen);
            pos += keyLen;
            if (!readLen(&dataLen) || pos + (int)dataLen > d.size())
                break;
            callback(key, d.mid(pos, dataLen));
            pos += dataLen;
        }
    }
    return any;
}

// Volume of one stream-restore entry in percent, -1 if not understood. The
// data is a PulseAudio tagstruct, each value preceded by a type tag:
//   'B' version, '1'/'0' volume_valid, 'm' count + one byte per channel,
//   'v' count + one big-endian u32 per channel, ...
int entryPercent(const QByteArray &d)
{
    const uchar *p = reinterpret_cast<const uchar *>(d.constData());
    const int size = d.size();
    if (size < 5 || p[0] != 'B' || (p[2] != '0' && p[2] != '1') || p[3] != 'm')
        return -1;
    if (p[2] == '0')
        return 100; // no volume stored, the stream starts at the default
    const int vol = 5 + p[4];
    if (vol + 6 > size || p[vol] != 'v' || p[vol + 1] < 1)
        return -1;
    const quint32 v = (quint32(p[vol + 2]) << 24) | (quint32(p[vol + 3]) << 16)
                    | (quint32(p[vol + 4]) << 8) | quint32(p[vol + 5]);
    return (int)(v * 100.0 / PA_VOLUME_NORM + 0.5);
}

} // namespace

MicGain::MicGain(QObject *parent)
    : QObject(parent)
{
    // The worker emits from its own thread; the queued connection marshals
    // the result back onto the GUI thread.
    connect(this, &MicGain::workerDone, this, &MicGain::onWorkerDone,
            Qt::QueuedConnection);
    connect(this, &MicGain::workerWrote, this, &MicGain::onWorkerWrote,
            Qt::QueuedConnection);
    connect(this, &MicGain::workerProgress, this, &MicGain::onWorkerProgress,
            Qt::QueuedConnection);
}

void MicGain::setTarget(const QString &name)
{
    const QString trimmed = name.trimmed();
    if (trimmed.isEmpty() || trimmed == m_target)
        return;
    m_target = trimmed;
    // The old reading belongs to the old target; show "unknown" until the
    // refresh the UI triggers next comes back.
    m_percent = 0;
    m_error.clear();
    emit changed();
}

void MicGain::refresh()
{
    const int pct = storedPercent(m_target);
    m_percent = pct < 0 ? 0 : pct;
    emit changed();
}

int MicGain::storedPercent(const QString &name) const
{
    // A value just written may not be on disk yet.
    const auto it = m_written.constFind(name);
    if (it != m_written.constEnd()
            && QDateTime::currentMSecsSinceEpoch() - it->when < kSaveDelayMs)
        return it->percent;

    const QByteArray wanted = kPrefix + name.toUtf8();
    bool found = false;
    int pct = -1;
    const bool readable = forEachRecord(
        [&](const QByteArray &key, const QByteArray &data) {
            if (found || key != wanted)
                return;
            found = true;
            pct = entryPercent(data);
        });
    if (readable && !found)
        return 100; // never recorded: the system default applies
    return pct;
}

void MicGain::apply(int percent)
{
    if (percent < 10 || percent > 1000 || m_busy)
        return;
    m_busy = true;
    m_error.clear();
    emit changed();

    const QString name = m_target;
    std::thread([this, name, percent]() {
        QString err;
        const int pct = writeVolume(name.toUtf8(), percent, &err);
        if (pct >= 0)
            emit workerWrote(name, pct);
        emit workerDone(err);
    }).detach();
}

void MicGain::resetAll()
{
    if (m_busy)
        return;
    const QStringList names = scanTargets();
    m_busy = true;
    m_error.clear();
    m_resetDone = 0;
    m_resetTotal = names.size();
    emit changed();

    std::thread([this, names]() {
        // Keep going past single failures; report how many there were.
        int failed = 0;
        for (int i = 0; i < names.size(); ++i) {
            QString err;
            const int pct = writeVolume(names.at(i).toUtf8(), 100, &err);
            if (pct < 0)
                ++failed;
            else
                emit workerWrote(names.at(i), pct);
            emit workerProgress(i + 1);
        }
        QString err;
        if (failed > 0)
            err = QStringLiteral("Reset failed for %1 of %2 entries")
                      .arg(failed).arg(names.size());
        emit workerDone(err);
    }).detach();
}

void MicGain::onWorkerProgress(int done)
{
    m_resetDone = done;
    emit changed();
}

void MicGain::onWorkerWrote(const QString &name, int percent)
{
    m_written.insert(name, {percent, QDateTime::currentMSecsSinceEpoch()});
}

void MicGain::onWorkerDone(const QString &error)
{
    m_busy = false;
    m_resetDone = 0;
    m_resetTotal = 0;
    m_error = error;
    refresh(); // also emits changed()
}

QStringList MicGain::scanTargets() const
{
    const QByteArray prefix(kPrefix);
    QStringList result;
    forEachRecord([&](const QByteArray &key, const QByteArray &) {
        if (!key.startsWith(prefix))
            return;
        const QString name = QString::fromUtf8(key.mid(prefix.size())).trimmed();
        if (!name.isEmpty() && !result.contains(name))
            result << name;
    });
    result.sort(Qt::CaseInsensitive);
    return result;
}

namespace {
// "Advanced Camera" -> "advancedcamera": desktop Name= entries and stream
// application names usually agree on the words but not always on case or
// punctuation.
QString normalized(const QString &s)
{
    QString out;
    out.reserve(s.size());
    for (const QChar ch : s)
        if (ch.isLetterOrNumber())
            out += ch.toLower();
    return out;
}
} // namespace

void MicGain::ensureDesktopIndex() const
{
    if (m_iconIndexBuilt)
        return;
    m_iconIndexBuilt = true;

    QStringList sortedNames;
    QHash<QString, QString> iconByDisplayName;

    const QDir dir(QStringLiteral("/usr/share/applications"));
    const QStringList files = dir.entryList(
        QStringList() << QStringLiteral("*.desktop"), QDir::Files);
    for (const QString &fn : files) {
        QFile f(dir.filePath(fn));
        if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
            continue;
        QStringList names;
        QString icon;
        bool hidden = false;
        // Flat scan is enough: [Desktop Entry] is the only group that
        // carries Name=/Icon= in launcher files, localized Name[xx]=
        // variants included.
        while (!f.atEnd()) {
            const QString line = QString::fromUtf8(f.readLine()).trimmed();
            if (line.startsWith(QLatin1String("Name"))) {
                const int eq = line.indexOf(QLatin1Char('='));
                const QString key = line.left(eq);
                if (key == QLatin1String("Name")
                        || key.startsWith(QLatin1String("Name[")))
                    names << line.mid(eq + 1).trimmed();
            } else if (line.startsWith(QLatin1String("Icon="))) {
                icon = line.mid(5).trimmed();
            } else if (line == QLatin1String("NoDisplay=true")
                       || line == QLatin1String("Hidden=true")) {
                hidden = true;
            }
        }
        if (icon.isEmpty() || names.isEmpty())
            continue;
        for (const QString &n : names) {
            const QString key = normalized(n);
            if (!key.isEmpty() && !m_iconIndex.contains(key))
                m_iconIndex.insert(key, icon);
        }
        // The picker shows launcher-visible apps only, under their plain
        // (first) Name.
        const QString display = names.first();
        if (!hidden && !iconByDisplayName.contains(display)) {
            iconByDisplayName.insert(display, icon);
            sortedNames << display;
        }
    }

    sortedNames.sort(Qt::CaseInsensitive);
    for (const QString &n : sortedNames) {
        QVariantMap app;
        app.insert(QStringLiteral("name"), n);
        app.insert(QStringLiteral("icon"), iconByDisplayName.value(n));
        m_installedApps << app;
    }
}

QString MicGain::iconFor(const QString &appName) const
{
    ensureDesktopIndex();
    return m_iconIndex.value(normalized(appName));
}

QVariantList MicGain::installedApps() const
{
    ensureDesktopIndex();
    return m_installedApps;
}

// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef MVHEVCBRIDGE_H
#define MVHEVCBRIDGE_H

#include <QAtomicInt>
#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QHash>
#include <QHostAddress>
#include <QObject>
#include <QMutex>
#include <QMutexLocker>
#include <QProcess>
#include <QQueue>
#include <QRandomGenerator>
#include <QSet>
#include <QTcpServer>
#include <QThread>
#include <QStandardPaths>
#include <QString>
#include <QStringList>
#include <QWaitCondition>
#include <functional>
#include <memory>
#ifdef Q_OS_WIN
#include <windows.h>
#endif

// The 3D bridges move their video between FFmpeg and mpv over Windows named
// pipes, so both helpers are Windows only.
#ifdef Q_OS_WIN
class WinNamedPipeFeeder : public QThread {
public:
    WinNamedPipeFeeder() = default;
    ~WinNamedPipeFeeder() override { closePipe(); }

    void setQueueCap(int bytes) { queueCapBytes = qMax(1, bytes); }

    bool create(const QString &name, int bufferBytes = 4 * 1024 * 1024) {
        closePipe();
        pipeName = name;
        const std::wstring wname = name.toStdWString();
        handle = CreateNamedPipeW(
            wname.c_str(),
            PIPE_ACCESS_OUTBOUND,
            PIPE_TYPE_BYTE | PIPE_WAIT,
            1,
            static_cast<DWORD>(bufferBytes),
            static_cast<DWORD>(bufferBytes),
            0,
            nullptr);
        if (handle == INVALID_HANDLE_VALUE) return false;

        stopping.storeRelaxed(0);
        eof.storeRelaxed(0);
        start();
        return true;
    }

    QString name() const { return pipeName; }

    void push(const QByteArray &data) {
        if (data.isEmpty() || stopping.loadRelaxed() || handle == INVALID_HANDLE_VALUE) return;
        QMutexLocker lk(&mtx);
        while (!stopping.loadRelaxed() && queueBytes > queueCapBytes) {
            spaceCv.wait(&mtx, 50);
        }
        if (stopping.loadRelaxed()) return;
        queue.enqueue(data);
        queueBytes += data.size();
        cv.wakeOne();
    }

    void finishInput() {
        eof.storeRelaxed(1);
        cv.wakeOne();
    }

    void closePipe() {
        stopping.storeRelaxed(1);
        eof.storeRelaxed(1);
        cv.wakeAll();
        spaceCv.wakeAll();
        if (handle != INVALID_HANDLE_VALUE) {
            const std::wstring wname = pipeName.toStdWString();
            HANDLE dummy = CreateFileW(wname.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            if (dummy != INVALID_HANDLE_VALUE) CloseHandle(dummy);
        }
        if (isRunning()) {
            wait(1500);
        }
        if (handle != INVALID_HANDLE_VALUE) {
            DisconnectNamedPipe(handle);
            CloseHandle(handle);
            handle = INVALID_HANDLE_VALUE;
        }
        QMutexLocker lk(&mtx);
        queue.clear();
        queueBytes = 0;
    }

protected:
    void run() override {
        if (!ConnectNamedPipe(handle, nullptr)) {
            if (GetLastError() != ERROR_PIPE_CONNECTED) return;
        }
        while (!stopping.loadRelaxed()) {
            QByteArray chunk;
            {
                QMutexLocker lk(&mtx);
                while (!stopping.loadRelaxed() && !eof.loadRelaxed() && queue.isEmpty()) {
                    cv.wait(&mtx, 100);
                }
                if (stopping.loadRelaxed()) break;
                if (queue.isEmpty()) {
                    if (eof.loadRelaxed()) break;
                    continue;
                }
                chunk = queue.dequeue();
                queueBytes -= chunk.size();
                spaceCv.wakeOne();
            }
            const char *ptr = chunk.constData();
            int remaining = chunk.size();
            while (remaining > 0 && !stopping.loadRelaxed()) {
                DWORD written = 0;
                if (!WriteFile(handle, ptr, static_cast<DWORD>(remaining), &written, nullptr) || written == 0) {
                    stopping.storeRelaxed(1);
                    spaceCv.wakeAll();
                    break;
                }
                ptr += written;
                remaining -= static_cast<int>(written);
            }
        }
        FlushFileBuffers(handle);
    }

private:
    QString pipeName;
    HANDLE handle = INVALID_HANDLE_VALUE;
    QMutex mtx;
    QWaitCondition cv;
    QWaitCondition spaceCv;
    QQueue<QByteArray> queue;
    qint64 queueBytes = 0;
    QAtomicInt stopping{0};
    QAtomicInt eof{0};
    int queueCapBytes = 32 * 1024 * 1024;
};

// Links a writer and a reader that cannot share one named pipe, because a
// named pipe only ever serves one client. FFmpeg writes to the inbound end and
// mpv opens the outbound end; this thread carries the bytes between them off
// the GUI thread.
class WinNamedPipeRelay : public QThread {
public:
    WinNamedPipeRelay() = default;
    ~WinNamedPipeRelay() override { stopRelay(); }

    // Name mpv should open, which is the outbound end of the pair.
    QString readerName() const { return writeName; }

    bool startRelay(const QString &fromWriter, const QString &toReader, int bufferBytes) {
        stopRelay();
        readName = fromWriter;
        writeName = toReader;
        readHandle = createEndpoint(fromWriter, PIPE_ACCESS_INBOUND, bufferBytes);
        if (readHandle == INVALID_HANDLE_VALUE) return false;
        writeHandle = createEndpoint(toReader, PIPE_ACCESS_OUTBOUND, bufferBytes);
        if (writeHandle == INVALID_HANDLE_VALUE) {
            CloseHandle(readHandle);
            readHandle = INVALID_HANDLE_VALUE;
            return false;
        }
        stopping.storeRelaxed(0);
        QThread::start();
        return true;
    }

    void stopRelay() {
        stopping.storeRelaxed(1);
        if (isRunning()) wait(2000);
        closeEndpoint(readHandle);
        closeEndpoint(writeHandle);
    }

protected:
    void run() override {
        if (!waitClient(writeHandle) || !waitClient(readHandle)) return;
        QByteArray buffer(2 * 1024 * 1024, '\0');
        while (!stopping.loadRelaxed()) {
            DWORD read = 0;
            if (!ReadFile(readHandle, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr) || read == 0) break;
            const char *ptr = buffer.constData();
            DWORD remaining = read;
            while (remaining > 0 && !stopping.loadRelaxed()) {
                DWORD written = 0;
                if (!WriteFile(writeHandle, ptr, remaining, &written, nullptr) || written == 0) {
                    stopping.storeRelaxed(1);
                    break;
                }
                ptr += written;
                remaining -= written;
            }
        }
        FlushFileBuffers(writeHandle);
    }

private:
    HANDLE createEndpoint(const QString &name, DWORD access, int bufferBytes) {
        const std::wstring wname = name.toStdWString();
        return CreateNamedPipeW(wname.c_str(), access, PIPE_TYPE_BYTE | PIPE_WAIT, 1,
                                static_cast<DWORD>(bufferBytes), static_cast<DWORD>(bufferBytes),
                                0, nullptr);
    }

    bool waitClient(HANDLE handle) {
        if (handle == INVALID_HANDLE_VALUE) return false;
        if (ConnectNamedPipe(handle, nullptr)) return true;
        return GetLastError() == ERROR_PIPE_CONNECTED;
    }

    void closeEndpoint(HANDLE &handle) {
        if (handle != INVALID_HANDLE_VALUE) {
            DisconnectNamedPipe(handle);
            CloseHandle(handle);
            handle = INVALID_HANDLE_VALUE;
        }
    }

    QString readName;
    QString writeName;
    HANDLE readHandle = INVALID_HANDLE_VALUE;
    HANDLE writeHandle = INVALID_HANDLE_VALUE;
    QAtomicInt stopping{0};
};
#endif // Q_OS_WIN

// How a bridge hands its decoded output to mpv, and how that stream is
// compressed on the way there.
//
// A Windows named pipe serves one client, so FFmpeg and mpv cannot share an
// endpoint and SMPlayer's relay thread has to carry every byte. Loopback TCP
// lets FFmpeg and mpv talk to each other with SMPlayer out of the path.
// Neither transport can keep up with uncompressed yuv420p at frame-packed
// sizes (1920x2160 at 24 fps is about 149 MB/s, and 4K MV-HEVC is four times
// that), which is what the encoders below exist for.
struct BridgeOutputSettings {
    enum Transport { TransportAuto = 0, TransportNamedPipes = 1, TransportTcp = 2 };
    enum Codec { CodecAuto = 0, CodecRaw = 1, CodecH264 = 2, CodecHevc = 3 };

    int transport = TransportAuto;
    int codec = CodecAuto;
};

// Which video encoders the configured FFmpeg build lists. Support varies from
// build to build, so ask each executable once and reuse the answer.
inline QSet<QString> bridgeAvailableEncoders(const QString &ffmpeg) {
    static QHash<QString, QSet<QString>> cache;
    if (cache.contains(ffmpeg)) return cache.value(ffmpeg);

    QSet<QString> names;
    QProcess probe;
    probe.start(ffmpeg, QStringList{"-hide_banner", "-loglevel", "error", "-encoders"});
    if (probe.waitForFinished(5000) && probe.exitCode() == 0) {
        const QString listing = QString::fromUtf8(probe.readAllStandardOutput());
        for (const QString &line : listing.split('\n')) {
            const QStringList parts = line.split(' ', Qt::SkipEmptyParts);
            if (parts.size() >= 2 && parts[0].size() == 6 && parts[0].startsWith('V')) {
                names.insert(parts[1]);
            }
        }
    }
    cache.insert(ffmpeg, names);
    return names;
}

// Encoder arguments for one of the names bridgeAvailableEncoders can report.
// Anything unrecognised comes back as uncompressed rawvideo.
inline QStringList bridgeEncoderArgsFor(const QString &name) {
    if (name == QLatin1String("h264_qsv")) {
        return QStringList{"-c:v", name, "-preset", "veryfast",
                           "-global_quality", "24", "-look_ahead", "0"};
    }
    if (name == QLatin1String("hevc_nvenc")) {
        return QStringList{"-c:v", name, "-preset", "fast", "-tune", "ll",
                           "-rc", "cqp", "-qp_i", "20", "-qp_p", "20"};
    }
    if (name == QLatin1String("libx264")) {
        return QStringList{"-c:v", name, "-preset", "ultrafast", "-tune", "zerolatency",
                           "-crf", "18", "-pix_fmt", "yuv420p",
                           "-g", "30", "-keyint_min", "30", "-sc_threshold", "0"};
    }
    if (name == QLatin1String("libx265")) {
        return QStringList{"-c:v", name, "-preset", "ultrafast", "-crf", "22",
                           "-pix_fmt", "yuv420p", "-x265-params", "keyint=30:min-keyint=30"};
    }
    return QStringList{"-c:v", "rawvideo", "-pix_fmt", "yuv420p"};
}

struct BridgeEncoderChoice {
    QString name;
    QStringList args;
};

// Whether FFmpeg can drive these arguments end to end over a tenth of a second
// of test frames. Listing an encoder is not proof: QSV is compiled into many
// FFmpeg builds whose host has no MediaSDK runtime, and that failure only
// surfaces once the encoder is asked to start.
inline bool bridgeEncoderRuns(const QString &ffmpeg, const QStringList &encodeArgs) {
    QProcess test;
    QStringList args{"-hide_banner", "-loglevel", "error", "-nostdin",
                     "-f", "lavfi", "-i", "color=c=black:s=256x256:r=24:d=0.1"};
    args << encodeArgs << "-f" << "null" << "-";
    test.start(ffmpeg, args);
    return test.waitForFinished(4000) && test.exitCode() == 0;
}

// Encoder for the bridge output, in the order each Codec prefers. QSV and
// NVENC leave the CPU free for FRIMDecode64 and the multiview decode, while
// x264 and x265 are the portable fallbacks. Uncompressed rawvideo remains when
// nothing encoded is usable, and is what CodecRaw asks for directly. The first
// attempt for a given FFmpeg build runs a test encode per candidate and the
// answer is then reused, which keeps seeks from paying for it again.
inline BridgeEncoderChoice bridgeChooseEncoder(const QString &ffmpeg, int codec) {
    static QHash<QString, BridgeEncoderChoice> cache;
    const QString key = ffmpeg + QStringLiteral("|") + QString::number(codec);
    if (cache.contains(key)) return cache.value(key);

    BridgeEncoderChoice choice{QStringLiteral("raw"), bridgeEncoderArgsFor(QString())};
    if (codec != BridgeOutputSettings::CodecRaw) {
        const QSet<QString> available = bridgeAvailableEncoders(ffmpeg);
        QStringList candidates;
        if (codec == BridgeOutputSettings::CodecHevc) {
            candidates = QStringList{QStringLiteral("hevc_nvenc"), QStringLiteral("libx265")};
        } else if (codec == BridgeOutputSettings::CodecH264) {
            candidates = QStringList{QStringLiteral("h264_qsv"), QStringLiteral("libx264")};
        } else {
            candidates = QStringList{QStringLiteral("h264_qsv"), QStringLiteral("hevc_nvenc"),
                                     QStringLiteral("libx264")};
        }
        // A rawvideo control run tells a build with no lavfi test source apart
        // from a host where the encoders genuinely cannot start.
        const bool canSelfTest = bridgeEncoderRuns(ffmpeg, choice.args);
        for (const QString &name : candidates) {
            if (!available.contains(name)) continue;
            const QStringList args = bridgeEncoderArgsFor(name);
            if (!canSelfTest || bridgeEncoderRuns(ffmpeg, args)) {
                choice.name = name;
                choice.args = args;
                break;
            }
        }
    }

    cache.insert(key, choice);
    return choice;
}

// FFmpeg binds its loopback listener only after it has opened and analysed the
// input, and mpv gives up on the first refused connection. Trying to bind the
// same port tells us whether that listener exists yet, without consuming the
// single pending connection that mpv needs.
inline bool bridgeWaitForTcpListener(quint16 port, const QProcess *proc, int timeoutMs) {
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        if (proc && proc->state() == QProcess::NotRunning) return false;
        QTcpServer probe;
        if (!probe.listen(QHostAddress::LocalHost, port)) return true;
        probe.close();
        QThread::msleep(50);
    }
    return false;
}

struct MvHevcProbe {
    bool isSpatial = false;
    int leftView = 0;
    int rightView = 1;
    bool hasSubtitles = false;
    double durationSec = 0.0;
    QString summary;
};

class MvHevcBridge {
public:
    MvHevcBridge() = default;
    ~MvHevcBridge() { stop(); }

    static QString findExecutable(const QString &configuredPath, const QString &name) {
        const QString trimmed = configuredPath.trimmed();
        if (!trimmed.isEmpty() && QFileInfo::exists(trimmed) && QFileInfo(trimmed).isFile()) {
            return QFileInfo(trimmed).absoluteFilePath();
        }
        const QString ext =
#ifdef Q_OS_WIN
            QStringLiteral(".exe");
#else
            QString();
#endif
        const QString baseName = name.endsWith(ext, Qt::CaseInsensitive) ? name : (name + ext);
        const QString appDir = QCoreApplication::applicationDirPath();
        for (const QString &dir : QStringList{appDir, appDir + "/ffmpeg", appDir + "/bin"}) {
            const QString candidate = QDir(dir).filePath(baseName);
            if (QFileInfo::exists(candidate)) return candidate;
        }
        return QStandardPaths::findExecutable(name);
    }

    static bool isCandidateFile(const QString &filePath) {
        const QFileInfo fi(filePath);
        if (!fi.exists() || !fi.isFile()) return false;
        const QString ext = fi.suffix().toLower();
        return ext == "mp4" || ext == "mov" || ext == "m4v" || ext == "mkv";
    }

    static MvHevcProbe probe(const QString &filePath, const QString &configuredFfmpeg) {
        MvHevcProbe res;
        if (!isCandidateFile(filePath)) return res;

        const QString ffprobe = findExecutable(configuredFfmpeg, "ffprobe");
        if (ffprobe.isEmpty()) return res;

        QProcess p;
        p.start(ffprobe, QStringList{
            "-v", "error",
            "-show_entries", "stream=codec_type,codec_name:stream_side_data=:format=duration",
            "-of", "default=nw=1",
            filePath
        });
        if (!p.waitForFinished(4000) || p.exitCode() != 0) return res;

        const QString out = QString::fromUtf8(p.readAllStandardOutput());
        QStringList viewIds;
        QStringList viewPos;

        for (const QString &rawLine : out.split('\n')) {
            const QString line = rawLine.trimmed();
            if (line == "codec_type=subtitle") {
                res.hasSubtitles = true;
            } else if (line.startsWith("view_ids_available=")) {
                viewIds = line.mid(QStringLiteral("view_ids_available=").size()).split(',', Qt::SkipEmptyParts);
            } else if (line.startsWith("view_pos_available=")) {
                viewPos = line.mid(QStringLiteral("view_pos_available=").size()).split(',', Qt::SkipEmptyParts);
            } else if (line.startsWith("duration=") && res.durationSec <= 0.0) {
                bool ok = false;
                const double dur = line.mid(QStringLiteral("duration=").size()).trimmed().toDouble(&ok);
                if (ok && dur > 0.0) res.durationSec = dur;
            }
        }

        if (viewIds.size() >= 2) {
            res.isSpatial = true;
            res.leftView = viewIds[0].toInt();
            res.rightView = viewIds[1].toInt();
            if (viewPos.size() >= 2) {
                for (int i = 0; i < viewIds.size() && i < viewPos.size(); ++i) {
                    const QString pos = viewPos[i].trimmed().toLower();
                    if (pos == "1" || pos == "left") res.leftView = viewIds[i].toInt();
                    else if (pos == "2" || pos == "right") res.rightView = viewIds[i].toInt();
                }
            }
            res.summary = QString("Apple MV-HEVC Spatial (L=%1, R=%2 -> Full-TAB)")
                .arg(res.leftView).arg(res.rightView);
        }
        return res;
    }

    bool start(const QString &sourceFile,
               const MvHevcProbe &info,
               const QString &configuredFfmpeg,
               bool burnStereoPgs = true,
               int pgsDepthPx = 8,
               bool swapEyes = false,
               QString *errorOut = nullptr,
               std::function<void(const QString &)> onBridgeNote = nullptr,
               double startSec = 0.0,
               const BridgeOutputSettings &output = BridgeOutputSettings()) {
        stop();

        const QString ffmpeg = findExecutable(configuredFfmpeg, "ffmpeg");
        if (ffmpeg.isEmpty()) {
            if (errorOut) *errorOut = QStringLiteral("FFmpeg executable not found (required for MV-HEVC 3D bridge).");
            return false;
        }

        const quint32 pipeId = QRandomGenerator::global()->generate();
        // Named pipes are the Windows default because SMPlayer creates both
        // endpoints before anything launches, so neither FFmpeg nor mpv can
        // lose a startup race. Loopback TCP takes SMPlayer's relay thread out
        // of the byte path, and is the only choice off Windows.
        bool useTcp = true;
        QString transportName = QStringLiteral("tcp");
#ifdef Q_OS_WIN
        useTcp = (output.transport == BridgeOutputSettings::TransportTcp);
        transportName = useTcp ? QStringLiteral("tcp") : QStringLiteral("pipes");
#endif

        QString outTarget;
        quint16 tcpPort = 0;
        if (useTcp) {
            tcpPort = static_cast<quint16>(10000 + (pipeId % 50000));
            outTarget = QString("tcp://127.0.0.1:%1?listen=1").arg(tcpPort);
            activeUrl = QString("tcp://127.0.0.1:%1").arg(tcpPort);
        }
#ifdef Q_OS_WIN
        else {
            const QString inPipe = QString("\\\\.\\pipe\\smplayer_mvhevc_in_%1").arg(pipeId);
            const QString outPipe = QString("\\\\.\\pipe\\smplayer_mvhevc_out_%1").arg(pipeId);
            if (!outRelay.startRelay(inPipe, outPipe, 8 * 1024 * 1024)) {
                if (errorOut) *errorOut = QStringLiteral("Failed to create the named pipes for the MV-HEVC bridge.");
                return false;
            }
            outTarget = inPipe;
            activeUrl = outRelay.readerName();
        }
#endif

        const bool overlayPgs = (burnStereoPgs && info.hasSubtitles);
        const int halfShift = (swapEyes ? -pgsDepthPx : pgsDepthPx) / 2;

        QString filter;
        if (overlayPgs) {
            filter = QString(
                "[0:s:0]split=2[subL][subR];"
                "[0:v:view:%1][subL]overlay=x=%3:y=0:shortest=0[L];"
                "[0:v:view:%2][subR]overlay=x=%4:y=0:shortest=0[R];"
                "[L][R]vstack=inputs=2[v]")
                .arg(info.leftView).arg(info.rightView)
                .arg(halfShift).arg(-halfShift);
        } else {
            filter = QString("[0:v:view:%1][0:v:view:%2]vstack=inputs=2[v]")
                .arg(info.leftView).arg(info.rightView);
        }

        QStringList args;
        args << "-hide_banner" << "-loglevel" << "error" << "-nostdin";
        if (startSec > 0.0) {
            args << "-ss" << QString::number(startSec, 'f', 3);
        }
        const BridgeEncoderChoice encoder = bridgeChooseEncoder(ffmpeg, output.codec);

        args << "-i" << sourceFile
             << "-filter_complex" << filter
             << "-map" << "[v]"
             << "-map" << "0:a:0?"
             << encoder.args
             << "-c:a" << "pcm_s16le"
             << "-f" << "nut"
             << "-y" << outTarget;

        auto proc = std::make_unique<QProcess>();
        stderrLog.clear();
        noteCallback = std::move(onBridgeNote);
        intentionalStop = false;

        QObject::connect(proc.get(), &QProcess::readyReadStandardError, [this, p = proc.get()]() {
            const QString chunk = QString::fromUtf8(p->readAllStandardError()).trimmed();
            if (!chunk.isEmpty()) {
                if (!stderrLog.isEmpty()) stderrLog += '\n';
                stderrLog += QString("[FFmpeg MV-HEVC] %1").arg(chunk);
                if (stderrLog.size() > 1200) stderrLog = stderrLog.right(1200);
                if (noteCallback && !intentionalStop) noteCallback(stderrLog);
            }
        });
        QObject::connect(proc.get(), QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
                         [this, p = proc.get()](int exitCode, QProcess::ExitStatus status) {
            if (intentionalStop) return;
            const QString tail = QString::fromUtf8(p->readAllStandardError()).trimmed();
            if (!tail.isEmpty()) {
                if (!stderrLog.isEmpty()) stderrLog += '\n';
                stderrLog += QString("[FFmpeg MV-HEVC] %1").arg(tail);
            }
            if ((exitCode != 0 || status != QProcess::NormalExit) && noteCallback) {
                const QString msg = stderrLog.isEmpty()
                    ? QString("FFmpeg MV-HEVC exited early (code %1)").arg(exitCode)
                    : QString("FFmpeg MV-HEVC exited (%1): %2").arg(exitCode).arg(stderrLog);
                noteCallback(msg);
            }
        });

        proc->start(ffmpeg, args);
        if (!proc->waitForStarted(3000)) {
            if (errorOut) *errorOut = QString("Failed to launch FFmpeg MV-HEVC bridge: %1").arg(proc->errorString());
            stop();
            return false;
        }

        if (tcpPort && !bridgeWaitForTcpListener(tcpPort, proc.get(), 12000)) {
            if (errorOut) *errorOut = QStringLiteral("FFmpeg never opened its loopback port for the MV-HEVC bridge.");
            stop();
            return false;
        }

        activeProc = std::move(proc);
        activeSummary = info.summary;
        if (overlayPgs) activeSummary += QStringLiteral(" + 3D PGS subs");
        activeSummary += QString(" (%1/%2)").arg(transportName, encoder.name);
        activeProbe = info;
        activeSource = sourceFile;
        activeSeekOffsetSec = startSec;
        return true;
    }

    void stop() {
        intentionalStop = true;
        if (activeProc) {
            if (activeProc->state() != QProcess::NotRunning) {
                activeProc->terminate();
                if (!activeProc->waitForFinished(700)) {
                    activeProc->kill();
                    activeProc->waitForFinished(500);
                }
            }
            activeProc.reset();
        }
#ifdef Q_OS_WIN
        outRelay.stopRelay();
#endif
        activeUrl.clear();
        activeSummary.clear();
        activeProbe = MvHevcProbe();
        activeSource.clear();
        activeSeekOffsetSec = 0.0;
    }

    bool isActive() const { return !activeUrl.isEmpty(); }
    bool isActiveUrl(const QString &url) const { return !activeUrl.isEmpty() && url == activeUrl; }
    QString url() const { return activeUrl; }
    QString summary() const { return activeSummary; }
    double durationSec() const { return activeProbe.durationSec; }
    double seekOffsetSec() const { return activeSeekOffsetSec; }
    const MvHevcProbe &probeInfo() const { return activeProbe; }
    QString sourceFile() const { return activeSource; }

private:
    std::unique_ptr<QProcess> activeProc;
#ifdef Q_OS_WIN
    WinNamedPipeRelay outRelay;
#endif
    QString activeUrl;
    QString activeSummary;
    MvHevcProbe activeProbe;
    QString activeSource;
    double activeSeekOffsetSec = 0.0;
    QString stderrLog;
    std::function<void(const QString &)> noteCallback;
    bool intentionalStop = false;
};

#endif

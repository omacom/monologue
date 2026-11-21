#include "mediautils.h"
#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QProcess>
#include <QJsonDocument>
#include <QJsonArray>
#include <cmath>
#include <cstring>
#include <limits>
#include <cstdio>
#include <sys/stat.h>
#include <algorithm>
#include <type_traits>
#include <QAbstractVideoBuffer>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <linux/videodev2.h>

namespace {
class FrameBuffer : public QAbstractVideoBuffer {
public:
    FrameBuffer(const QVideoFrame &source, const QVideoFrameFormat &format) : m_source(source), m_format(format) {}
    ~FrameBuffer() override { unmap(); }
    QVideoFrameFormat format() const override { return m_format; }
    MapData map(QVideoFrame::MapMode mode) override {
        MapData result;
        if(!m_source.map(mode)) return result;
        m_mapped=true;
        result.planeCount=m_source.planeCount();
        for(int i=0;i<result.planeCount;++i) {
            result.data[i]=m_source.bits(i);
            result.bytesPerLine[i]=m_source.bytesPerLine(i);
            result.dataSize[i]=m_source.mappedBytes(i);
        }
        return result;
    }
    void unmap() override { if(m_mapped) { m_source.unmap(); m_mapped=false; } }
private:
    QVideoFrame m_source;
    QVideoFrameFormat m_format;
    bool m_mapped=false;
};
}

QVideoFrame media::withFormat(const QVideoFrame &source, const QVideoFrameFormat &format) {
    QVideoFrame frame(std::make_unique<FrameBuffer>(source, format));
    frame.setStartTime(source.startTime());
    frame.setEndTime(source.endTime());
    return frame;
}
QVideoFrameFormat::ColorSpace media::colorSpace(int v4l2Colorspace, int v4l2Encoding) {
    if (v4l2Encoding == V4L2_YCBCR_ENC_DEFAULT) v4l2Encoding = V4L2_MAP_YCBCR_ENC_DEFAULT(v4l2Colorspace);
    switch (v4l2Encoding) {
    case V4L2_YCBCR_ENC_601: case V4L2_YCBCR_ENC_XV601: return QVideoFrameFormat::ColorSpace_BT601;
    case V4L2_YCBCR_ENC_709: case V4L2_YCBCR_ENC_XV709: return QVideoFrameFormat::ColorSpace_BT709;
    case V4L2_YCBCR_ENC_BT2020: case V4L2_YCBCR_ENC_BT2020_CONST_LUM: return QVideoFrameFormat::ColorSpace_BT2020;
    default: return QVideoFrameFormat::ColorSpace_Undefined;
    }
}
QVideoFrameFormat::ColorSpace media::cameraColorSpace(const QByteArray &device) {
    const int fd = ::open(device.constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return QVideoFrameFormat::ColorSpace_Undefined;
    v4l2_format format{};
    format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    const bool ok = ::ioctl(fd, VIDIOC_G_FMT, &format) == 0;
    ::close(fd);
    return ok ? colorSpace(format.fmt.pix.colorspace, format.fmt.pix.ycbcr_enc) : QVideoFrameFormat::ColorSpace_Undefined;
}

QString media::chooseSource(const QStringList &connected, const QString &preferred, const QString &remembered) {
    if (connected.isEmpty() || connected.contains(remembered)) return remembered;
    return connected.contains(preferred) ? preferred : connected.first();
}
bool media::completeJpeg(const uchar *data, qsizetype size) {
    if (size < 4 || data[0] != 0xFF || data[1] != 0xD8) return false;
    // Some cameras pad the buffer past EOI, so look for it near the end rather than at it.
    // Up to 64 bytes of padding: EOI may start 66 bytes before the end.
    for (qsizetype i = size - 2; i >= std::max<qsizetype>(2, size - 66); --i)
        if (data[i] == 0xFF && data[i + 1] == 0xD9) return true;
    return false;
}
bool media::completeFrame(const QVideoFrame &frame) {
    if (frame.pixelFormat() != QVideoFrameFormat::Format_Jpeg) return true;
    QVideoFrame mapped(frame);
    if (!mapped.map(QVideoFrame::ReadOnly)) return false;
    const bool complete = completeJpeg(mapped.bits(0), mapped.mappedBytes(0));
    mapped.unmap();
    return complete;
}
void media::useFfmpeg() {
    qputenv("QT_MEDIA_BACKEND", "ffmpeg");
    // Loading the backend tries every hardware API before returning, about two
    // seconds before the window can show, Vulkan alone most of one. Recording
    // only needs the APIs behind NVENC (CUDA) and Intel and AMD's encoders (VA-API).
    for (const char *variable : {"QT_FFMPEG_ENCODING_HW_DEVICE_TYPES", "QT_FFMPEG_DECODING_HW_DEVICE_TYPES"})
        if (!qEnvironmentVariableIsSet(variable)) qputenv(variable, "cuda,vaapi");
}
double media::targetFps(double minimum, double maximum) { return std::clamp(30.0, minimum, maximum); }
int media::bestFormat(const QList<Format> &formats) {
    auto usable = [](const Format &f) {
        return !f.size.isEmpty() && f.maxFps > 0 && f.minFps <= f.maxFps;
    };
    // 15 fps is the slowest rate this ranking still treats as video: a 4K mode
    // at 15 beats 1080p at 30. Anything slower is a still size, and a webcam can
    // list one of those above the mode it can actually stream.
    bool videoRate = false;
    for (const auto &f : formats)
        if (usable(f) && f.maxFps >= 15) { videoRate = true; break; }
    int best = -1;
    for (int i = 0; i < formats.size(); ++i) {
        const auto &f = formats[i];
        if (!usable(f) || (videoRate && f.maxFps < 15)) continue;
        if (best < 0) { best = i; continue; }
        const auto &b = formats[best];
        const qint64 area = qint64(f.size.width()) * f.size.height();
        const qint64 bestArea = qint64(b.size.width()) * b.size.height();
        const double rate = targetFps(f.minFps, f.maxFps), bestRate = targetFps(b.minFps, b.maxFps);
        if (area > bestArea || (area == bestArea &&
            (std::abs(rate - 30) < std::abs(bestRate - 30) ||
             (std::abs(rate - 30) == std::abs(bestRate - 30) &&
              (rate < bestRate || (rate == bestRate && f.maxFps < b.maxFps)))))) best = i;
    }
    return best;
}
QCameraFormat media::bestCameraFormat(const QCameraDevice &device) {
    const auto formats = device.videoFormats();
    QList<Format> choices;
    for (const auto &f : formats) choices.append({f.resolution(), f.minFrameRate(), f.maxFrameRate(), int(f.pixelFormat())});
    const int index = bestFormat(choices);
    return index < 0 ? QCameraFormat() : formats[index];
}
double media::peak(const QByteArray &data, const QAudioFormat &format) {
    const int bytes = format.bytesPerSample();
    if (!bytes) return 0;
    const char *raw = data.constData();
    const qsizetype count = data.size() / bytes;
    double result = 0;
    switch (format.sampleFormat()) {
    case QAudioFormat::UInt8:
        for (qsizetype i = 0; i < count; ++i)
            result = std::max(result, std::abs(int(quint8(raw[i])) - 128) / 128.0);
        break;
    case QAudioFormat::Int16:
        for (qsizetype i = 0; i < count; ++i) {
            qint16 v; std::memcpy(&v, raw + i * 2, 2);
            result = std::max(result, std::abs(double(v)) / 32768.0);
        }
        break;
    case QAudioFormat::Int32:
        for (qsizetype i = 0; i < count; ++i) {
            qint32 v; std::memcpy(&v, raw + i * 4, 4);
            result = std::max(result, std::abs(double(v)) / 2147483648.0);
        }
        break;
    case QAudioFormat::Float:
        for (qsizetype i = 0; i < count; ++i) {
            float v; std::memcpy(&v, raw + i * 4, 4);
            if (std::isfinite(v)) result = std::max(result, std::abs(double(v)));
        }
        break;
    default:
        break;
    }
    return std::min(result, 1.0);
}
namespace {
template<typename T> QByteArray stretchedAs(const QByteArray &data, int channels, qsizetype frames) {
    const auto *in = reinterpret_cast<const T*>(data.constData());
    const qsizetype count = data.size() / qsizetype(sizeof(T)) / channels;
    if (count < 2 || frames < 2) return data;
    QByteArray result(frames * channels * qsizetype(sizeof(T)), Qt::Uninitialized);
    auto *out = reinterpret_cast<T*>(result.data());
    const auto at = [&](qsizetype frame, int channel) {
        return double(in[std::clamp(frame, qsizetype(0), count - 1) * channels + channel]);
    };
    const double step = double(count - 1) / double(frames - 1);
    for (qsizetype j = 0; j < frames; ++j) {
        const qsizetype i = std::min(qsizetype(j * step), count - 2);
        const double t = j * step - double(i);
        for (int c = 0; c < channels; ++c) {
            const double p0 = at(i - 1, c), p1 = at(i, c), p2 = at(i + 1, c), p3 = at(i + 2, c);
            const double v = p1 + 0.5 * t * (p2 - p0 + t * (2 * p0 - 5 * p1 + 4 * p2 - p3 + t * (3 * (p1 - p2) + p3 - p0)));
            if constexpr (std::is_floating_point_v<T>) out[j * channels + c] = T(v);
            else out[j * channels + c] = T(std::clamp(std::round(v), double(std::numeric_limits<T>::min()), double(std::numeric_limits<T>::max())));
        }
    }
    return result;
}
}
QByteArray media::stretched(const QByteArray &data, const QAudioFormat &format, qsizetype frames) {
    switch (format.sampleFormat()) {
    case QAudioFormat::UInt8: return stretchedAs<quint8>(data, format.channelCount(), frames);
    case QAudioFormat::Int16: return stretchedAs<qint16>(data, format.channelCount(), frames);
    case QAudioFormat::Int32: return stretchedAs<qint32>(data, format.channelCount(), frames);
    case QAudioFormat::Float: return stretchedAs<float>(data, format.channelCount(), frames);
    default: return data;
    }
}
QString media::copyAtomically(const QString &source, const QString &destination) {
    const auto canonicalSource = QFileInfo(source).canonicalFilePath();
    if (!canonicalSource.isEmpty() && canonicalSource == QFileInfo(destination).canonicalFilePath())
        return QCoreApplication::translate("media", "Choose a destination outside the retained recording itself.");
    QFile input(source);
    if (!input.open(QIODevice::ReadOnly)) return input.errorString();
    QSaveFile output(destination);
    output.setDirectWriteFallback(false);
    if (!output.open(QIODevice::WriteOnly)) return output.errorString();
    while (!input.atEnd()) {
        const auto block = input.read(1024 * 1024);
        if (block.isEmpty() && input.error() != QFile::NoError) return input.errorString();
        if (output.write(block) != block.size()) return output.errorString();
    }
    if (!output.commit()) return output.errorString();
    return {};
}
namespace {
// umask() can only be read by setting it, which races other threads, so ask the kernel.
mode_t currentUmask() {
    QFile status("/proc/self/status");
    if (status.open(QIODevice::ReadOnly))
        for (const auto &line : status.readAll().split('\n'))
            if (line.startsWith("Umask:")) return mode_t(line.mid(6).trimmed().toUInt(nullptr, 8));
    return 022;
}
}
QString media::moveIntoPlace(const QString &partial, const QString &destination) {
    // QTemporaryFile reserves partials as 0600. Give the result what QSaveFile
    // gives an unedited save: the replaced file's mode, or the umask's default.
    const auto from = QFile::encodeName(partial), to = QFile::encodeName(destination);
    struct stat existing;
    mode_t mode = 0666 & ~currentUmask();
    if (::stat(to.constData(), &existing) == 0) {
        mode = existing.st_mode & 0777;
        // Group bits mean nothing without the group; keep the file to its owner if it can't be had.
        if (::chown(from.constData(), uid_t(-1), existing.st_gid) != 0) mode &= 0700;
    }
    if (::chmod(from.constData(), mode) != 0 || std::rename(from.constData(), to.constData()) != 0)
        return QCoreApplication::translate("media", "Could not move the finished MP4 into place.");
    return {};
}
QString media::normalizeMp4(const QString &path, double fps) {
    // Qt 6.11 estimates packet duration from successive PTS, which is wrong for
    // reordered frames and for the last frame of a jittery webcam stream.
    // Remux (no re-encoding), preserving PTS/DTS but assigning one nominal frame
    // duration. Gaps between presentation timestamps still hold the last image.
    const auto temporary=path+".finalizing.mp4";
    QProcess process;
    process.start("ffmpeg", {"-nostdin", "-v", "error", "-y", "-i", path,
                            "-map", "0", "-c", "copy", "-bsf:v",
                            "setts=pts=PTS:dts=DTS:duration=1/("+QString::number(fps,'g',12)+"*TB)",
                            "-movflags", "+faststart", temporary});
    if(!process.waitForFinished(120000)) {
        process.kill(); process.waitForFinished();
        return QCoreApplication::translate("media", "Finalizing the recording timed out.");
    }
    if(process.exitStatus()!=QProcess::NormalExit || process.exitCode()!=0)
        return QCoreApplication::translate("media", "Could not finalize the MP4: %1").arg(QString::fromUtf8(process.readAllStandardError()).left(500));
    if(std::rename(QFile::encodeName(temporary).constData(),QFile::encodeName(path).constData())!=0)
        return QCoreApplication::translate("media", "Could not replace the finalized clip.");
    return {};
}
media::Probe media::probe(const QString &path) {
    Probe result;
    QProcess process;
    process.start("ffprobe", {"-v", "error", "-show_streams", "-show_format", "-of", "json", path});
    if (!process.waitForFinished(30000)) {
        process.kill(); process.waitForFinished();
        result.error = QCoreApplication::translate("media", "Could not inspect the clip with ffprobe."); return result;
    }
    const auto doc = QJsonDocument::fromJson(process.readAllStandardOutput()).object();
    for (const auto &entry : doc["streams"].toArray()) {
        const auto stream = entry.toObject();
        if (stream["codec_type"] == "video" && stream["codec_name"] == "h264")
            result.size = QSize(stream["width"].toInt(), stream["height"].toInt());
        if (stream["codec_type"] == "audio" && stream["codec_name"] == "aac") result.audio = true;
    }
    result.duration = doc["format"].toObject()["duration"].toString().toDouble();
    result.ok = process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0 &&
                !result.size.isEmpty() && result.duration > 0;
    if (!result.ok) result.error = QCoreApplication::translate("media", "The recording could not be finalized as a playable H.264 MP4.");
    return result;
}
QStringList media::exportArgs(const QString &source, const QString &destination, const QList<edit::Range> &kept, bool audio) {
    QStringList args{"-nostdin", "-v", "error", "-y", "-progress", "pipe:1", "-nostats"};
    QString graph;
    // One seeking input per kept range decodes only what survives the cut.
    for (int i = 0; i < kept.size(); ++i) {
        args << "-ss" << QString::number(kept[i].start, 'f', 3) << "-t" << QString::number(kept[i].length(), 'f', 3) << "-i" << source;
        graph += QString("[%1:v:0]").arg(i) + (audio ? QString("[%1:a:0]").arg(i) : QString());
    }
    graph += QString("concat=n=%1:v=1:a=%2[v]").arg(kept.size()).arg(audio ? 1 : 0) + (audio ? "[a]" : "");
    args << "-filter_complex" << graph << "-map" << "[v]";
    if (audio) args << "-map" << "[a]" << "-c:a" << "aac" << "-b:a" << "192k";
    args << "-c:v" << "libx264" << "-preset" << "veryfast" << "-crf" << "18" << "-pix_fmt" << "yuv420p"
         << "-movflags" << "+faststart" << "-f" << "mp4" << destination;
    return args;
}
namespace {
// The frame at time, or with before, the last frame in the before seconds up to it:
// decoded in order, then reversed to take the last.
QImage frameAt(const QString &path, double time, int height, double before, const std::atomic<bool> *cancel) {
    QStringList args{"-nostdin", "-loglevel", "error", "-ss", QString::number(std::max(time - before, 0.0), 'f', 3)};
    if (before > 0) args << "-t" << QString::number(std::min(before, time), 'f', 3);
    args << "-i" << path << "-frames:v" << "1" << "-vf" << QString("scale=-2:%1%2").arg(height).arg(before > 0 ? ",reverse" : "")
         << "-f" << "image2pipe" << "-vcodec" << "mjpeg" << "pipe:1";
    QProcess process;
    process.start("ffmpeg", args);
    // Poll, so a cancelled strip kills ffmpeg promptly instead of blocking on it.
    while (!process.waitForFinished(50)) {
        if (process.state() == QProcess::NotRunning) break;
        if (cancel && cancel->load(std::memory_order_relaxed)) { process.kill(); process.waitForFinished(); return {}; }
    }
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) return {};
    QImage image;
    image.loadFromData(process.readAllStandardOutput(), "JPEG");
    return image;
}
}
QImage media::thumbnail(const QString &path, double time, int height, const std::atomic<bool> *cancel) {
    QImage image = frameAt(path, time, height, 0, cancel);
    // Past the last frame, which the picture can end before the file does (audio
    // runs on, or the camera stalled), ffmpeg gives nothing: show the last frame
    // before then rather than a blank. A second back covers any ordinary frame
    // rate; 30 s, a picture that stopped well before the end. As Omacut does.
    for (double before : {1.0, 30.0}) {
        if (!image.isNull() || time <= 0 || (cancel && cancel->load(std::memory_order_relaxed))) break;
        image = frameAt(path, time, height, before, cancel);
    }
    return image;
}

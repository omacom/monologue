#pragma once
#include <QAudioFormat>
#include <QCameraDevice>
#include <QJsonObject>
#include <QString>
#include <QImage>
#include <QVideoFrame>
#include <atomic>
#include "edit.h"

namespace media {
struct Format { QSize size; double minFps; double maxFps; int pixelFormat; };
int bestFormat(const QList<Format> &formats);
// The best format left after one pixel format has failed. It may dip below the
// 15 fps video floor to keep the largest picture, but only uses a still-size
// listing when nothing else streams; -1 when only the failed format remains.
int fallbackFormat(const QList<Format> &formats, int failedPixelFormat);
// Counts a run of incomplete JPEG frames. incomplete() reports true once the
// run has lasted a second with at least three frames, and only once per
// activation; complete() starts a new run and reset() allows another attempt.
class JpegWatch {
public:
    bool incomplete(qint64 now);
    void complete();
    void reset();
private:
    qint64 m_since = 0;
    int m_frames = 0;
    bool m_tried = false;
};
QCameraFormat bestCameraFormat(const QCameraDevice &device);
// V4L2 colorimetry to Qt: the YCbCr encoding the driver reports, falling back to its colorspace default.
QVideoFrameFormat::ColorSpace colorSpace(int v4l2Colorspace, int v4l2Encoding);
// Asks the V4L2 device (e.g. "/dev/video4") which YCbCr encoding it is delivering.
QVideoFrameFormat::ColorSpace cameraColorSpace(const QByteArray &device);
// Shares the source's image planes and capture times under a new format; later metadata changes stay independent.
QVideoFrame withFormat(const QVideoFrame &source, const QVideoFrameFormat &format);
// A whole JPEG: starts with SOI and ends with EOI, allowing a little padding after it.
bool completeJpeg(const uchar *data, qsizetype size);
// False for an MJPEG frame the camera cut short; other frames always pass.
bool completeFrame(const QVideoFrame &frame);
// Chooses Qt's FFmpeg backend, which takes custom timestamped frames, before anything loads it.
void useFfmpeg();
double targetFps(double minimum, double maximum);
// The source to use: the remembered one while it's connected, else the default, else the first connected.
QString chooseSource(const QStringList &connected, const QString &preferred, const QString &remembered);
double peak(const QByteArray &data, const QAudioFormat &format);
QString copyAtomically(const QString &source, const QString &destination);
// Renames a finished partial file over destination, with the permissions a new file there would get.
QString moveIntoPlace(const QString &partial, const QString &destination);
QString normalizeMp4(const QString &path, double fps);
struct Probe { bool ok = false; QString error; QSize size; double duration = 0; bool audio = false; };
Probe probe(const QString &path);
// Re-encodes the kept ranges of a recording into one MP4, reporting progress on stdout.
QStringList exportArgs(const QString &source, const QString &destination, const QList<edit::Range> &kept, bool audio);
QImage thumbnail(const QString &path, double time, int height, const std::atomic<bool> *cancel = nullptr);
}

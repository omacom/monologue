#pragma once
#include <QAudioFormat>
#include <QByteArray>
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
// Hardware device types for Qt's FFmpeg backend: CUDA only when the NVIDIA driver is present, plus VA-API.
QByteArray hwDeviceTypes(const QString &nvidiaModulePath = QStringLiteral("/sys/module/nvidia"),
                         const QString &nvidiaControlPath = QStringLiteral("/dev/nvidiactl"));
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

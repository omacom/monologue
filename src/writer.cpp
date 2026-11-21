#include "writer.h"
#include <QMediaFormat>
#include <QUrl>
#include "mediautils.h"
#include <QAbstractVideoBuffer>
#include <QImage>
#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <cstring>
#include <type_traits>
#include <turbojpeg.h>

namespace {
// Qt chooses the encoder's input format from the source frame's. For RGB it
// asks for 12-bit 4:4:4 and for packed 4:2:2 for 10-bit 4:2:2, both of which
// H.264 NVENC rejects; Qt then falls back to software x264 at 4:4:4 or 4:2:2,
// which cannot keep up at 4K and starves the audio queue. Hand the encoder
// 8-bit 4:2:0 instead, so hardware encoders apply and software encoding stays
// cheap. Webcams send their largest modes as MJPEG, which is decoded straight
// to YUV. map() runs on Qt's encoder thread, keeping the work off the UI thread.
class Yuv420FrameBuffer : public QAbstractVideoBuffer {
public:
    static bool converts(QVideoFrameFormat::PixelFormat format) {
        switch (format) {
        case QVideoFrameFormat::Format_Jpeg:
        case QVideoFrameFormat::Format_YUYV:
        case QVideoFrameFormat::Format_UYVY:
        case QVideoFrameFormat::Format_ARGB8888: case QVideoFrameFormat::Format_ARGB8888_Premultiplied:
        case QVideoFrameFormat::Format_XRGB8888: case QVideoFrameFormat::Format_BGRA8888:
        case QVideoFrameFormat::Format_BGRA8888_Premultiplied: case QVideoFrameFormat::Format_BGRX8888:
        case QVideoFrameFormat::Format_ABGR8888: case QVideoFrameFormat::Format_XBGR8888:
        case QVideoFrameFormat::Format_RGBA8888: case QVideoFrameFormat::Format_RGBX8888:
            return true;
        default:
            return false;
        }
    }
    explicit Yuv420FrameBuffer(const QVideoFrame &source)
        : m_source(source),
          m_format(source.size(), QVideoFrameFormat::Format_YUV420P) {
        const auto &surface = source.surfaceFormat();
        const auto pixelFormat = source.pixelFormat();
        if (pixelFormat == QVideoFrameFormat::Format_YUYV || pixelFormat == QVideoFrameFormat::Format_UYVY) {
            // Packed 4:2:2 keeps its sample values, so it keeps its colour labels too.
            m_format.setColorSpace(surface.colorSpace());
            m_format.setColorRange(surface.colorRange());
            m_format.setColorTransfer(surface.colorTransfer());
        } else {
            // JPEG decodes to full-range BT.601; RGB is converted to limited-range BT.601.
            m_format.setColorSpace(QVideoFrameFormat::ColorSpace_BT601);
            m_format.setColorRange(pixelFormat == QVideoFrameFormat::Format_Jpeg
                                   ? QVideoFrameFormat::ColorRange_Full : QVideoFrameFormat::ColorRange_Video);
        }
        m_format.setStreamFrameRate(surface.streamFrameRate());
    }
    QVideoFrameFormat format() const override { return m_format; }
    MapData map(QVideoFrame::MapMode mode) override {
        MapData result;
        if(mode != QVideoFrame::ReadOnly) return result;
        if(m_planes.isEmpty()) convert();
        const int w=m_format.frameWidth(), h=m_format.frameHeight();
        const int cw=(w+1)/2, ch=(h+1)/2;
        uchar *base=reinterpret_cast<uchar*>(m_planes.data());
        result.planeCount=3;
        result.data[0]=base;                 result.bytesPerLine[0]=w;  result.dataSize[0]=w*h;
        result.data[1]=base+w*h;             result.bytesPerLine[1]=cw; result.dataSize[1]=cw*ch;
        result.data[2]=base+w*h+cw*ch;       result.bytesPerLine[2]=cw; result.dataSize[2]=cw*ch;
        return result;
    }
    void unmap() override {}
private:
    void convert() {
        const int w=m_format.frameWidth(), h=m_format.frameHeight();
        const int cw=(w+1)/2, ch=(h+1)/2;
        m_planes=QByteArray(qsizetype(w)*h+2*qsizetype(cw)*ch, Qt::Uninitialized);
        uchar *y=reinterpret_cast<uchar*>(m_planes.data()), *u=y+w*h, *v=u+cw*ch;
        bool converted=false;
        switch (m_source.pixelFormat()) {
        case QVideoFrameFormat::Format_Jpeg: converted=fromJpeg(y,u,v); break;
        case QVideoFrameFormat::Format_YUYV: converted=fromPacked(y,u,v,0,1,3); break;
        case QVideoFrameFormat::Format_UYVY: converted=fromPacked(y,u,v,1,0,2); break;
        default: converted=fromRgb(y,u,v); break;
        }
        // A corrupt webcam frame becomes neutral grey rather than failing the take.
        if(!converted) { std::memset(y, 128, size_t(w)*h); std::memset(u, 128, size_t(cw)*ch*2); }
        m_source=QVideoFrame();
    }
    static tjhandle decoder() {
        thread_local std::unique_ptr<void, int(*)(tjhandle)> handle(tj3Init(TJINIT_DECOMPRESS),
            [](tjhandle h) { tj3Destroy(h); return 0; });
        return handle.get();
    }
    bool fromJpeg(uchar *y, uchar *u, uchar *v) {
        const int w=m_format.frameWidth(), h=m_format.frameHeight();
        const int cw=(w+1)/2, ch=(h+1)/2;
        tjhandle tj=decoder();
        if(!tj || !m_source.map(QVideoFrame::ReadOnly)) return false;
        bool decoded=false;
        const auto *jpeg=m_source.bits(0);
        const qsizetype mapped=m_source.mappedBytes(0);
        if(jpeg && mapped>0 &&
           tj3DecompressHeader(tj, jpeg, size_t(mapped))==0 &&
           tj3Get(tj, TJPARAM_JPEGWIDTH)==w && tj3Get(tj, TJPARAM_JPEGHEIGHT)==h) {
            const size_t size=size_t(mapped);
            const int subsamp=tj3Get(tj, TJPARAM_SUBSAMP);
            if(subsamp==TJSAMP_420) {
                unsigned char *planes[3]={y,u,v};
                int strides[3]={w,cw,cw};
                decoded=decodePlanes(tj, jpeg, size, planes, strides);
            } else if(subsamp==TJSAMP_GRAY) {
                unsigned char *planes[3]={y,nullptr,nullptr};
                int strides[3]={w,0,0};
                decoded=decodePlanes(tj, jpeg, size, planes, strides);
                std::memset(u, 128, size_t(cw)*ch*2);
            } else if(subsamp>=0) {
                const int sw=tj3YUVPlaneWidth(1, w, subsamp), sh=tj3YUVPlaneHeight(1, h, subsamp);
                if(sw>0 && sh>0) {
                    // Reuse a per-thread chroma scratch buffer instead of reallocating it on every non-4:2:0 JPEG frame.
                    thread_local QByteArray chroma;
                    const qsizetype needed=qsizetype(sw)*sh*2;
                    if(chroma.size()<needed) chroma.resize(needed);
                    auto *su=reinterpret_cast<uchar*>(chroma.data()), *sv=su+qsizetype(sw)*sh;
                    unsigned char *planes[3]={y,su,sv};
                    int strides[3]={w,sw,sw};
                    decoded=decodePlanes(tj, jpeg, size, planes, strides);
                    if(decoded) { resample(su, sw, sh, u, cw, ch); resample(sv, sw, sh, v, cw, ch); }
                }
            }
        }
        m_source.unmap();
        return decoded;
    }
    static bool decodePlanes(tjhandle tj, const uchar *jpeg, size_t size, unsigned char **planes, int *strides) {
        // Warnings (such as a truncated scan) still yield a usable picture.
        return tj3DecompressToYUVPlanes8(tj, jpeg, size, planes, strides)==0 ||
               tj3GetErrorCode(tj)==TJERR_WARNING;
    }
    // Box-filter when the source has exactly twice the rows (4:2:2), else nearest.
    static void resample(const uchar *src, int sw, int sh, uchar *dst, int dw, int dh) {
        for(int row=0; row<dh; ++row) {
            uchar *out=dst+qsizetype(row)*dw;
            if(sw==dw && sh>=2*dh) {
                const uchar *a=src+qsizetype(2*row)*sw, *b=a+sw;
                for(int x=0; x<dw; ++x) out[x]=uchar((a[x]+b[x]+1)>>1);
            } else {
                const uchar *line=src+qsizetype(std::min(sh-1, int(qint64(row)*sh/dh)))*sw;
                for(int x=0; x<dw; ++x) out[x]=line[std::min(sw-1, int(qint64(x)*sw/dw))];
            }
        }
    }
    // Packed 4:2:2 (YUYV or UYVY): keep luma, average chroma over row pairs.
    bool fromPacked(uchar *y, uchar *u, uchar *v, int y0, int u0, int v0) {
        if(!m_source.map(QVideoFrame::ReadOnly)) return false;
        const int w=m_format.frameWidth(), h=m_format.frameHeight(), cw=(w+1)/2;
        const uchar *src=m_source.bits(0); const int stride=m_source.bytesPerLine(0);
        if(!src || stride<cw*4 || m_source.mappedBytes(0)<qsizetype(h)*stride) { m_source.unmap(); return false; }
        for(int row=0; row<h; ++row) {
            const uchar *line=src+qsizetype(row)*stride;
            uchar *out=y+qsizetype(row)*w;
            for(int x=0; x<w; ++x) out[x]=line[x*2+y0];
            if(row&1) continue;
            const uchar *next=row+1<h ? line+stride : line;
            uchar *ou=u+qsizetype(row/2)*cw, *ov=v+qsizetype(row/2)*cw;
            for(int x=0; x<cw; ++x) {
                ou[x]=uchar((line[x*4+u0]+next[x*4+u0]+1)>>1);
                ov[x]=uchar((line[x*4+v0]+next[x*4+v0]+1)>>1);
            }
        }
        m_source.unmap();
        return true;
    }
    static bool rgbOffsets(QVideoFrameFormat::PixelFormat format, int &r, int &g, int &b) {
        switch (format) {
        case QVideoFrameFormat::Format_BGRA8888: case QVideoFrameFormat::Format_BGRX8888: r=2; g=1; b=0; return true;
        case QVideoFrameFormat::Format_RGBA8888: case QVideoFrameFormat::Format_RGBX8888: r=0; g=1; b=2; return true;
        case QVideoFrameFormat::Format_ARGB8888: case QVideoFrameFormat::Format_XRGB8888: r=1; g=2; b=3; return true;
        case QVideoFrameFormat::Format_ABGR8888: case QVideoFrameFormat::Format_XBGR8888: r=3; g=2; b=1; return true;
        default: return false;
        }
    }
    void convertRgb(const uchar *src, int stride, int r0, int g0, int b0, uchar *y, uchar *u, uchar *v) const {
        const int w=m_format.frameWidth(), h=m_format.frameHeight(), cw=(w+1)/2;
        for(int row=0; row<h; ++row) {
            const uchar *line=src+qsizetype(row)*stride;
            uchar *out=y+qsizetype(row)*w;
            for(int x=0; x<w; ++x) {
                const uchar *p=line+x*4;
                out[x]=uchar(((66*p[r0]+129*p[g0]+25*p[b0]+128)>>8)+16);
            }
            if(row&1) continue;
            const uchar *next=row+1<h ? line+stride : line;
            uchar *ou=u+qsizetype(row/2)*cw, *ov=v+qsizetype(row/2)*cw;
            for(int x=0; x<cw; ++x) {
                const int x0=2*x*4, x1=std::min(2*x+1, w-1)*4;
                const int r=(line[x0+r0]+line[x1+r0]+next[x0+r0]+next[x1+r0]+2)>>2;
                const int g=(line[x0+g0]+line[x1+g0]+next[x0+g0]+next[x1+g0]+2)>>2;
                const int b=(line[x0+b0]+line[x1+b0]+next[x0+b0]+next[x1+b0]+2)>>2;
                ou[x]=uchar(((-38*r-74*g+112*b+128)>>8)+128);
                ov[x]=uchar(((112*r-94*g-18*b+128)>>8)+128);
            }
        }
    }
    // RGB to limited-range BT.601; map directly when possible to avoid two full-frame QImage copies.
    bool fromRgb(uchar *y, uchar *u, uchar *v) {
        const int w=m_format.frameWidth(), h=m_format.frameHeight();
        int r0=0, g0=0, b0=0;
        if(rgbOffsets(m_source.pixelFormat(), r0, g0, b0) && m_source.map(QVideoFrame::ReadOnly)) {
            const uchar *src=m_source.bits(0);
            const int stride=m_source.bytesPerLine(0);
            const bool ok=src && stride>=w*4 && m_source.mappedBytes(0)>=qsizetype(h)*stride;
            if(ok) convertRgb(src, stride, r0, g0, b0, y, u, v);
            m_source.unmap();
            if(ok) return true;
        }
        const QImage image=m_source.toImage().convertToFormat(QImage::Format_RGBA8888);
        if(image.size()!=QSize(w,h)) return false;
        convertRgb(image.constBits(), image.bytesPerLine(), 0, 1, 2, y, u, v);
        return true;
    }
    QVideoFrame m_source;
    QVideoFrameFormat m_format;
    QByteArray m_planes;
};
}

void TakeClock::start(qint64 now) {
    m_start = now; m_completed = 0; m_paused = false;
    m_intervals = {{now, std::numeric_limits<qint64>::max(), 0}};
}
void TakeClock::pause(qint64 now) {
    if (!m_paused && !m_intervals.isEmpty()) {
        m_intervals.last().end = std::max(now, m_start);
        m_completed += m_intervals.last().end - m_start;
        m_paused = true;
    }
}
qint64 TakeClock::pausedAt() const {
    return m_paused && !m_intervals.isEmpty() ? m_intervals.last().end : -1;
}
void TakeClock::resume(qint64 now) {
    if (m_paused) {
        m_start = now; m_paused = false;
        m_intervals.append({now, std::numeric_limits<qint64>::max(), m_completed});
    }
}
qint64 TakeClock::duration(qint64 now) const { return m_completed + (m_paused ? 0 : std::max(qint64(0), now - m_start)); }
std::optional<qint64> TakeClock::position(qint64 time) const {
    for (auto i = m_intervals.crbegin(); i != m_intervals.crend(); ++i) {
        if (time < i->begin) continue;
        if (time < i->end) return i->position + time - i->begin;
        break;
    }
    return {};
}
QList<TakeClock::Span> TakeClock::spans(qint64 begin, qint64 end) const {
    QList<Span> result;
    for (auto i = m_intervals.crbegin(); i != m_intervals.crend(); ++i) {
        if (i->end <= begin) break;
        const qint64 first = std::max(begin, i->begin), last = std::min(end, i->end);
        if (first < last) result.prepend({first, last, i->position + first - i->begin});
    }
    return result;
}
QList<qint64> TakeClock::joins() const {
    QList<qint64> result;
    for (int i = 1; i < m_intervals.size(); ++i)
        if (m_intervals[i].position > 0 && (result.isEmpty() || result.last() != m_intervals[i].position)) result.append(m_intervals[i].position);
    return result;
}

Writer::Writer(QObject *parent) : QObject(parent), m_recorder(this), m_flushTimeout(this) {
    m_session.setRecorder(&m_recorder);
    m_flushTimeout.setObjectName("flushTimeout");
    m_flushTimeout.setSingleShot(true);
    m_flushTimeout.setInterval(30000);
    connect(&m_flushTimeout, &QTimer::timeout, this, [this] {
        m_timedOut = true;
        fail(tr("The encoder stopped responding, so the take was stopped."));
        emitFinished();
    });
    connect(&m_recorder, &QMediaRecorder::errorOccurred, this, [this](auto, const QString &message) { fail(message); });
    connect(&m_recorder, &QMediaRecorder::recorderStateChanged, this, [this](auto state) {
        if (state == QMediaRecorder::StoppedState && m_stopping) emitFinished();
    });
}
static QMediaFormat recordingFormat(bool audio) {
    QMediaFormat f(QMediaFormat::MPEG4);
    f.setVideoCodec(QMediaFormat::VideoCodec::H264);
    if (audio) f.setAudioCodec(QMediaFormat::AudioCodec::AAC);
    return f;
}
bool Writer::supported(bool audio) { return recordingFormat(audio).isSupported(QMediaFormat::Encode); }
bool Writer::start(const QString &path, const QVideoFrameFormat &format,
                   double fps, const QAudioFormat &audioFormat, qint64 now) {
    m_clock.start(now);
    m_frameDuration = qRound64(1000000.0 / fps);
    m_fps = fps;
    m_audioFormat = audioFormat;
    // Let the first frame initialize the encoder. Supplying a format hint can
    // leave Qt 6.11's canPushFrame cache false before its worker starts.
    m_video = new QVideoFrameInput(this);
    m_session.setVideoFrameInput(m_video);
    connect(m_video, &QVideoFrameInput::readyToSendVideoFrame, this, &Writer::drain);
    if (audioFormat.isValid()) {
        m_audio = new QAudioBufferInput(this);
        m_session.setAudioBufferInput(m_audio);
        connect(m_audio, &QAudioBufferInput::readyToSendAudioBuffer, this, &Writer::drain);
    }
    m_recorder.setMediaFormat(recordingFormat(audioFormat.isValid()));
    m_recorder.setVideoResolution(format.frameSize());
    m_recorder.setVideoFrameRate(fps);
    m_recorder.setQuality(QMediaRecorder::VeryHighQuality);
    m_recorder.setAudioBitRate(192000);
    m_recorder.setOutputLocation(QUrl::fromLocalFile(path));
    m_recorder.record();
    return !m_failed;
}
void Writer::pause(qint64 now) {
    // Close the interval, but still accept buffers captured before this edge.
    // Padding now would overwrite the microphone's in-flight tail with silence.
    if (!m_stopping) m_clock.pause(now);
}
void Writer::resume(qint64 now) { if (!m_stopping) m_clock.resume(now); }
void Writer::video(QVideoFrame frame, qint64 capturedAt) {
    if (m_stopping || m_failed || !frame.isValid()) return;
    const auto time = m_clock.position(capturedAt);
    if (!time) return;
    videoAt(frame, *time, true);
}
void Writer::videoAt(QVideoFrame frame, qint64 position, bool fromCamera) {
    // Quantize to the output rate instead of rejecting short callback intervals:
    // real webcams deliver jittery batches, which must not halve the frame rate.
    qint64 frameIndex = qRound64(position * m_fps / 1000000.0);
    // When the camera's phase sits near the midpoint between output frames, its
    // jitter rounds consecutive frames onto one slot. Take the next slot instead,
    // provided that is at most three quarters of a frame early.
    if (fromCamera && frameIndex <= m_lastIndex && (m_lastIndex + 1) * 1000000.0 / m_fps - position <= 0.75 * 1000000.0 / m_fps)
        frameIndex = m_lastIndex + 1;
    const qint64 timestamp = qRound64(frameIndex * 1000000.0 / m_fps);
    if (timestamp <= m_lastVideo) return;
    m_lastIndex = frameIndex;
    m_tailFrame = frame;
    if (Yuv420FrameBuffer::converts(frame.pixelFormat()))
        frame = QVideoFrame(std::make_unique<Yuv420FrameBuffer>(frame));
    else
        // Independent timestamps for the recording copy, without touching the preview's frame.
        frame = media::withFormat(frame, frame.surfaceFormat());
    frame.setStartTime(timestamp);
    frame.setEndTime(qRound64((frameIndex + 1) * 1000000.0 / m_fps));
    frame.setStreamFrameRate(m_fps);
    m_lastVideo = timestamp;
    // Bounded native-frame references; never build an unbounded 4K frame queue.
    if (m_frames.size() >= 6) { fail(tr("Video encoding cannot keep up at this camera's maximum resolution, so the take was stopped.")); return; }
    m_frames.enqueue(frame);
    drain();
}
namespace {
// A buffer's capture time is the audio server's latency estimate, which jitters
// by several milliseconds from one buffer to the next, while the microphone's
// clock drifts from ours by a fraction of a millisecond per second. The track
// follows the capture times on average and resamples slightly to keep up.
constexpr double kAudioAveragingUs = 1000000;
constexpr double kAudioCatchUpUs = 2000000;
// 0.5% at most: under 9 cents of pitch, which nobody hears in speech.
constexpr double kAudioMaxStretch = 0.005;
// Beyond this, capture really lost or repeated samples, as FFmpeg's aresample assumes.
constexpr qint64 kAudioResyncUs = 100000;
constexpr qsizetype kAudioMinStretchFrames = 64;

// Resamples interleaved PCM to frames frames with Catmull-Rom interpolation.
// The first and last frames stay put, so consecutive buffers still meet without a step.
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
QByteArray stretched(const QByteArray &data, const QAudioFormat &format, qsizetype frames) {
    switch (format.sampleFormat()) {
    case QAudioFormat::UInt8: return stretchedAs<quint8>(data, format.channelCount(), frames);
    case QAudioFormat::Int16: return stretchedAs<qint16>(data, format.channelCount(), frames);
    case QAudioFormat::Int32: return stretchedAs<qint32>(data, format.channelCount(), frames);
    case QAudioFormat::Float: return stretchedAs<float>(data, format.channelCount(), frames);
    default: return data;
    }
}
}
void Writer::audio(QByteArray data, qint64 capturedAt) {
    if (m_stopping || m_failed || !m_audio || data.isEmpty()) return;
    const qint64 end = capturedAt + m_audioFormat.durationForBytes(data.size());
    const int frameBytes = m_audioFormat.bytesPerFrame();
    const int rate = m_audioFormat.sampleRate();
    // Select by capture time, including closed intervals. A late buffer may
    // straddle Pause, Resume, or Finish; only the recorded sample ranges survive.
    for (const auto &span : m_clock.spans(capturedAt, end)) {
        const auto sampleAtOrAfter = [this](qint64 time) {
            return (time * m_audioFormat.sampleRate() + 999999) / 1000000;
        };
        const qint64 first = sampleAtOrAfter(span.begin - capturedAt);
        const qint64 last = sampleAtOrAfter(span.end - capturedAt);
        QByteArray part = data.mid(first * frameBytes, (last - first) * frameBytes);
        const auto position = span.position + m_audioFormat.durationForFrames(first) - (span.begin - capturedAt);
        const qint64 lag = qRound64(position * rate / 1000000.0) - m_audioFramesWritten;
        const qint64 interval = span.position - span.begin;
        const qsizetype frames = part.size() / frameBytes;
        if (interval != m_audioInterval || std::abs(lag) * 1000000 > kAudioResyncUs * rate) {
            // An interval starts, or capture lost or repeated samples. Qt counts
            // audio samples rather than honoring PTS, so pad the gap with silence
            // or trim the overlap, keeping the original event times.
            m_audioInterval = interval; m_audioLag = 0; m_audioStretch = 0;
            if (lag < 0) part.remove(0, std::min(qsizetype(part.size()), qsizetype(-lag * frameBytes)));
            else padAudioTo(position);
        } else if (frames >= kAudioMinStretchFrames) {
            // Within an interval the samples run on unbroken. Padding or trimming
            // each buffer to its own jittery capture time would break the
            // waveform at every buffer: a click 50 times a second.
            m_audioLag += (double(lag) - m_audioLag) * std::min(1.0, m_audioFormat.durationForFrames(frames) / kAudioAveragingUs);
            m_audioStretch += frames * std::clamp(m_audioLag / rate * 1000000.0 / kAudioCatchUpUs, -kAudioMaxStretch, kAudioMaxStretch);
            if (const auto extra = qint64(m_audioStretch)) {
                m_audioStretch -= double(extra);
                part = stretched(part, m_audioFormat, frames + extra);
            }
        }
        if (!part.isEmpty()) appendAudio(part);
    }
}
void Writer::padAudioTo(qint64 time) {
    if (!m_audio || m_failed) return;
    const qint64 missing = qRound64(time * m_audioFormat.sampleRate() / 1000000.0) - m_audioFramesWritten;
    if (missing <= 0) return;
    if (m_audioFormat.durationForFrames(missing) > 500000) {
        fail(tr("Audio capture fell behind the recording, so the take was stopped.")); return;
    }
    appendAudio(QByteArray(missing * m_audioFormat.bytesPerFrame(),
                          m_audioFormat.sampleFormat() == QAudioFormat::UInt8 ? char(128) : char(0)));
}
void Writer::appendAudio(const QByteArray &data) {
    if (m_failed) return;
    QAudioBuffer buffer(data, m_audioFormat, m_audioFormat.durationForFrames(m_audioFramesWritten));
    m_audioFramesWritten += buffer.frameCount();
    m_queuedAudioUs += buffer.duration();
    if (m_queuedAudioUs > 500000) { fail(tr("Audio encoding cannot keep up, so the take was stopped.")); return; }
    m_buffers.enqueue(buffer);
    drain();
}
void Writer::drain() {
    if (m_draining || m_failed) return;
    m_draining = true;
    while (!m_failed && !m_frames.isEmpty()) {
        const auto frame = m_frames.head();
        if (!m_video->sendVideoFrame(frame)) break;
        if (!m_failed && !m_frames.isEmpty()) m_frames.dequeue();
    }
    while (!m_failed && !m_buffers.isEmpty()) {
        const auto buffer = m_buffers.head();
        if (!m_audio->sendAudioBuffer(buffer)) break;
        if (!m_failed && !m_buffers.isEmpty()) {
            m_queuedAudioUs -= buffer.duration();
            m_buffers.dequeue();
        }
    }
    m_draining = false;
    if (!m_failed && m_stopping && m_frames.isEmpty() && m_buffers.isEmpty()) m_recorder.stop();
}
void Writer::finish() {
    if (m_stopping) return;
    // Backend calls this after the capture watermarks pass Finish, so all
    // in-flight samples have had a chance to reach the closed final interval.
    if (m_clock.paused()) {
        const auto duration = m_clock.duration(0);
        if (m_tailFrame.isValid()) videoAt(m_tailFrame, std::max(qint64(0), duration - m_frameDuration));
        padAudioTo(duration);
    }
    if (m_failed) return;
    m_stopping = true;
    m_flushTimeout.start();
    drain();
    if (m_recorder.recorderState() == QMediaRecorder::StoppedState) {
        m_flushTimeout.stop();
        QTimer::singleShot(0, this, &Writer::emitFinished);
    }
}
void Writer::fail(const QString &message) {
    if (m_failed) return;
    m_failed = true;
    m_stopping = true;
    emit failed(message);
    m_frames.clear(); m_buffers.clear(); m_queuedAudioUs = 0;
    m_recorder.stop();
    if (m_recorder.recorderState() == QMediaRecorder::StoppedState) {
        m_flushTimeout.stop();
        QTimer::singleShot(0, this, &Writer::emitFinished);
    } else if (!m_flushTimeout.isActive()) {
        m_flushTimeout.start();
    }
}
void Writer::emitFinished() {
    if (m_finished) return;
    m_finished = true;
    m_flushTimeout.stop();
    emit finished();
}

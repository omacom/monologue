#include "backend.h"
#include "mediautils.h"
#include <QAudioDevice>
#include <QDir>
#include <QFileInfo>
#include <QStandardPaths>
#include <QDateTime>
#include <QTemporaryFile>
#include <QUuid>
#include <QProcess>
#include <QFutureWatcher>
#include <QtConcurrentRun>
#include <cmath>
#include <cstdio>
#include <algorithm>

static QString deviceId(const QByteArray &id) { return QString::fromLatin1(id.toBase64()); }
static int indexOf(const QVariantList &list, const QString &id) {
    for (int i=0; i<list.size(); ++i) if (list[i].toMap()["id"].toString()==id) return i;
    return -1;
}
Backend::Backend(QObject *parent) : Backend(new PortalFilePicker, true, parent) {}
Backend::Backend(FilePicker *picker, bool activateHardware, QObject *parent)
    : QObject(parent), m_picker(picker), m_activateHardware(activateHardware) {
    if(!m_picker->parent()) m_picker->setParent(this);
    m_wall.start();
    m_root = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + "/recordings";
    m_cameraId=m_settings.value("camera/id").toString();
    m_audioId=m_settings.value("microphone/id").toString();
    // Mirrored like Zoom and FaceTime unless turned off; only the preview flips.
    m_mirror=m_settings.value("camera/mirror",true).toBool();
    m_capture.setVideoSink(&m_sink);
    connect(&m_sink,&QVideoSink::videoFrameChanged,this,&Backend::receiveVideo);
    if(m_activateHardware) {
        connect(&m_devices,&QMediaDevices::videoInputsChanged,this,&Backend::refreshDevices);
        connect(&m_devices,&QMediaDevices::audioInputsChanged,this,&Backend::refreshDevices);
    }
    connect(m_picker,&FilePicker::selected,this,&Backend::saveTo);
    connect(m_picker,&FilePicker::closed,this,[this] { m_dialogOpen=false; emit changed(); });
    connect(m_picker,&FilePicker::failed,this,[this](const QString &error) { m_dialogOpen=false; m_message=error; emit changed(); });
    m_tick.setInterval(40);
    connect(&m_tick,&QTimer::timeout,this,&Backend::tick);
    m_tick.start();
    m_finishTimeout.setSingleShot(true);
    m_finishTimeout.setInterval(2000);
    connect(&m_finishTimeout, &QTimer::timeout, this, [this] {
        if (!m_writer || m_finishAt < 0) return;
        if (m_interruption.isEmpty()) m_interruption = tr("The final capture buffers did not arrive, so the take ends a moment early.");
        m_finishAt = -1;
        m_writer->finish();
    });
    QTimer::singleShot(0,this,[this] { recoverTake(); if(m_activateHardware) refreshDevices(); });
}
Backend::~Backend() {
    releaseSources();
    if(m_export) { m_export->disconnect(this); m_export->kill(); m_export->waitForFinished(); QFile::remove(m_exportPartial); }
}
int Backend::cameraIndex() const { return indexOf(m_cameras,m_cameraId); }
int Backend::microphoneIndex() const { return indexOf(m_microphones,m_audioId); }
bool Backend::ready() const { return m_state=="ready" && m_cameraHealthy && (!audioEnabled() || m_audioHealthy); }
QString Backend::meterText() const {
    if (!audioEnabled()) return tr("Audio off");
    if (!m_audioHealthy) return tr("Unavailable");
    if (clipping()) return tr("Clipping");
    if (now()-m_signalAt > 3000000) return tr("No signal");
    return tr("%1 dBFS").arg(qRound(m_level));
}
void Backend::setPreview(QObject *sink) {
    m_preview=qobject_cast<QVideoSink*>(sink);
    if (m_preview && m_lastFrame.isValid()) m_preview->setVideoFrame(m_lastFrame);
}
void Backend::refreshDevices() {
    const auto camera=m_cameraId, audio=m_audioId;
    const auto [cameraMissing,audioMissing]=listDevices();
    const bool switched=camera!=m_cameraId || audio!=m_audioId;
    if(m_writer) {
        if(cameraMissing || audioMissing) sourceFailed(tr("A selected source was disconnected, so the take was stopped."));
    } else if(m_state!="finished" && m_state!="saving" && m_state!="finalizing") {
        // Do not reopen healthy devices when an unrelated input is plugged in.
        if(!m_cameraHealthy || (audioEnabled() && !m_audioHealthy) || cameraMissing || audioMissing || switched) activateSources();
    }
}
void Backend::retranslate() {
    if(m_activateHardware) listDevices();
    if(!m_formatLabel.isEmpty()) { m_formatLabel=describeFormat(); emit changed(); }
    emit meterChanged();
}
QString Backend::describeFormat() const {
    return tr("%1 × %2 · up to %3 fps").arg(m_cameraFormat.resolution().width()).arg(m_cameraFormat.resolution().height()).arg(m_fps,0,'f',m_fps==int(m_fps)?0:2);
}
std::pair<bool,bool> Backend::listDevices() {
    // Infrared sensors (for face login) appear as greyscale-only cameras; they can't record a usable take.
    QList<QCameraDevice> cameras;
    for(const auto &d:QMediaDevices::videoInputs()) {
        const auto formats=d.videoFormats();
        if(std::all_of(formats.begin(),formats.end(),[](const auto &f) {
            return f.pixelFormat()==QVideoFrameFormat::Format_Y8 || f.pixelFormat()==QVideoFrameFormat::Format_Y16;
        })) continue;
        cameras.append(d);
    }
    const auto microphones=QMediaDevices::audioInputs();
    // Mid-take, a missing source has to stop the recording rather than be replaced.
    if (!m_writer) {
        auto ids=[](const auto &devices) { QStringList result; for(const auto &d:devices) result<<deviceId(d.id()); return result; };
        m_cameraId=media::chooseSource(ids(cameras),deviceId(QMediaDevices::defaultVideoInput().id()),m_cameraId);
        if (m_audioId!="none") m_audioId=media::chooseSource(ids(microphones),deviceId(QMediaDevices::defaultAudioInput().id()),m_audioId);
    }
    auto label=[](const auto &device,const auto &all) {
        int count=0;
        for(const auto &other:all) if(other.description()==device.description()) ++count;
        return count>1 ? device.description()+" · "+QString::fromUtf8(device.id()) : device.description();
    };
    m_cameras.clear(); m_microphones.clear();
    for(const auto &d:cameras) m_cameras.append(QVariantMap{{"id",deviceId(d.id())},{"label",label(d,cameras)}});
    for(const auto &d:microphones) m_microphones.append(QVariantMap{{"id",deviceId(d.id())},{"label",label(d,microphones)}});
    m_microphones.append(QVariantMap{{"id","none"},{"label",tr("No audio")}});
    const bool cameraMissing=indexOf(m_cameras,m_cameraId)<0;
    const bool audioMissing=indexOf(m_microphones,m_audioId)<0;
    if(cameraMissing) m_cameras.prepend(QVariantMap{{"id",m_cameraId},{"label",tr("%1 — unavailable").arg(m_settings.value("camera/label",tr("Camera")).toString())}});
    if(audioMissing) m_microphones.prepend(QVariantMap{{"id",m_audioId},{"label",tr("%1 — unavailable").arg(m_settings.value("microphone/label",tr("Microphone")).toString())}});
    emit devicesChanged();
    return {cameraMissing,audioMissing};
}
void Backend::releaseSources(bool keepPicture) {
    if(m_camera) { m_camera->disconnect(this); m_camera->stop(); m_capture.setCamera(nullptr); delete m_camera; m_camera=nullptr; }
    if(m_audio) { m_audio->disconnect(this); m_audio->stop(); delete m_audio; m_audio=nullptr; }
    m_cameraHealthy=false; m_audioHealthy=false;
    m_videoOrigin=-1; m_audioCapturedUntil=-1; m_videoCapturedUntil=-1;
    m_jpegWatch.reset(); m_fallbackNotice=false;
    m_lastFrame=QVideoFrame();
    if(m_preview && !keepPicture) m_preview->setVideoFrame({});
    m_level=m_peak=-60; m_clipUntil=0; m_lastClipping=false; emit meterChanged();
}
void Backend::startCamera(const QCameraDevice &device, const QCameraFormat &format) {
    if(m_camera) { m_camera->disconnect(this); m_camera->stop(); m_capture.setCamera(nullptr); delete m_camera; m_camera=nullptr; }
    m_cameraFormat=format;
    m_fps=media::targetFps(format.minFrameRate(),format.maxFrameRate());
    m_formatLabel=describeFormat();
    m_cameraHealthy=false;
    m_jpegWatch.complete();
    // A new mode gets its own five seconds to deliver before it counts as stalled.
    m_activatedAt=now(); m_lastVideoAt=0;
    m_camera=new QCamera(device,this);
    m_camera->setCameraFormat(format);
    m_capture.setCamera(m_camera);
    connect(m_camera,&QCamera::errorOccurred,this,[this,camera=QPointer<QCamera>(m_camera)](auto,const QString &error) {
        if(camera && camera==m_camera) sourceFailed(tr("Camera: %1").arg(error));
    },Qt::QueuedConnection);
    m_camera->start();
}
void Backend::fallBackFromJpeg() {
    if(!m_camera || m_writer || (m_state!="starting" && m_state!="ready")) return;
    const auto device=m_camera->cameraDevice();
    const auto formats=device.videoFormats();
    QList<media::Format> choices;
    for(const auto &f:formats) choices.append({f.resolution(),f.minFrameRate(),f.maxFrameRate(),int(f.pixelFormat())});
    const int index=media::fallbackFormat(choices,int(m_cameraFormat.pixelFormat()));
    if(index<0) {
        sourceFailed(tr("This camera's MJPEG stream is incomplete, and it has no other format to switch to. Choose another camera or Retry."));
        return;
    }
    if(m_state=="ready") m_state="starting";
    startCamera(device,formats[index]);
    m_fallbackNotice=true;
    m_message=tr("This camera's MJPEG stream is incomplete, so Monologue switched to %1 × %2 at %3 fps.")
        .arg(m_cameraFormat.resolution().width()).arg(m_cameraFormat.resolution().height())
        .arg(m_fps,0,'f',m_fps==int(m_fps)?0:2);
    emit changed();
}
void Backend::activateSources() {
    if(m_writer || m_state=="saving" || m_probing) return;
    if(!m_activateHardware) { m_state="unavailable"; emit changed(); return; }
    releaseSources();
    m_state="starting"; m_message.clear(); m_formatLabel.clear(); m_activatedAt=now();
    QCameraDevice selectedCamera;
    for(const auto &d:QMediaDevices::videoInputs()) if(deviceId(d.id())==m_cameraId) selectedCamera=d;
    QAudioDevice selectedAudio;
    for(const auto &d:QMediaDevices::audioInputs()) if(deviceId(d.id())==m_audioId) selectedAudio=d;
    if(selectedCamera.isNull()) { m_state="unavailable"; m_message=tr("Connect a camera or choose an available video source."); }
    else {
        const auto format=media::bestCameraFormat(selectedCamera);
        if(format.isNull()) { m_state="unavailable"; m_message=tr("This camera advertises no supported video formats."); }
        else startCamera(selectedCamera,format);
    }
    m_audioFormat=QAudioFormat();
    if(audioEnabled()) {
        if(selectedAudio.isNull()) { m_state="unavailable"; m_message=tr("Choose an available microphone, or select No audio."); }
        else {
            m_audioFormat=selectedAudio.preferredFormat();
            m_audio=new AudioCapture([this] { return now(); },this);
            connect(m_audio,&AudioCapture::samples,this,&Backend::receiveAudio);
            connect(m_audio,&AudioCapture::failed,this,[this,audio=QPointer<AudioCapture>(m_audio)](const QString &error) {
                if(audio && audio==m_audio) sourceFailed(error);
            },Qt::QueuedConnection);
            m_audio->start(selectedAudio.id(),m_audioFormat);
        }
    } else { m_settings.setValue("microphone/id","none"); m_settings.setValue("microphone/label",tr("No audio")); }
    if(QStandardPaths::findExecutable("ffprobe").isEmpty() || QStandardPaths::findExecutable("ffmpeg").isEmpty()) { m_state="unavailable"; m_message=tr("Install ffmpeg (including ffprobe) to record and inspect clips."); }
    else if(!Writer::supported(audioEnabled())) { m_state="unavailable"; m_message=tr("This Qt multimedia backend cannot encode H.264 MP4 with the selected audio mode."); }
    emit changed();
}
void Backend::updateReady() {
    if(m_state=="starting" && m_cameraHealthy && (!audioEnabled() || m_audioHealthy)) {
        m_state="ready";
        if(!m_fallbackNotice) m_message.clear();
        emit changed();
    }
}
void Backend::receiveVideo(QVideoFrame frame) {
    if(!m_camera || !frame.isValid()) return;
    // uvcvideo flags a frame the camera cut short, but Qt passes it on regardless,
    // and it decodes as a coloured grid. Skip it, and the recording holds the frame
    // before. A camera that sends nothing else still times out as stalled.
    if(!media::completeFrame(frame)) {
        // Some cameras (the Chicony 04f2:b3be in a Sony VAIO, for one) break every
        // MJPEG frame into 32 KiB fragments. A whole second without one complete
        // JPEG is not the occasional cut frame; try the camera's best other format
        // instead of waiting for the stall timeout to call it disconnected.
        if(m_cameraFormat.pixelFormat()==QVideoFrameFormat::Format_Jpeg && !m_writer) {
            if(m_jpegWatch.incomplete(now())) {
                // Never delete QCamera while it is delivering this frame.
                QTimer::singleShot(0,this,[this,camera=QPointer<QCamera>(m_camera)] {
                    if(camera && camera==m_camera) fallBackFromJpeg();
                });
            }
        }
        return;
    }
    m_jpegWatch.complete();
    // Qt maps V4L2's sRGB colorspace to BT.601 and ignores the YCbCr encoding the
    // driver reports, so HDMI capture cards sending BT.709 decode with skewed colors.
    if(!m_cameraHealthy) m_colorSpace=media::cameraColorSpace(m_camera->cameraDevice().id());
    if(frame.surfaceFormat().colorSpace()==QVideoFrameFormat::ColorSpace_BT601 &&
       m_colorSpace!=QVideoFrameFormat::ColorSpace_Undefined && m_colorSpace!=QVideoFrameFormat::ColorSpace_BT601) {
        auto format=frame.surfaceFormat(); format.setColorSpace(m_colorSpace);
        frame=media::withFormat(frame,format);
    }
    m_lastVideoAt=now();
    if(frame.size()!=m_cameraFormat.resolution()) {
        sourceFailed(tr("The camera did not provide its maximum resolution. Choose another source or Retry.")); return;
    }
    m_lastFrame=frame;
    // Once stopped, the preview holds the take's final frame while it finalizes.
    if(m_preview && m_state!="finalizing") m_preview->setVideoFrame(frame);
    if(!m_cameraHealthy) {
        m_cameraHealthy=true;
        m_settings.setValue("camera/id",m_cameraId);
        m_settings.setValue("camera/label",m_camera->cameraDevice().description());
        updateReady();
    }
    qint64 captureTime=m_lastVideoAt;
    if(frame.startTime()>=0) {
        if(m_videoOrigin<0 || frame.startTime()<m_videoOrigin) { m_videoOrigin=frame.startTime(); m_videoBase=m_lastVideoAt; }
        captureTime=m_videoBase+frame.startTime()-m_videoOrigin;
        // Re-anchor after a device timestamp discontinuity rather than admitting
        // future frames into the take's compact timeline.
        if(captureTime>m_lastVideoAt || m_lastVideoAt-captureTime>500000) { m_videoOrigin=frame.startTime(); m_videoBase=m_lastVideoAt; captureTime=m_lastVideoAt; }
    }
    m_videoCapturedUntil = std::max(m_videoCapturedUntil, captureTime);
    if(m_writer) m_writer->video(frame,captureTime);
    finishWhenCaptured();
}
void Backend::readAudio() {
    if(m_audio) m_audio->readAvailable();
}
void Backend::receiveAudio(const QByteArray &data, qint64 capturedAt) {
    if(data.isEmpty() || !m_audioFormat.isValid()) return;
    m_lastAudioAt=now();
    if(!m_audioHealthy) {
        m_audioHealthy=true;
        m_settings.setValue("microphone/id",m_audioId);
        const int index=microphoneIndex();
        if(m_audio && index>=0) m_settings.setValue("microphone/label",m_microphones[index].toMap()["label"]);
        emit meterChanged();
        updateReady();
    }
    m_pendingPeak=std::max(m_pendingPeak,media::peak(data,m_audioFormat));
    m_audioCapturedUntil = std::max(m_audioCapturedUntil, capturedAt + m_audioFormat.durationForBytes(data.size()));
    if(m_writer) m_writer->audio(data,capturedAt);
    finishWhenCaptured();
}
void Backend::tick() {
    const auto time=now();
    const double db=m_pendingPeak>0 ? std::max(-60.0,20*std::log10(m_pendingPeak)) : -60;
    const double level=std::max(db,m_level-1.5);
    if(db>-60) m_signalAt=time;
    if(m_pendingPeak>=.999) m_clipUntil=time+1000000;
    double peak=m_peak;
    if(db>=peak) { peak=db; m_peakUntil=time+700000; }
    else if(time>m_peakUntil) peak=std::max(level,peak-1.5);
    m_pendingPeak=0;
    const bool clip=time<m_clipUntil;
    const bool signal=time-m_signalAt<=3000000;
    if(level!=m_level || peak!=m_peak || clip!=m_lastClipping || signal!=m_lastSignal) {
        m_level=level; m_peak=peak; m_lastClipping=clip; m_lastSignal=signal;
        emit meterChanged();
    }
    if(m_writer && (m_state=="recording" || m_state=="paused")) {
        const double duration=m_writer->duration(time)/1000000.0;
        if(duration!=m_duration) { m_duration=duration; emit changed(); }
    }
    if((m_state=="starting" || m_state=="ready" || m_state=="recording" || m_state=="paused") && time-m_activatedAt>5000000) {
        if(m_camera && time-m_lastVideoAt>3000000) sourceFailed(tr("The camera stopped delivering video. Check the connection, then Retry."));
        else if(audioEnabled() && m_audio && time-m_lastAudioAt>3000000) sourceFailed(tr("The microphone stopped delivering audio. Check the connection, then Retry."));
    }
}
void Backend::sourceFailed(const QString &message) {
    if(m_state=="finished" || m_state=="saving" || m_state=="finalizing" || m_state=="unavailable") return;
    m_message=message;
    if(m_writer) { m_interruption=message; finish(); }
    else {
        m_state="unavailable";
        // Defer hardware teardown so a synchronous failure (such as a bad frame size in receiveVideo)
        // never deletes QCamera while it is still delivering that frame.
        QTimer::singleShot(0,this,[this] { if(m_state=="unavailable") releaseSources(); });
    }
    emit changed();
}
void Backend::selectCamera(int index) {
    if(m_writer || index<0 || index>=m_cameras.size() || m_state=="saving" || m_probing) return;
    m_cameraId=m_cameras[index].toMap()["id"].toString(); activateSources();
}
void Backend::selectMicrophone(int index) {
    if(m_writer || index<0 || index>=m_microphones.size() || m_state=="saving" || m_probing) return;
    m_audioId=m_microphones[index].toMap()["id"].toString(); activateSources();
}
void Backend::setMirror(bool value) {
    if (m_mirror == value) return;
    m_mirror = value;
    m_settings.setValue("camera/mirror", value);
    emit mirrorChanged();
}
void Backend::retry() { if(!m_writer && m_state!="finished") activateSources(); }
void Backend::toggleRecording() {
    if(m_dialogOpen) return;
    if(ready()) { startTake(); return; }
    if(!m_writer) return;
    if(m_state=="recording") { readAudio(); m_writer->pause(now()); m_state="paused"; }
    else if(m_state=="paused") {
        // Drain the device while still paused, so queued rehearsal audio is omitted.
        readAudio(); m_writer->resume(now()); m_state="recording";
    }
    emit changed();
}
void Backend::startTake() {
    if(!ready() || !m_lastFrame.isValid()) return;
    const QString takeId=QUuid::createUuid().toString(QUuid::WithoutBraces);
    const QString directory=m_root+"/"+takeId;
    if(!QDir().mkpath(directory) || !lockTake(directory)) { m_message=tr("Could not create the recording folder. Check available space and permissions."); emit changed(); return; }
    m_takeId=takeId;
    m_clipFileName="Monologue-"+QDateTime::currentDateTime().toString("yyyy-MM-dd-HHmmss")+".mp4";
    m_clipPath=directory+"/"+m_clipFileName;
    m_interruption.clear(); m_duration=0;
    readAudio();
    m_writer=new Writer(this);
    connect(m_writer,&Writer::finished,this,&Backend::writerFinished,Qt::QueuedConnection);
    connect(m_writer,&Writer::failed,this,[this](const QString &error) { m_interruption=error; m_message=error; m_state="finalizing"; emit changed(); });
    m_state="recording"; m_message.clear(); m_fallbackNotice=false;
    const auto start=now();
    if(m_writer->start(m_clipPath,m_lastFrame.surfaceFormat(),m_fps,m_audioFormat,start))
        m_writer->video(m_lastFrame,start);
    emit changed();
}
void Backend::finish() {
    if(!m_writer || m_state=="finalizing") return;
    if(m_state=="recording") readAudio();
    const qint64 nowTime=now();
    const qint64 pausedAt=m_writer->pausedAt();
    // A paused take already closed its last interval; no later buffers belong to it.
    m_finishAt=pausedAt>=0 ? pausedAt : nowTime;
    m_duration=m_writer->duration(nowTime)/1000000.0;
    m_writer->pause(nowTime);
    m_state="finalizing"; m_message=m_interruption.isEmpty()?tr("Finishing your clip…"):m_interruption;
    m_finishTimeout.start();
    finishWhenCaptured();
    emit changed();
}
void Backend::finishWhenCaptured() {
    if(!m_writer || m_finishAt < 0) return;
    if(m_videoCapturedUntil < m_finishAt || (audioEnabled() && m_audioCapturedUntil < m_finishAt)) return;
    m_finishAt=-1;
    m_finishTimeout.stop();
    m_writer->finish();
}
void Backend::writerFinished() {
    if(!m_writer) return;
    m_finishTimeout.stop(); m_finishAt=-1;
    const bool timedOut=m_writer->timedOut();
    m_pauses.clear();
    for(const auto join:m_writer->joins()) m_pauses.append(join/1000000.0);
    m_writer->deleteLater(); m_writer=nullptr;
    releaseSources(true);
    if(m_discardAfter) { m_discardAfter=false; deleteTake(); emit safeToClose(); return; }
    if(m_restartAfter) { m_restartAfter=false; deleteTake(); activateSources(); return; }
    if(timedOut) {
        // The encoder never reached StoppedState; keep the folder on disk rather than racing normalizeMp4 against it.
        m_takeLock.reset(); m_takeId.clear(); deleteTake();
        m_state="unavailable"; m_message=m_interruption; emit changed();
        return;
    }
    probeClip(m_clipPath,true);
}
void Backend::probeClip(const QString &path,bool currentTake) {
    if(m_probing) return;
    m_probing=true; m_state="finalizing"; emit changed();
    auto *watcher=new QFutureWatcher<media::Probe>(this);
    connect(watcher,&QFutureWatcher<media::Probe>::finished,this,[this,watcher,path,currentTake] {
        const auto result=watcher->result(); watcher->deleteLater(); m_probing=false;
        if(m_discardAfter) { m_discardAfter=false; deleteTake(); emit safeToClose(); return; }
        const bool correct=currentTake ? result.size==m_cameraFormat.resolution() && result.audio==audioEnabled() : true;
        if(result.ok && correct) {
            m_clipPath=path; m_clipFileName=QFileInfo(path).fileName(); m_duration=result.duration;
            m_state="finished"; m_message=m_interruption; m_clipAudio=result.audio;
            resetEdit(edit::whole(result.duration),m_pauses);
            m_thumbnails.load(path,result.duration);
        } else {
            // Nothing here can be edited; don't leave it to be "recovered" again next launch.
            deleteTake();
            m_state="unavailable";
            m_message=!currentTake ? tr("Your last take was interrupted and could not be recovered.")
                    : result.ok ? tr("The encoded clip did not match the selected resolution or audio mode.") : result.error;
        }
        emit changed();
    });
    const auto fps=m_fps;
    watcher->setFuture(QtConcurrent::run([path,currentTake,fps] {
        if(currentTake) {
            const auto error=media::normalizeMp4(path,fps);
            if(!error.isEmpty()) { media::Probe failure; failure.error=error; return failure; }
        }
        return media::probe(path);
    }));
}
void Backend::newRecording() {
    if(m_writer || m_probing || m_state=="saving" || m_dialogOpen) return;
    closeTake();
    m_clipPath.clear(); m_clipFileName.clear(); m_takeId.clear(); m_duration=0;
    resetEdit({},{}); m_thumbnails.clear();
    activateSources();
}
void Backend::save() {
    if(m_state!="finished" || m_dialogOpen) return;
    QString directory=m_settings.value("saveDirectory",QStandardPaths::writableLocation(QStandardPaths::MoviesLocation)).toString();
    if(directory.isEmpty()) directory=QDir::homePath();
    m_dialogOpen=true; emit changed();
    m_picker->saveVideo(QUrl::fromLocalFile(directory+"/"+m_clipFileName));
}
void Backend::saveTo(const QUrl &url) {
    if(m_state!="finished") return;
    if(!url.isLocalFile()) { m_message=tr("Choose a local folder for the MP4 file."); emit changed(); return; }
    auto destination=url.toLocalFile();
    if(!destination.endsWith(".mp4",Qt::CaseInsensitive)) {
        destination+=".mp4";
        // The portal confirmed the selected path, not a different path formed
        // by appending the suffix. Ask before replacing that existing file.
        if(QFileInfo::exists(destination)) {
            m_pendingDestination=destination; m_dialogOpen=true;
            emit changed(); emit overwriteRequested(destination); return;
        }
    }
    writeTo(destination);
}
void Backend::confirmOverwrite(bool confirmed) {
    if(m_pendingDestination.isEmpty()) return;
    const auto destination=std::exchange(m_pendingDestination,{});
    m_dialogOpen=false; emit changed();
    if(confirmed) writeTo(destination);
}
void Backend::writeTo(const QString &destination) {
    if(m_state!="finished") return;
    // Takes are deleted when you leave them, so a save must never land among them.
    const auto folder=QFileInfo(QFileInfo(destination).absolutePath()).canonicalFilePath();
    const auto takes=QFileInfo(m_root).canonicalFilePath();
    if(!takes.isEmpty() && (folder==takes || folder.startsWith(takes+"/"))) {
        m_message=tr("Could not save: choose a folder outside Monologue's working files."); emit changed(); return;
    }
    if(edit::untouched(m_edit,m_duration)) copyTo(destination);
    else exportTo(destination);
}
void Backend::copyTo(const QString &destination) {
    if(m_state!="finished") return;
    const auto source=m_clipPath;
    m_state="saving"; m_message=tr("Saving your clip…"); emit changed();
    auto *watcher=new QFutureWatcher<QString>(this);
    connect(watcher,&QFutureWatcher<QString>::finished,this,[this,watcher,destination] {
        const auto error=watcher->result(); watcher->deleteLater();
        saved(destination,error);
    });
    watcher->setFuture(QtConcurrent::run([source,destination] { return media::copyAtomically(source,destination); }));
}
void Backend::exportTo(const QString &destination) {
    if(m_state!="finished" || m_export) return;
    // Encode into a freshly reserved file beside the destination, then rename it into place.
    const QFileInfo target(destination);
    QTemporaryFile partial(target.absolutePath()+"/."+target.completeBaseName()+"-XXXXXX.mp4");
    partial.setAutoRemove(false);
    if(!partial.open()) { m_message=tr("Could not save: %1").arg(partial.errorString()); emit changed(); return; }
    m_exportPartial=partial.fileName();
    partial.close();
    const double total=keptDuration();
    m_state="saving"; m_message=tr("Saving your clip…"); m_saveProgress=0; emit changed();
    m_export=new QProcess(this);
    connect(m_export,&QProcess::readyReadStandardOutput,this,[this,total] {
        while(m_export->canReadLine()) {
            const auto line=m_export->readLine().trimmed();
            if(line.startsWith("out_time_us=") && total>0) {
                bool ok=false;
                const double us=line.mid(12).toDouble(&ok);
                if(ok) {
                    const double progress=std::clamp(us/1000000.0/total,0.0,1.0);
                    if(progress!=m_saveProgress) { m_saveProgress=progress; emit changed(); }
                }
            }
        }
    });
    connect(m_export,&QProcess::finished,this,[this,destination](int code,QProcess::ExitStatus status) {
        auto *process=std::exchange(m_export,nullptr);
        process->deleteLater();
        QString error;
        if(status!=QProcess::NormalExit || code!=0) {
            error=QString::fromUtf8(process->readAllStandardError()).trimmed().left(500);
            if(error.isEmpty()) error=tr("ffmpeg could not encode the clip.");
        } else error=media::moveIntoPlace(m_exportPartial,destination);
        saved(destination,error);
    });
    connect(m_export,&QProcess::errorOccurred,this,[this,destination](QProcess::ProcessError error) {
        if(error!=QProcess::FailedToStart) return;
        m_export->deleteLater(); m_export=nullptr;
        saved(destination,tr("ffmpeg could not be started."));
    });
    m_export->start("ffmpeg",media::exportArgs(m_clipPath,m_exportPartial,edit::kept(m_edit),m_clipAudio));
}
void Backend::saved(const QString &destination,const QString &error) {
    if(!error.isEmpty() && !m_exportPartial.isEmpty()) QFile::remove(m_exportPartial);
    m_exportPartial.clear();
    m_state="finished"; m_saveProgress=0;
    m_message=error.isEmpty()?tr("Saved to %1").arg(destination):tr("Could not save: %1").arg(error);
    if(error.isEmpty()) {
        m_settings.setValue("saveDirectory",QFileInfo(destination).absolutePath());
        m_savedEdit=m_edit; m_hasSaved=true;
        emit editChanged();
    }
    emit changed();
}
bool Backend::unsaved() const {
    return (m_state=="finished" || m_state=="saving") && (!m_hasSaved || m_savedEdit!=m_edit);
}
void Backend::closeTake() {
    // Leaving the editor: the take has served its purpose, whether or not it was saved.
    if(m_writer || m_probing || m_state=="saving" || m_takeId.isEmpty()) return;
    deleteTake();
    if(m_state=="finished") m_state="closed";
    resetEdit({},{}); m_thumbnails.clear();
    emit changed();
}
QVariantList Backend::clips() const {
    QVariantList result;
    for(const auto &clip:m_edit) result.append(QVariantMap{{"start",clip.start},{"end",clip.end}});
    return result;
}
QVariantList Backend::pauses() const {
    QVariantList result;
    for(const auto pause:m_pauses) if(pause>0 && pause<m_duration) result.append(pause);
    return result;
}
void Backend::resetEdit(const edit::Clips &clips,const QList<double> &pauses) {
    m_edit=clips; m_pauses=pauses; m_undo.clear(); m_redo.clear(); m_gesture=false;
    m_savedEdit.clear(); m_hasSaved=false;
    emit editChanged();
}
void Backend::applyEdit(edit::Clips next) {
    if(m_state!="finished") return;
    // Mid-drag, clips keep their indices; the gesture's end normalizes.
    if(!m_gesture) next=edit::normalized(next,m_duration);
    if(next==m_edit || next.isEmpty()) return;
    if(!m_gesture || !m_gestureRecorded) { m_undo.append(m_edit); m_redo.clear(); m_gestureRecorded=m_gesture; }
    m_edit=next;
    emit editChanged();
}
void Backend::split(double time) {
    for(int i=0;i<m_edit.size();++i) {
        const auto clip=m_edit[i];
        if(time-clip.start<edit::minimumClip || clip.end-time<edit::minimumClip) continue;
        auto next=m_edit;
        next[i].end=time; next.insert(i+1,{time,clip.end});
        applyEdit(next); return;
    }
}
void Backend::setClip(int index,double start,double end) {
    if(index<0 || index>=m_edit.size()) return;
    // A clip can grow into a gap, never over its neighbours.
    const double low=index>0 ? m_edit[index-1].end : 0;
    const double high=index+1<m_edit.size() ? m_edit[index+1].start : m_duration;
    start=std::clamp(start,low,high); end=std::clamp(end,low,high);
    if(end-start<edit::minimumClip) return;
    auto next=m_edit; next[index]={start,end};
    applyEdit(next);
}
void Backend::removeClip(int index) {
    if(index<0 || index>=m_edit.size() || m_edit.size()<2) return;
    auto next=m_edit; next.removeAt(index); applyEdit(next);
}
void Backend::joinClips(int index) {
    if(index<0 || index+1>=m_edit.size()) return;
    auto next=m_edit; next[index].end=next[index+1].end; next.removeAt(index+1); applyEdit(next);
}
void Backend::beginGesture() { if(m_state=="finished") { m_gesture=true; m_gestureRecorded=false; } }
void Backend::endGesture() {
    if(!m_gesture) return;
    m_gesture=false;
    // Normalizing can drop a clip too short to keep; never let that empty the take.
    const auto next=edit::normalized(m_edit,m_duration);
    if(!next.isEmpty() && next!=m_edit) { m_edit=next; emit editChanged(); }
}
void Backend::undo() {
    if(m_state!="finished" || m_gesture || m_undo.isEmpty()) return;
    m_redo.append(m_edit); m_edit=m_undo.takeLast(); emit editChanged();
}
void Backend::redo() {
    if(m_state!="finished" || m_gesture || m_redo.isEmpty()) return;
    m_undo.append(m_edit); m_edit=m_redo.takeLast(); emit editChanged();
}
bool Backend::lockTake(const QString &directory) {
    auto lock=std::make_unique<QLockFile>(directory+"/.lock");
    // Only a dead owner makes a lock stale; a take can be recorded and edited for hours.
    lock->setStaleLockTime(0);
    if(!lock->tryLock(0)) return false;
    m_takeLock=std::move(lock);
    return true;
}
void Backend::deleteTake() {
    if(!m_takeId.isEmpty()) {
        m_takeLock.reset();
        QDir(m_root+"/"+m_takeId).removeRecursively();
    }
    m_takeId.clear(); m_clipPath.clear(); m_clipFileName.clear(); m_duration=0;
    resetEdit({},{}); m_thumbnails.clear();
}
void Backend::recoverTake() {
    const auto entries=QDir(m_root).entryInfoList(QDir::Dirs|QDir::NoDotAndDotDot,QDir::Time);
    for(const auto &entry:entries) {
        if(!lockTake(entry.filePath())) continue; // Another Monologue is using it.
        QString clip;
        for(const auto &name:QDir(entry.filePath()).entryList({"*.mp4"},QDir::Files))
            if(!name.endsWith(".finalizing.mp4")) clip=name;
        m_takeId=entry.fileName();
        // Only a recent take is worth reopening; anything older is just left over.
        const QFileInfo file(entry.filePath()+"/"+clip);
        if(clip.isEmpty() || file.lastModified().secsTo(QDateTime::currentDateTime())>=3600) { deleteTake(); continue; }
        m_interruption=tr("Recovered the take from your last session.");
        m_pauses.clear();
        probeClip(entry.filePath()+"/"+clip,false);
        return;
    }
}
void Backend::discardAndClose() {
    // The take may already have stopped on its own while the quit dialog was open.
    if(m_writer) { m_discardAfter=true; finish(); return; }
    if(m_probing) { m_discardAfter=true; return; }
    closeTake(); emit safeToClose();
}
void Backend::discardCurrent() {
    if(m_dialogOpen || m_probing || m_state=="saving" || m_state=="finalizing") return;
    if(m_writer) { m_restartAfter=true; finish(); }
    else if(m_state=="finished") newRecording();
}

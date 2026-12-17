#include <linux/videodev2.h>
#include <QtTest>
#include <QScopeGuard>
#include <cstring>
#include <QTemporaryDir>
#include <QImage>
#include <QSignalSpy>
#include <QFile>
#include <QDir>
#include <QProcess>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonArray>
#include <QStandardPaths>
#include <QSettings>
#include <QAbstractVideoBuffer>
#include <cmath>
#include <sys/stat.h>
#include "mediautils.h"
#include "theme.h"
#include "writer.h"
#include "backend.h"
#include "translator.h"
#include "thumbprovider.h"

class FakePicker : public FilePicker {
public:
    QUrl suggestion;
    void saveVideo(const QUrl &url) override { suggestion=url; }
    void cancel() { emit closed(); }
    void choose(const QUrl &url) { emit closed(); emit selected(url); }
};

// A camera frame as Qt's V4L2 backend delivers MJPEG: one plane of JPEG bytes.
class JpegBuffer : public QAbstractVideoBuffer {
public:
    JpegBuffer(QByteArray jpeg, QSize size) : m_jpeg(std::move(jpeg)), m_format(size, QVideoFrameFormat::Format_Jpeg) {}
    QVideoFrameFormat format() const override { return m_format; }
    MapData map(QVideoFrame::MapMode) override {
        MapData result; result.planeCount=1;
        result.data[0]=reinterpret_cast<uchar*>(m_jpeg.data());
        result.bytesPerLine[0]=result.dataSize[0]=int(m_jpeg.size());
        return result;
    }
private:
    QByteArray m_jpeg;
    QVideoFrameFormat m_format;
};

class Tests : public QObject {
    Q_OBJECT
    QTemporaryDir fixture;
    // A take left on disk, as if Monologue had been killed while it was open.
    static QString leaveTake(const QString &id, const QString &clip) {
        const auto directory=QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation)+"/recordings/"+id;
        if(!QDir().mkpath(directory) || !QFile::copy(clip,directory+"/take.mp4")) return {};
        return directory;
    }
private slots:
    void formatSelection() {
        QList<media::Format> f{{{1920,1080},30,60,0}, {{3840,2160},15,15,0}, {{640,480},30,30,0}};
        QCOMPARE(media::bestFormat(f),1);
        f.append({{3840,2160},30,30,0}); QCOMPARE(media::bestFormat(f),3);
        f.append({{3840,2160},30,60,0}); QCOMPARE(media::bestFormat(f),3);
        QCOMPARE(media::bestFormat({}),-1);
        QCOMPARE(media::targetFps(15,15),15.0);
        // Brio 500 lists raw 2560x1440 at 2 fps above MJPEG 1920x1080 at 30.
        QCOMPARE(media::bestFormat({{{2560,1440},2,2,0}, {{1920,1080},5,5,0}, {{1920,1080},15,30,1}, {{1280,720},30,60,1}}), 2);
        // A camera whose every mode is slower than 15 fps still records at its largest size.
        QCOMPARE(media::bestFormat({{{1280,720},10,10,0}, {{640,480},10,12,0}}), 0);
    }
    void truncatedJpegIsSkipped() {
        // An MJPEG frame the camera cut short has no end-of-image marker.
        QTemporaryDir directory;
        const auto path=directory.filePath("frame.jpg");
        QProcess encode; encode.start("ffmpeg",{"-v","error","-f","lavfi","-i","color=red:s=320x240","-frames:v","1",path});
        QVERIFY(encode.waitForFinished(20000)); QCOMPARE(encode.exitCode(),0);
        QFile file(path); QVERIFY(file.open(QIODevice::ReadOnly));
        const auto jpeg=file.readAll();
        auto complete=[](const QByteArray &bytes) { return media::completeJpeg(reinterpret_cast<const uchar*>(bytes.constData()),bytes.size()); };
        QVERIFY(complete(jpeg));
        QVERIFY(complete(jpeg+QByteArray(64,'\0')));
        QVERIFY(!complete(jpeg+QByteArray(65,'\0')));
        QVERIFY(!complete(jpeg.left(jpeg.size()*2/3)));
        QVERIFY(!complete(QByteArray("\xFF\xD9",2)));
        const auto frame=[](const QByteArray &bytes) { return QVideoFrame(std::make_unique<JpegBuffer>(bytes,QSize(320,240))); };
        QVERIFY(media::completeFrame(frame(jpeg)));
        QVERIFY(!media::completeFrame(frame(jpeg.left(jpeg.size()/2))));
        QImage image(4,4,QImage::Format_RGB32); QVERIFY(media::completeFrame(QVideoFrame(image)));
    }
    void cameraColorSpace() {
        // Cam Link 4K: sRGB colorspace, explicit BT.709 encoding.
        QCOMPARE(media::colorSpace(V4L2_COLORSPACE_SRGB,V4L2_YCBCR_ENC_709),QVideoFrameFormat::ColorSpace_BT709);
        QCOMPARE(media::colorSpace(V4L2_COLORSPACE_SRGB,V4L2_YCBCR_ENC_DEFAULT),QVideoFrameFormat::ColorSpace_BT601);
        QCOMPARE(media::colorSpace(V4L2_COLORSPACE_REC709,V4L2_YCBCR_ENC_DEFAULT),QVideoFrameFormat::ColorSpace_BT709);
        QCOMPARE(media::cameraColorSpace("/nonexistent"),QVideoFrameFormat::ColorSpace_Undefined);
        QImage image(4,4,QImage::Format_RGB32);
        auto format=QVideoFrame(image).surfaceFormat(); format.setColorSpace(QVideoFrameFormat::ColorSpace_BT709);
        QVideoFrame source(image); source.setStartTime(1234); source.setEndTime(5678);
        const auto frame=media::withFormat(source,format);
        QCOMPARE(frame.surfaceFormat().colorSpace(),QVideoFrameFormat::ColorSpace_BT709);
        QCOMPARE(frame.startTime(),1234); QCOMPARE(frame.endTime(),5678);
        QCOMPARE(frame.toImage().size(),QSize(4,4));
    }
    void clockExcludesPauses() {
        TakeClock c;
        c.pause(500000); QCOMPARE(c.pausedAt(),qint64(-1));
        c.start(1000000);
        QCOMPARE(c.pausedAt(),qint64(-1));
        QVERIFY(!c.position(999999));
        c.pause(6000000); QCOMPARE(c.duration(16000000),5000000); QCOMPARE(c.pausedAt(),qint64(6000000));
        QVERIFY(!c.position(10000000)); c.resume(16000000); QCOMPARE(c.pausedAt(),qint64(-1));
        QCOMPARE(*c.position(16000000),5000000);
        QCOMPARE(c.duration(21000000),10000000);
        QVERIFY(!c.position(15999999));
        c.pause(21000000); c.pause(23000000); QCOMPARE(c.duration(23000000),10000000); QCOMPARE(c.pausedAt(),qint64(21000000));
        QCOMPARE(*c.position(5900000),4900000); // Late delivery from a closed interval.
        const auto parts=c.spans(5900000,16100000);
        QCOMPARE(parts.size(),2);
        QCOMPARE(parts[0].position,4900000);
        QCOMPARE(parts[0].end,6000000);
        QCOMPARE(parts[1].position,5000000);
        QCOMPARE(parts[1].begin,16000000);
        QCOMPARE(c.joins(),QList<qint64>{5000000});
    }
    void editModel() {
        using namespace edit;
        auto clips=normalized({{6,7},{0,2},{1.5,4},{4.02,4.5},{9.97,12}},10);
        // Overlaps resolve, hairline gaps close, and slivers vanish.
        QCOMPARE(clips.size(),4);
        QCOMPARE(clips[0],(Range{0,2})); QCOMPARE(clips[1],(Range{2,4})); QCOMPARE(clips[2],(Range{4,4.5})); QCOMPARE(clips[3],(Range{6,7}));
        const auto parts=kept(clips);
        QCOMPARE(parts.size(),2); QCOMPARE(parts[0],(Range{0,4.5})); QCOMPARE(parts[1],(Range{6,7}));
        QCOMPARE(keptDuration(clips),5.5);
        QVERIFY(untouched(whole(10),10)); QVERIFY(untouched({{0,4},{4,10}},10)); QVERIFY(!untouched(clips,10));
        const auto args=media::exportArgs("in.mp4","out.mp4",{{0,2},{3,4.5}},true);
        QVERIFY(args.contains("[0:v:0][0:a:0][1:v:0][1:a:0]concat=n=2:v=1:a=1[v][a]"));
        QCOMPARE(args.count("-i"),2);
        QVERIFY(media::exportArgs("in.mp4","out.mp4",{{0,2}},false).contains("[0:v:0]concat=n=1:v=1:a=0[v]"));
    }
    void meterAllChannels() {
        QAudioFormat f; f.setSampleRate(48000); f.setChannelCount(2); f.setSampleFormat(QAudioFormat::Int16);
        qint16 samples[]{0,-32768,0,100};
        QCOMPARE(media::peak(QByteArray(reinterpret_cast<char*>(samples), sizeof samples),f),1.0);
        f.setSampleFormat(QAudioFormat::Float); float floats[]{0,.5f,-.75f};
        QCOMPARE(media::peak(QByteArray(reinterpret_cast<char*>(floats),sizeof floats),f),.75);
        f.setSampleFormat(QAudioFormat::UInt8); quint8 u8[]{128,64,192};
        QCOMPARE(media::peak(QByteArray(reinterpret_cast<char*>(u8),sizeof u8),f),.5);
        f.setSampleFormat(QAudioFormat::Int32); qint32 i32[]{0,1073741824,-536870912};
        QCOMPARE(media::peak(QByteArray(reinterpret_cast<char*>(i32),sizeof i32),f),.5);
    }
    void atomicSave() {
        QTemporaryDir dir;
        QFile f(dir.filePath("original.mp4")); QVERIFY(f.open(QIODevice::WriteOnly)); f.write("kept content"); f.close();
        QVERIFY(media::copyAtomically(f.fileName(),dir.filePath("copy with spaces.mp4")).isEmpty());
        QVERIFY(!media::copyAtomically(f.fileName(),dir.filePath("missing/copy.mp4")).isEmpty());
        QVERIFY(!media::copyAtomically(f.fileName(),f.fileName()).isEmpty());
        // Missing source and destination must report a file-open error rather than a same-file conflict.
        const auto missingError=media::copyAtomically(dir.filePath("missing-src.mp4"),dir.filePath("missing-dst.mp4"));
        QVERIFY(!missingError.isEmpty() && !missingError.contains("retained recording"));
        QVERIFY(f.open(QIODevice::ReadOnly)); QCOMPARE(f.readAll(),QByteArray("kept content"));
        // An encoded partial lands with the permissions of any new file, or of the file it replaces.
        auto partial=[&] { QTemporaryFile t(dir.filePath(".partial-XXXXXX.mp4")); t.setAutoRemove(false); return t.open() ? t.fileName() : QString(); };
        QVERIFY(media::moveIntoPlace(partial(),dir.filePath("edited.mp4")).isEmpty());
        QCOMPARE(QFileInfo(dir.filePath("edited.mp4")).permissions(),QFileInfo(dir.filePath("copy with spaces.mp4")).permissions());
        QVERIFY(QFile::setPermissions(dir.filePath("edited.mp4"),QFile::ReadOwner|QFile::WriteOwner|QFile::ReadGroup));
        QVERIFY(media::moveIntoPlace(partial(),dir.filePath("edited.mp4")).isEmpty());
        QCOMPARE(QFileInfo(dir.filePath("edited.mp4")).permissions()&~QFile::ReadUser&~QFile::WriteUser,QFile::ReadOwner|QFile::WriteOwner|QFile::ReadGroup);
        {
            const auto restore=qScopeGuard([umask=::umask(077)] { ::umask(umask); });
            QVERIFY(media::moveIntoPlace(partial(),dir.filePath("private.mp4")).isEmpty());
        }
        QCOMPARE(QFileInfo(dir.filePath("private.mp4")).permissions()&~QFile::ReadUser&~QFile::WriteUser,QFile::ReadOwner|QFile::WriteOwner);
        // Special mode bits (such as sticky) on an existing file are not copied onto the saved MP4.
        const auto sticky=dir.filePath("sticky.mp4");
        QVERIFY(media::moveIntoPlace(partial(),sticky).isEmpty());
        QCOMPARE(::chmod(QFile::encodeName(sticky).constData(),01644),0);
        QVERIFY(media::moveIntoPlace(partial(),sticky).isEmpty());
        struct stat st{};
        QCOMPARE(::stat(QFile::encodeName(sticky).constData(),&st),0);
        QCOMPARE(mode_t(st.st_mode & 07777),mode_t(0644));
        // A partial that can't be moved leaves the file it would have replaced alone.
        QVERIFY(!media::moveIntoPlace(dir.filePath("missing.mp4"),dir.filePath("copy with spaces.mp4")).isEmpty());
        QVERIFY(QFile::exists(dir.filePath("copy with spaces.mp4")));
    }
    void sourceFallsBackWhenTheRememberedOneIsGone() {
        const QStringList connected{"logi","builtin"};
        QCOMPARE(media::chooseSource(connected,"builtin","logi"),QString("logi"));
        // An unplugged Cam Link gives way to the default, or the first source when the default isn't offered (an infrared sensor).
        QCOMPARE(media::chooseSource(connected,"builtin","camlink"),QString("builtin"));
        QCOMPARE(media::chooseSource(connected,"infrared","camlink"),QString("logi"));
        QCOMPARE(media::chooseSource(connected,"builtin",""),QString("builtin"));
        // With nothing connected, the remembered source stays, so it's shown as unavailable.
        QCOMPARE(media::chooseSource({},"","camlink"),QString("camlink"));
    }
    void thumbnailPastTheLastFrameShowsTheLastOne() {
        // Past a video's last frame ffmpeg finds nothing, which left the filmstrip
        // blank at the end. At a frame a second the last of 3 s is at 2 s; at one
        // every 5 s, the last of 10 s is at 5 s, too far back for a second's step.
        QTemporaryDir dir;
        auto video=[&](const QString &name,const QString &rate,int duration) {
            const auto path=dir.filePath(name); QProcess p;
            p.start("ffmpeg",{"-v","error","-f","lavfi","-i",QString("testsrc=size=32x32:rate=%1:duration=%2").arg(rate).arg(duration),"-pix_fmt","yuv420p",path});
            return p.waitForFinished(20000) && p.exitCode()==0 ? path : QString();
        };
        const auto perSecond=video("slow.mp4","1",3), perFive=video("slower.mp4","1/5",10);
        QVERIFY(!perSecond.isEmpty() && !perFive.isEmpty());
        const auto last=media::thumbnail(perSecond,2.0,36);
        QVERIFY(!last.isNull()); QVERIFY(media::thumbnail(perSecond,1.0,36)!=last);
        QCOMPARE(media::thumbnail(perSecond,2.9,36),last);
        QCOMPARE(media::thumbnail(perFive,9.9,36),media::thumbnail(perFive,5.0,36));
        QVERIFY(media::thumbnail(perFive,9.9,36)!=media::thumbnail(perFive,0.0,36));
        // Malformed image provider IDs return null instead of defaulting to index 0.
        auto store=std::make_shared<ThumbStore>();
        QImage marker(4,4,QImage::Format_RGB32); marker.fill(Qt::red);
        store->reset({marker});
        ThumbProvider provider(store);
        QVERIFY(!provider.requestImage("1/0",nullptr,{}).isNull());
        QVERIFY(provider.requestImage("1/notanumber",nullptr,{}).isNull());
    }
    void liveTheme() {
        QTemporaryDir d; QDir root(d.path()); root.mkpath("current"); root.mkpath("one"); root.mkpath("two");
        auto write=[](const QString &p,const QByteArray &data) { QFile f(p); if (!f.open(QIODevice::WriteOnly)) return false; return f.write(data)==data.size(); };
        QVERIFY(write(d.filePath("one/colors.toml"),"accent = '#123456' # comment\n"));
        QVERIFY(write(d.filePath("two/colors.toml"),"mode = \"light\"\naccent = \"#fefefe\"\n"));
        QVERIFY(QFile::link(d.filePath("one"),d.filePath("current/theme")));
        Theme theme(d.filePath("current")); QCOMPARE(theme.accent(),QString("#123456")); QCOMPARE(theme.foreground(),QString("white")); QVERIFY(!theme.light());
        QVERIFY(QFile::remove(d.filePath("current/theme"))); QVERIFY(QFile::link(d.filePath("two"),d.filePath("current/theme")));
        QTRY_COMPARE(theme.accent(),QString("#fefefe")); QCOMPARE(theme.foreground(),QString("black")); QVERIFY(theme.light());
        QVERIFY(write(d.filePath("two/colors.toml"),"accent = '#333333'\n")); QTRY_COMPARE(theme.accent(),QString("#333333")); QVERIFY(!theme.light());
        QVERIFY(QFile::remove(d.filePath("two/colors.toml"))); QTRY_COMPARE(theme.accent(),QString("#FFD60A"));
    }
    void liveRounding() {
        QTemporaryDir directory;
        const auto response=directory.filePath("response.json"), command=directory.filePath("hyprctl");
        auto write=[](const QString &path,const QByteArray &data) { QFile f(path); return f.open(QIODevice::WriteOnly) && f.write(data)==data.size(); };
        QVERIFY(write(command, "#!/bin/sh\ncat '" + response.toUtf8() + "'\n"));
        QVERIFY(QFile::setPermissions(command,QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner));
        QVERIFY(write(response,"{\"int\":0}"));
        Theme theme(directory.path(),nullptr,command);
        QCOMPARE(theme.radius(),0);
        QVERIFY(write(response,"{\"int\":6}")); QTRY_COMPARE(theme.radius(),6);
        QVERIFY(write(response,"{\"int\":0}")); QTRY_COMPARE(theme.radius(),0);
        QVERIFY(write(response,"{\"int\":8}")); QTRY_COMPARE(theme.radius(),8);
        QVERIFY(write(response,"unavailable")); QTest::qWait(1200); QCOMPARE(theme.radius(),8);
    }
    void translatorFollowsTheLanguageFile() {
        QTemporaryDir dir;
        // A Translator sets the application's locale and direction; put them back however the test ends.
        const auto restore=qScopeGuard([locale=QLocale(),direction=QGuiApplication::layoutDirection()] { QLocale::setDefault(locale); QGuiApplication::setLayoutDirection(direction); });
        auto write=[](const QString &path,const QByteArray &data) { QFile f(path); return f.open(QIODevice::WriteOnly) && f.write(data)==data.size(); };
        Translator english(dir.filePath("language"),dir.path());
        QCOMPARE(english.language(),QString("en")); QVERIFY(english.translate("Backend","Save").isNull());
        QVERIFY(write(dir.filePath("language"),"pt-BR\n"));
        QVERIFY(write(dir.filePath("pt.json"),R"({"Save": "Guardar", "Retry": "Tentar de novo"})"));
        QVERIFY(write(dir.filePath("pt-BR.json"),R"({"Save": "Salvar"})"));
        Translator translator(dir.filePath("language"),dir.path());
        QCOMPARE(translator.language(),QString("pt-BR"));
        QCOMPARE(translator.translate("Backend","Save"),QString("Salvar"));
        QCOMPARE(translator.translate("Backend","Retry"),QString("Tentar de novo"));
        QVERIFY(translator.translate("Backend","Quit").isNull());
        QVERIFY(write(dir.filePath("language"),"da\n")); QTRY_COMPARE(translator.language(),QString("da"));
        QVERIFY(translator.translate("Backend","Save").isNull());
        // A first pick can create Omarchy's config directory, too.
        const QString later=dir.filePath("config/omarchy/language");
        Translator fresh(later,dir.path());
        QCOMPARE(fresh.language(),QString("en"));
        QVERIFY(QDir().mkpath(QFileInfo(later).absolutePath()));
        QVERIFY(write(later,"pt\n")); QTRY_COMPARE(fresh.language(),QString("pt"));
        QCOMPARE(fresh.translate("Backend","Retry"),QString("Tentar de novo"));
    }
    void translatorPicksPluralFormsByCatalog() {
        QTemporaryDir dir;
        // A Translator sets the application's locale and direction; put them back however the test ends.
        const auto restore=qScopeGuard([locale=QLocale(),direction=QGuiApplication::layoutDirection()] { QLocale::setDefault(locale); QGuiApplication::setLayoutDirection(direction); });
        auto write=[](const QString &path,const QByteArray &data) { QFile f(path); return f.open(QIODevice::WriteOnly) && f.write(data)==data.size(); };
        QVERIFY(write(dir.filePath("language"),"ru\n"));
        QVERIFY(write(dir.filePath("en.json"),R"({"%n clips": {"one": "%n clip", "other": "%n clips"}, "%n takes": {"one": "%n take", "other": "%n takes"}})"));
        QVERIFY(write(dir.filePath("ru.json"),R"({"%n clips": {"one": "%n клип", "few": "%n клипа", "many": "%n клипов", "other": "%n клипа"}})"));
        Translator translator(dir.filePath("language"),dir.path());
        QCOMPARE(translator.translate("EditBar","%n clips",nullptr,21),QString("%n клип"));
        QCOMPARE(translator.translate("EditBar","%n clips",nullptr,25),QString("%n клипов"));
        // A counted string Russian lacks falls back to English with English rules: 21 is "one" in Russian, plural in English.
        QCOMPARE(translator.translate("EditBar","%n takes",nullptr,21),QString("%n takes"));
        QCOMPARE(translator.translate("EditBar","%n takes",nullptr,1),QString("%n take"));
    }
    void realEncoding_data() { QTest::addColumn<bool>("sound"); QTest::newRow("silent")<<false; QTest::newRow("audio")<<true; }
    void realEncoding() {
        QFETCH(bool,sound);
        QTemporaryDir directory;
        Writer writer; QSignalSpy ended(&writer,&Writer::finished), errors(&writer,&Writer::failed);
        QAudioFormat a; if(sound) { a.setSampleRate(48000); a.setChannelCount(1); a.setSampleFormat(QAudioFormat::Int16); }
        QVideoFrameFormat format(QSize(320,240),QVideoFrameFormat::Format_BGRA8888);
        QVERIFY(Writer::supported(sound));
        QVERIFY(writer.start(directory.filePath("take.mp4"),format,30,a,0));
        // Two one-second intervals, separated by a ten-second pause in capture time.
        for(int interval=0;interval<2;++interval) {
            if(interval) {
                writer.pause(1000000);
                QImage rehearsal(320,240,QImage::Format_RGB32); rehearsal.fill(Qt::green);
                writer.video(QVideoFrame(rehearsal),5000000);
                if(sound) writer.audio(QByteArray(1600*2,char(127)),5000000);
                writer.resume(11000000);
            }
            for(int i=0;i<30;++i) {
                const qint64 t=interval*11000000LL+i*1000000LL/30;
                QImage image(320,240,QImage::Format_RGB32); image.fill(interval?Qt::blue:Qt::red);
                QVideoFrame original(image); original.setStartTime(t+123);
                writer.video(original,t);
                QCOMPARE(original.startTime(),t+123);
                if(sound && (interval || i>=6)) {
                    QByteArray bytes(1600*2,Qt::Uninitialized); auto *samples=reinterpret_cast<qint16*>(bytes.data());
                    for(int j=0;j<1600;++j) samples[j]=qint16(8000*std::sin((i*1600+j)*2*3.141592653589793*440/48000));
                    writer.audio(bytes,t);
                }
                QTest::qWait(35);
            }
        }
        writer.finish(); QTRY_VERIFY_WITH_TIMEOUT(ended.count()>0,15000);
        QVERIFY2(errors.isEmpty(),errors.isEmpty()?"":qPrintable(errors.first().first().toString()));
        const auto normalization=media::normalizeMp4(directory.filePath("take.mp4"),30);
        QVERIFY2(normalization.isEmpty(),qPrintable(normalization));
        auto p=media::probe(directory.filePath("take.mp4")); QVERIFY2(p.ok,qPrintable(p.error));
        QCOMPARE(p.size,QSize(320,240)); QCOMPARE(p.audio,sound);
        QVERIFY2(p.duration>1.8 && p.duration<2.2,qPrintable(QString::number(p.duration)));
        QProcess decode; decode.start("ffmpeg",{"-v","error","-i",directory.filePath("take.mp4"),"-f","null","-"});
        QVERIFY(decode.waitForFinished(10000)); QCOMPARE(decode.exitCode(),0);
        const auto decodeErrors=decode.readAllStandardError();
        QVERIFY2(decodeErrors.isEmpty(),decodeErrors.constData());
        QProcess streams; streams.start("ffprobe",{"-v","error","-show_streams","-of","json",directory.filePath("take.mp4")});
        QVERIFY(streams.waitForFinished());
        for(const auto &entry:QJsonDocument::fromJson(streams.readAllStandardOutput()).object()["streams"].toArray()) {
            auto stream=entry.toObject();
            const double duration=stream["duration"].toString().toDouble();
            QVERIFY2(std::abs(duration-2)<.08,qPrintable(QString::number(duration)));
            if(stream["codec_type"]=="video") QCOMPARE(stream["nb_frames"].toString().toInt(),60);
        }
        if(sound) {
            QProcess pcm; pcm.start("ffmpeg",{"-v","error","-i",directory.filePath("take.mp4"),"-vn","-ac","1","-ar","48000","-f","s16le","-"});
            QVERIFY(pcm.waitForFinished()); auto bytes=pcm.readAllStandardOutput();
            QVERIFY(bytes.size()>48000*2);
            // The initial 200 ms without microphone callbacks is real silence,
            // rather than shifting the entire audio track ahead of the video.
            QVERIFY(media::peak(bytes.left(4800*2),a)<.01);
            QVERIFY(media::peak(bytes.mid(16000*2,4800*2),a)>.1);
            QVERIFY(QFile::copy(directory.filePath("take.mp4"),fixture.filePath("fixture.mp4")));
        }
    }
    void recoveryAndSave() {
        const auto directory=leaveTake("00000000-0000-0000-0000-000000000001",fixture.filePath("fixture.mp4"));
        QVERIFY(!directory.isEmpty());
        const auto original=directory+"/take.mp4";
        auto *picker=new FakePicker;
        Backend backend(picker,false);
        // Launching finds the interrupted take and reopens it for editing.
        QTRY_COMPARE(backend.state(),QString("finished"));
        QCOMPARE(backend.clip().toLocalFile(),original);
        QVERIFY(backend.message().startsWith("Recovered")); QVERIFY(backend.unsaved());
        {
            // Another Monologue leaves a take that is still in use alone.
            Backend other(new FakePicker,false); QTest::qWait(300);
            QVERIFY(other.clip().isEmpty()); QVERIFY(QFile::exists(original));
        }
        backend.save(); QVERIFY(backend.dialogOpen()); picker->cancel(); QVERIFY(!backend.dialogOpen());
        QCOMPARE(backend.state(),QString("finished")); QVERIFY(QFile::exists(original));
        const auto saved=fixture.filePath("saved clip");
        backend.save(); picker->choose(QUrl::fromLocalFile(saved));
        QTRY_COMPARE(backend.state(),QString("finished"));
        QVERIFY2(backend.message().startsWith("Saved to"),qPrintable(backend.message()));
        QVERIFY(QFile::exists(saved+".mp4")); QVERIFY(QFile::exists(original)); QVERIFY(!backend.unsaved());
        QSignalSpy overwrite(&backend,&Backend::overwriteRequested);
        backend.save(); picker->choose(QUrl::fromLocalFile(saved));
        QCOMPARE(overwrite.count(),1); QVERIFY(backend.dialogOpen()); backend.confirmOverwrite(false);
        QVERIFY(!backend.dialogOpen());
        backend.save(); picker->choose(QUrl::fromLocalFile(saved)); backend.confirmOverwrite(true);
        QTRY_COMPARE(backend.state(),QString("finished")); QVERIFY(backend.message().startsWith("Saved to"));
        backend.save(); picker->choose(QUrl::fromLocalFile(fixture.filePath("missing/fail.mp4")));
        QTRY_COMPARE(backend.state(),QString("finished")); QVERIFY(backend.message().startsWith("Could not save"));
        // Leaving a take deletes its folder, so saving into it is refused.
        backend.save(); picker->choose(QUrl::fromLocalFile(directory+"/copy.mp4"));
        QVERIFY(backend.message().startsWith("Could not save")); QVERIFY(!QFile::exists(directory+"/copy.mp4"));
        // Save remembers its folder.
        backend.save(); QCOMPARE(QFileInfo(picker->suggestion.toLocalFile()).absolutePath(),fixture.path()); picker->cancel();
        backend.discardCurrent(); QVERIFY(!QDir(directory).exists()); QVERIFY(QFile::exists(saved+".mp4"));
        QVERIFY(backend.clip().isEmpty()); QVERIFY(!backend.takeActive());
    }
    void editingAndExport() {
        const auto directory=leaveTake("00000000-0000-0000-0000-000000000002",fixture.filePath("fixture.mp4"));
        QVERIFY(!directory.isEmpty());
        auto *picker=new FakePicker;
        Backend backend(picker,false);
        QTRY_COMPARE(backend.state(),QString("finished"));
        QTRY_COMPARE_WITH_TIMEOUT(backend.thumbnails()->ready(),Thumbnails::Count,20000);
        QVERIFY(!backend.thumbnails()->store()->get(0).isNull() && backend.thumbnails()->store()->get(0).height()==90);
        const double d=backend.duration();
        QVERIFY(!backend.canUndo()); QCOMPARE(backend.clips().size(),1);
        auto clip=[&](int i,const char *edge) { return backend.clips()[i].toMap()[edge].toDouble(); };
        // Split, then drag the first clip's end and the second's start apart: one undo step per drag.
        backend.split(0.5); backend.split(1.5); QCOMPARE(backend.clips().size(),3);
        backend.split(1.55); QCOMPARE(backend.clips().size(),3);
        backend.removeClip(1); QCOMPARE(backend.clips().size(),2);
        QVERIFY(std::abs(backend.keptDuration()-(d-1))<.001);
        backend.undo(); QCOMPARE(backend.clips().size(),3);
        backend.beginGesture(); backend.setClip(1,0.4,1.5); backend.setClip(1,0.8,1.5); backend.endGesture();
        // Clips never overlap their neighbours.
        QCOMPARE(clip(1,"start"),0.8);
        backend.setClip(0,0,1); QCOMPARE(clip(0,"end"),0.8);
        backend.undo(); backend.undo(); QCOMPARE(clip(1,"start"),0.5); QVERIFY(backend.canUndo());
        backend.redo(); QCOMPARE(clip(1,"start"),0.8);
        backend.joinClips(0); QCOMPARE(backend.clips().size(),2); QCOMPARE(clip(0,"end"),1.5);
        backend.undo();
        // The middle clip goes: 0–0.5 and 1.5–end survive.
        backend.removeClip(1);
        backend.removeClip(0); backend.removeClip(0); QCOMPARE(backend.clips().size(),1);
        backend.undo(); QCOMPARE(backend.clips().size(),2);
        const auto kept=backend.keptDuration();
        QVERIFY(std::abs(kept-(d-1))<.001);
        // Exporting reserves its own temporary file, never one that happens to be there.
        const auto bystander=fixture.filePath(".edited.monologue-partial.mp4");
        { QFile f(bystander); QVERIFY(f.open(QIODevice::WriteOnly)); f.write("mine"); }
        const auto saved=fixture.filePath("edited.mp4");
        QVERIFY(backend.unsaved());
        backend.save(); picker->choose(QUrl::fromLocalFile(saved));
        QCOMPARE(backend.state(),QString("saving"));
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(),QString("finished"),30000);
        QVERIFY2(backend.message().startsWith("Saved to"),qPrintable(backend.message()));
        { QFile f(bystander); QVERIFY(f.open(QIODevice::ReadOnly)); QCOMPARE(f.readAll(),QByteArray("mine")); }
        QVERIFY(QDir(fixture.path()).entryList({".edited-*"},QDir::Hidden|QDir::Files).isEmpty());
        // Saved as it stands until the next edit; undoing that edit makes it saved again.
        QVERIFY(!backend.unsaved());
        backend.split(backend.duration()-.25); QVERIFY(backend.unsaved());
        backend.undo(); QVERIFY(!backend.unsaved());
        const auto p=media::probe(saved); QVERIFY2(p.ok,qPrintable(p.error));
        QVERIFY(p.audio); QCOMPARE(p.size,QSize(320,240));
        QVERIFY2(std::abs(p.duration-kept)<.1,qPrintable(QString("%1 vs %2").arg(p.duration).arg(kept)));
        // The first half second is red and what follows the cut is blue.
        QProcess pixels;
        pixels.start("ffmpeg",{"-v","error","-i",saved,"-an","-vf","scale=1:1","-pix_fmt","rgb24","-f","rawvideo","-"});
        QVERIFY(pixels.waitForFinished()); const auto rgb=pixels.readAllStandardOutput();
        QVERIFY(rgb.size()>=6);
        QVERIFY(quint8(rgb[0])>180 && quint8(rgb[2])<80);
        QVERIFY(quint8(rgb[rgb.size()-3])<80 && quint8(rgb[rgb.size()-1])>180);
        // Leaving the editor deletes the take.
        backend.closeTake(); QVERIFY(!QDir(directory).exists()); QVERIFY(QFile::exists(saved));
        QVERIFY(backend.clip().isEmpty()); QVERIFY(!backend.unsaved()); QCOMPARE(backend.duration(),0.0);
    }
    void writerFailureAlwaysFinishesOnce() {
        QTemporaryDir directory;
        Writer writer; QSignalSpy ended(&writer,&Writer::finished), errors(&writer,&Writer::failed);
        writer.start(directory.filePath("missing/take.mp4"),
                     QVideoFrameFormat(QSize(320,240),QVideoFrameFormat::Format_BGRA8888),30,QAudioFormat(),0);
        QImage image(320,240,QImage::Format_RGB32); image.fill(Qt::black);
        writer.video(QVideoFrame(image),0);
        QTRY_VERIFY_WITH_TIMEOUT(!errors.isEmpty(),10000);
        QTRY_VERIFY_WITH_TIMEOUT(!ended.isEmpty(),10000);
        QTest::qWait(100);
        QCOMPARE(ended.count(),1);
    }
    void writerTimeoutUnblocksStalledStop() {
        QTemporaryDir directory;
        Writer writer; QSignalSpy ended(&writer,&Writer::finished), errors(&writer,&Writer::failed);
        auto *recorder=writer.findChild<QMediaRecorder*>(); QVERIFY(recorder);
        auto *flushTimeout=writer.findChild<QTimer*>("flushTimeout"); QVERIFY(flushTimeout);
        bool finishedBeforeStop=false;
        connect(&writer,&Writer::finished,&writer,[&] { finishedBeforeStop=recorder->recorderState()!=QMediaRecorder::StoppedState; });
        QVERIFY(writer.start(directory.filePath("stalled.mp4"),
                             QVideoFrameFormat(QSize(320,240),QVideoFrameFormat::Format_BGRA8888),30,QAudioFormat(),0));
        QImage image(320,240,QImage::Format_RGB32); image.fill(Qt::black);
        writer.video(QVideoFrame(image),0);
        QTRY_COMPARE_WITH_TIMEOUT(recorder->recorderState(),QMediaRecorder::RecordingState,5000);
        // Fire the flush timeout while the recorder has not reached StoppedState.
        flushTimeout->start(1);
        QTRY_COMPARE(errors.count(),1);
        QCOMPARE(ended.count(),1);
        QVERIFY(writer.timedOut());
        QVERIFY(finishedBeforeStop);
        // The recorder's eventual StoppedState transition must not emit finished() a second time.
        QTRY_COMPARE_WITH_TIMEOUT(recorder->recorderState(),QMediaRecorder::StoppedState,10000);
        QTest::qWait(50);
        QCOMPARE(ended.count(),1);
    }
    void mirrorIsOnUntilTurnedOff() {
        {
            Backend backend(new FakePicker,false);
            QVERIFY(backend.mirror());
            QSignalSpy changed(&backend,&Backend::mirrorChanged);
            backend.setMirror(false); backend.setMirror(false);
            QVERIFY(!backend.mirror()); QCOMPARE(changed.count(),1);
        }
        {
            Backend backend(new FakePicker,false);
            QVERIFY(!backend.mirror());
            backend.setMirror(true);
        }
        Backend backend(new FakePicker,false);
        QVERIFY(backend.mirror());
    }
    void leavingDeletesTake() {
        auto directory=leaveTake("00000000-0000-0000-0000-000000000003",fixture.filePath("fixture.mp4"));
        {
            Backend backend(new FakePicker,false);
            QTRY_COMPARE(backend.state(),QString("finished"));
            backend.newRecording();
            QVERIFY(!QDir(directory).exists()); QVERIFY(backend.clip().isEmpty());
        }
        // Discard and quit, confirmed after the take already stopped by itself, closes at once.
        directory=leaveTake("00000000-0000-0000-0000-000000000004",fixture.filePath("fixture.mp4"));
        Backend backend(new FakePicker,false);
        QTRY_COMPARE(backend.state(),QString("finished"));
        QSignalSpy closing(&backend,&Backend::safeToClose);
        backend.discardAndClose();
        QCOMPARE(closing.count(),1); QVERIFY(!QDir(directory).exists());
    }
    void unrecoverableTakeIsCleared() {
        const auto directory=QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation)+"/recordings/00000000-0000-0000-0000-000000000005";
        QVERIFY(QDir().mkpath(directory));
        { QFile f(directory+"/take.mp4"); QVERIFY(f.open(QIODevice::WriteOnly)); f.write("not a video"); }
        Backend backend(new FakePicker,false);
        QTRY_COMPARE(backend.state(),QString("unavailable"));
        QVERIFY(backend.message().contains("could not be recovered"));
        QVERIFY(!QDir(directory).exists());
    }
    void staleTakeIsNotRecovered() {
        const auto directory=leaveTake("00000000-0000-0000-0000-000000000007",fixture.filePath("fixture.mp4"));
        QVERIFY(!directory.isEmpty());
        { QFile f(directory+"/take.mp4"); QVERIFY(f.open(QIODevice::ReadWrite)); QVERIFY(f.setFileTime(QDateTime::currentDateTime().addSecs(-3601),QFileDevice::FileModificationTime)); }
        Backend backend(new FakePicker,false);
        QTRY_VERIFY(!QDir(directory).exists());
        QVERIFY(backend.clip().isEmpty()); QVERIFY(backend.message().isEmpty());
    }
    void tinyTakeKeepsItsClip() {
        QTemporaryDir source;
        QProcess encode;
        encode.start("ffmpeg",{"-v","error","-f","lavfi","-i","color=red:s=64x64:r=30:d=0.04","-c:v","libx264","-pix_fmt","yuv420p",source.filePath("tiny.mp4")});
        QVERIFY(encode.waitForFinished(20000)); QCOMPARE(encode.exitCode(),0);
        const auto directory=leaveTake("00000000-0000-0000-0000-000000000006",source.filePath("tiny.mp4"));
        Backend backend(new FakePicker,false);
        QTRY_COMPARE(backend.state(),QString("finished"));
        QVERIFY(backend.duration()<edit::minimumClip);
        // Pressing and releasing a handle must not drop the take's only clip.
        backend.beginGesture(); backend.endGesture();
        QCOMPARE(backend.clips().size(),1);
        backend.closeTake();
    }
    void jitteryCameraKeepsEveryFrame() {
        // A 30 fps camera whose frames fall midway between output slots, with
        // the alternating 28/36 ms intervals real webcams show.
        QTemporaryDir directory;
        const auto path=directory.filePath("jitter.mp4");
        Writer writer; QSignalSpy ended(&writer,&Writer::finished), errors(&writer,&Writer::failed);
        QVERIFY(writer.start(path,QVideoFrameFormat(QSize(320,240),QVideoFrameFormat::Format_BGRA8888),30,QAudioFormat(),0));
        QImage image(320,240,QImage::Format_RGB32); image.fill(Qt::gray);
        qint64 captured=15000;
        for(int i=0;i<60;++i) {
            writer.video(QVideoFrame(image),captured);
            const qint64 step=(i%3==2)?28000:36000;
            captured+=step;
            QTest::qWait(int(step/1000));
        }
        writer.finish(); QTRY_VERIFY_WITH_TIMEOUT(!ended.isEmpty(),15000);
        QVERIFY2(errors.isEmpty(),errors.isEmpty()?"":qPrintable(errors.first().first().toString()));
        QProcess streams; streams.start("ffprobe",{"-v","error","-select_streams","v:0","-show_entries","stream=nb_frames","-of","csv=p=0",path});
        QVERIFY(streams.waitForFinished());
        QCOMPARE(streams.readAllStandardOutput().trimmed().toInt(),60);
    }
    void stoppingAddsNoFrameAfterTheTake() {
        // Finishing repeats the last camera frame to fill the take's final slot.
        // That repeat must never move into a later slot, past where the take ends.
        QTemporaryDir directory;
        const auto path=directory.filePath("tail.mp4");
        Writer writer; QSignalSpy ended(&writer,&Writer::finished), errors(&writer,&Writer::failed);
        QVERIFY(writer.start(path,QVideoFrameFormat(QSize(320,240),QVideoFrameFormat::Format_BGRA8888),30,QAudioFormat(),0));
        QImage image(320,240,QImage::Format_RGB32); image.fill(Qt::gray);
        // The first frame opens the encoder; give it that moment before the rest arrive.
        writer.video(QVideoFrame(image),0); QTest::qWait(300);
        for(int i=1;i<29;++i) { writer.video(QVideoFrame(image),qRound64(i*1000000.0/30)); QTest::qWait(33); }
        writer.video(QVideoFrame(image),974000); QTest::qWait(33);
        writer.pause(1009000); writer.finish(); QTRY_VERIFY_WITH_TIMEOUT(!ended.isEmpty(),15000);
        QVERIFY2(errors.isEmpty(),errors.isEmpty()?"":qPrintable(errors.first().first().toString()));
        QProcess streams; streams.start("ffprobe",{"-v","error","-select_streams","v:0","-count_frames","-show_entries","stream=nb_read_frames","-of","csv=p=0",path});
        QVERIFY(streams.waitForFinished());
        QCOMPARE(streams.readAllStandardOutput().trimmed().toInt(),30);
    }
    void jpegFramesRecordAs420() {
        // Webcams send their largest modes as 4:2:2 MJPEG. Recording them as
        // RGB made Qt pick a 12-bit 4:4:4 target that NVENC rejects, leaving
        // software x264 at 4:4:4, too slow at 4K. They must arrive as 4:2:0.
        QTemporaryDir directory;
        const auto jpegPath=directory.filePath("frame.jpg"), path=directory.filePath("jpeg.mp4");
        QProcess encode;
        encode.start("ffmpeg",{"-v","error","-f","lavfi","-i","color=red:s=320x240","-frames:v","1","-pix_fmt","yuvj422p",jpegPath});
        QVERIFY(encode.waitForFinished(20000)); QCOMPARE(encode.exitCode(),0);
        QFile file(jpegPath); QVERIFY(file.open(QIODevice::ReadOnly));
        const auto jpeg=file.readAll();
        const auto frame=[&] { return QVideoFrame(std::make_unique<JpegBuffer>(jpeg,QSize(320,240))); };
        Writer writer; QSignalSpy ended(&writer,&Writer::finished), errors(&writer,&Writer::failed);
        QVERIFY(writer.start(path,frame().surfaceFormat(),30,QAudioFormat(),0));
        for(int i=0;i<15;++i) { writer.video(frame(),qRound64(i*1000000.0/30)); QTest::qWait(33); }
        writer.pause(500000); writer.finish(); QTRY_VERIFY_WITH_TIMEOUT(!ended.isEmpty(),15000);
        QVERIFY2(errors.isEmpty(),errors.isEmpty()?"":qPrintable(errors.first().first().toString()));
        QProcess probe;
        probe.start("ffprobe",{"-v","error","-select_streams","v:0","-show_entries","stream=pix_fmt,width,height","-of","csv=p=0",path});
        QVERIFY(probe.waitForFinished()); QCOMPARE(probe.exitCode(),0);
        const auto stream=QString::fromUtf8(probe.readAllStandardOutput()).trimmed();
        QVERIFY2(stream.startsWith("320,240,yuv") && stream.endsWith("420p"),qPrintable(stream));
        QProcess pixels;
        pixels.start("ffmpeg",{"-v","error","-i",path,"-frames:v","1","-vf","scale=1:1","-pix_fmt","rgb24","-f","rawvideo","-"});
        QVERIFY(pixels.waitForFinished()); QCOMPARE(pixels.exitCode(),0);
        const auto rgb=pixels.readAllStandardOutput(); QCOMPARE(rgb.size(),3);
        QVERIFY2(quint8(rgb[0])>200 && quint8(rgb[1])<60 && quint8(rgb[2])<60,qPrintable(rgb.toHex()));
    }
    void directRgbFormatsRecordCorrectColors() {
        // Every 32-bit RGB layout maps directly to 4:2:0 without copying through QImage;
        // a three-channel colour catches any swapped R/G/B offsets, plus padded stride and premultiplied fallback.
        struct Case { QVideoFrameFormat::PixelFormat format; uchar px[4]; };
        const Case cases[]{
            {QVideoFrameFormat::Format_BGRA8888, {20,128,240,255}},
            {QVideoFrameFormat::Format_BGRX8888, {20,128,240,0}},
            {QVideoFrameFormat::Format_RGBA8888, {240,128,20,255}},
            {QVideoFrameFormat::Format_RGBX8888, {240,128,20,0}},
            {QVideoFrameFormat::Format_ARGB8888, {255,240,128,20}},
            {QVideoFrameFormat::Format_XRGB8888, {0,240,128,20}},
            {QVideoFrameFormat::Format_ABGR8888, {255,20,128,240}},
            {QVideoFrameFormat::Format_XBGR8888, {0,20,128,240}},
            {QVideoFrameFormat::Format_ARGB8888_Premultiplied, {255,240,128,20}},
        };
        class PaddedBuffer : public QAbstractVideoBuffer {
        public:
            PaddedBuffer(QSize size, QVideoFrameFormat::PixelFormat fmt, const uchar px[4])
                : m_format(size, fmt), m_stride(size.width()*4+32), m_bytes(qsizetype(m_stride)*size.height(), char(0x55)) {
                for(int y=0;y<size.height();++y)
                    for(int x=0;x<size.width();++x) std::memcpy(m_bytes.data()+qsizetype(y)*m_stride+x*4, px, 4);
            }
            QVideoFrameFormat format() const override { return m_format; }
            MapData map(QVideoFrame::MapMode) override {
                MapData d; d.planeCount=1; d.data[0]=reinterpret_cast<uchar*>(m_bytes.data());
                d.bytesPerLine[0]=m_stride; d.dataSize[0]=int(m_bytes.size()); return d;
            }
        private:
            QVideoFrameFormat m_format;
            int m_stride;
            QByteArray m_bytes;
        };
        QTemporaryDir directory;
        auto checkFrame=[&](const QVideoFrame &frame, const QString &name) {
            QCOMPARE(frame.toImage().pixelColor(0,0),QColor(240,128,20));
            const auto path=directory.filePath(name);
            Writer writer; QSignalSpy ended(&writer,&Writer::finished), errors(&writer,&Writer::failed);
            QVERIFY(writer.start(path,frame.surfaceFormat(),30,QAudioFormat(),0));
            for(int i=0;i<3;++i) { writer.video(frame,qRound64(i*1000000.0/30)); QTest::qWait(33); }
            writer.pause(120000); writer.finish(); QTRY_VERIFY_WITH_TIMEOUT(!ended.isEmpty(),15000);
            QVERIFY2(errors.isEmpty(),errors.isEmpty()?"":qPrintable(errors.first().first().toString()));
            QProcess pixels;
            pixels.start("ffmpeg",{"-v","error","-i",path,"-frames:v","1","-vf","scale=1:1","-pix_fmt","rgb24","-f","rawvideo","-"});
            QVERIFY(pixels.waitForFinished()); QCOMPARE(pixels.exitCode(),0);
            const auto rgb=pixels.readAllStandardOutput(); QCOMPARE(rgb.size(),3);
            QVERIFY2(quint8(rgb[0])>200 && quint8(rgb[1])>90 && quint8(rgb[1])<170 && quint8(rgb[2])<60,
                     qPrintable(QString("%1: %2").arg(name,QString::fromLatin1(rgb.toHex()))));
        };
        for(int c=0;c<int(std::size(cases));++c) {
            QVideoFrameFormat fmt(QSize(64,64),cases[c].format);
            QVideoFrame frame(fmt); QVERIFY(frame.map(QVideoFrame::WriteOnly));
            for(int y=0;y<64;++y) {
                auto *row=frame.bits(0)+y*frame.bytesPerLine(0);
                for(int x=0;x<64;++x) std::memcpy(row+x*4,cases[c].px,4);
            }
            frame.unmap();
            checkFrame(frame,QString("rgb-%1.mp4").arg(c));
        }
        checkFrame(QVideoFrame(std::make_unique<PaddedBuffer>(QSize(64,64),QVideoFrameFormat::Format_BGRA8888,cases[0].px)),
                   "rgb-padded.mp4");
    }
    void relabelledCameraRecordsItsColorSpace() {
        // A Cam Link sends packed 4:2:2 that Qt labels BT.601; once relabelled from
        // the driver's BT.709, the 4:2:0 recording must carry BT.709 too.
        QTemporaryDir directory;
        const auto path=directory.filePath("709.mp4");
        QVideoFrameFormat yuyv(QSize(320,240),QVideoFrameFormat::Format_YUYV);
        auto bt709=yuyv; bt709.setColorSpace(QVideoFrameFormat::ColorSpace_BT709);
        QAudioFormat audio; audio.setSampleRate(48000); audio.setChannelCount(1); audio.setSampleFormat(QAudioFormat::Int16);
        Writer writer; QSignalSpy ended(&writer,&Writer::finished), errors(&writer,&Writer::failed);
        QVERIFY(writer.start(path,bt709,30,audio,0));
        for(int i=0;i<30;++i) {
            QVideoFrame frame(yuyv); QVERIFY(frame.map(QVideoFrame::WriteOnly));
            for(int y=0;y<240;++y) { auto *row=frame.bits(0)+y*frame.bytesPerLine(0); for(int x=0;x<320*2;x+=4) { row[x]=row[x+2]=128; row[x+1]=60; row[x+3]=200; } }
            frame.unmap();
            writer.video(media::withFormat(frame,bt709),qRound64(i*1000000.0/30));
            writer.audio(QByteArray(1600*2,0),qRound64(i*1000000.0/30));
            QTest::qWait(33);
        }
        writer.finish(); QTRY_VERIFY_WITH_TIMEOUT(!ended.isEmpty(),15000);
        QVERIFY2(errors.isEmpty(),errors.isEmpty()?"":qPrintable(errors.first().first().toString()));
        QProcess probe; probe.start("ffprobe",{"-v","error","-select_streams","v:0","-show_entries","stream=pix_fmt,color_space","-of","csv=p=0",path});
        QVERIFY(probe.waitForFinished());
        QCOMPARE(QString::fromUtf8(probe.readAllStandardOutput()).trimmed(),QString("yuv420p,bt709"));
    }
    void planarYuv420RecordsAsNv12() {
        // Planar 4:2:0 frames (YUV420P and YV12) must convert to NV12 so VA-API
        // encoders accept them, preserving colour metadata and non-grey chroma.
        struct Case { QVideoFrameFormat::PixelFormat format; bool swapChroma; const char *name; };
        const Case cases[]{
            {QVideoFrameFormat::Format_YUV420P, false, "yuv420p.mp4"},
            {QVideoFrameFormat::Format_YV12, true, "yv12.mp4"},
        };
        QTemporaryDir directory;
        for(const auto &c:cases) {
            const auto path=directory.filePath(c.name);
            QVideoFrameFormat format(QSize(320,240),c.format);
            format.setColorSpace(QVideoFrameFormat::ColorSpace_BT709);
            format.setColorRange(QVideoFrameFormat::ColorRange_Video);
            const auto makePlanar=[&] {
                QVideoFrame frame(format);
                if(frame.map(QVideoFrame::WriteOnly)) {
                    const int uPlane=c.swapChroma?2:1, vPlane=c.swapChroma?1:2;
                    for(int y=0;y<240;++y) std::memset(frame.bits(0)+qsizetype(y)*frame.bytesPerLine(0),128,320);
                    for(int y=0;y<120;++y) {
                        std::memset(frame.bits(uPlane)+qsizetype(y)*frame.bytesPerLine(uPlane),60,160);
                        std::memset(frame.bits(vPlane)+qsizetype(y)*frame.bytesPerLine(vPlane),200,160);
                    }
                    frame.unmap();
                }
                return frame;
            };
            {
                QVideoFrame source=makePlanar();
                QVERIFY(source.map(QVideoFrame::ReadOnly));
                QCOMPARE(source.planeCount(),3);
                source.unmap();
                QVideoFrame converted=Writer::prepareVideoFrame(source);
                QCOMPARE(converted.pixelFormat(),QVideoFrameFormat::Format_NV12);
                QCOMPARE(converted.surfaceFormat().colorSpace(),QVideoFrameFormat::ColorSpace_BT709);
                QCOMPARE(converted.surfaceFormat().colorRange(),QVideoFrameFormat::ColorRange_Video);
                QVERIFY(converted.map(QVideoFrame::ReadOnly));
                QCOMPARE(converted.planeCount(),2);
                QCOMPARE(converted.bytesPerLine(0),320);
                QCOMPARE(converted.bytesPerLine(1),320);
                QCOMPARE(converted.bits(0)[0],uchar(128));
                QCOMPARE(converted.bits(0)[qsizetype(239)*320+319],uchar(128));
                QCOMPARE(converted.bits(1)[0],uchar(60));
                QCOMPARE(converted.bits(1)[1],uchar(200));
                QCOMPARE(converted.bits(1)[qsizetype(119)*320+318],uchar(60));
                QCOMPARE(converted.bits(1)[qsizetype(119)*320+319],uchar(200));
                converted.unmap();
            }
            Writer writer; QSignalSpy ended(&writer,&Writer::finished), errors(&writer,&Writer::failed);
            QVERIFY(writer.start(path,format,30,QAudioFormat(),0));
            for(int i=0;i<10;++i) {
                writer.video(makePlanar(),qRound64(i*1000000.0/30));
                QTest::qWait(33);
            }
            writer.pause(333333); writer.finish(); QTRY_VERIFY_WITH_TIMEOUT(!ended.isEmpty(),15000);
            QVERIFY2(errors.isEmpty(),errors.isEmpty()?"":qPrintable(errors.first().first().toString()));
            const auto p=media::probe(path); QVERIFY2(p.ok,qPrintable(p.error));
            QCOMPARE(p.size,QSize(320,240)); QVERIFY(!p.audio);
            QProcess probe;
            probe.start("ffprobe",{"-v","error","-select_streams","v:0","-show_entries","stream=pix_fmt,color_space","-of","csv=p=0",path});
            QVERIFY(probe.waitForFinished()); QCOMPARE(probe.exitCode(),0);
            QCOMPARE(QString::fromUtf8(probe.readAllStandardOutput()).trimmed(),QString("yuv420p,bt709"));
            QProcess pixels;
            pixels.start("ffmpeg",{"-v","error","-i",path,"-frames:v","1","-vf","scale=1:1","-pix_fmt","rgb24","-f","rawvideo","-"});
            QVERIFY(pixels.waitForFinished()); QCOMPARE(pixels.exitCode(),0);
            const auto rgb=pixels.readAllStandardOutput(); QCOMPARE(rgb.size(),3);
            QVERIFY2(quint8(rgb[0])>200 && quint8(rgb[1])>60 && quint8(rgb[1])<160 && quint8(rgb[2])<40,
                     qPrintable(QString("%1: %2").arg(c.name,QString::fromLatin1(rgb.toHex()))));
        }
        // Frames already in NV12 pass through without re-converting.
        QVideoFrameFormat nv12Format(QSize(320,240),QVideoFrameFormat::Format_NV12);
        nv12Format.setColorSpace(QVideoFrameFormat::ColorSpace_BT709);
        nv12Format.setColorRange(QVideoFrameFormat::ColorRange_Video);
        QVideoFrame nv12(nv12Format);
        QVERIFY(nv12.map(QVideoFrame::WriteOnly));
        QCOMPARE(nv12.planeCount(),2);
        uchar *origY=nv12.bits(0), *origUv=nv12.bits(1);
        const int origYStride=nv12.bytesPerLine(0), origUvStride=nv12.bytesPerLine(1);
        for(int y=0;y<240;++y) std::memset(origY+qsizetype(y)*origYStride,128,320);
        for(int y=0;y<120;++y) {
            uchar *row=origUv+qsizetype(y)*origUvStride;
            for(int x=0;x<160;++x) { row[x*2]=60; row[x*2+1]=200; }
        }
        nv12.unmap();
        QVideoFrame passed=Writer::prepareVideoFrame(nv12);
        QCOMPARE(passed.pixelFormat(),QVideoFrameFormat::Format_NV12);
        QCOMPARE(passed.surfaceFormat().colorSpace(),QVideoFrameFormat::ColorSpace_BT709);
        QCOMPARE(passed.surfaceFormat().colorRange(),QVideoFrameFormat::ColorRange_Video);
        QVERIFY(passed.map(QVideoFrame::ReadOnly));
        QCOMPARE(passed.planeCount(),2);
        QCOMPARE(passed.bytesPerLine(0),origYStride);
        QCOMPARE(passed.bytesPerLine(1),origUvStride);
        QCOMPARE(passed.bits(0),origY);
        QCOMPARE(passed.bits(1),origUv);
        QCOMPARE(passed.bits(0)[0],uchar(128));
        QCOMPARE(passed.bits(1)[0],uchar(60));
        QCOMPARE(passed.bits(1)[1],uchar(200));
        passed.unmap();
    }
    void delayedCaptureStaysInSync() {
        QTemporaryDir directory;
        const auto path=directory.filePath("sync.mp4");
        QAudioFormat format; format.setSampleRate(48000); format.setChannelCount(1); format.setSampleFormat(QAudioFormat::Int16);
        Writer writer; QSignalSpy ended(&writer,&Writer::finished), errors(&writer,&Writer::failed);
        QVERIFY(writer.start(path,QVideoFrameFormat(QSize(320,240),QVideoFrameFormat::Format_BGRA8888),30,format,0));
        QImage first(320,240,QImage::Format_RGB32); first.fill(Qt::black); writer.video(QVideoFrame(first),0);
        int nextVideo=0, nextAudio=0;
        bool paused=false,resumed=false,finished=false;
        const QList<qint64> events{300000,966667,2300000,2966667};
        for(qint64 delivered=0;delivered<=3200000;delivered+=10000) {
            if(!paused && delivered>=1000000) { writer.pause(1000000); paused=true; }
            if(!resumed && delivered>=2000000) { writer.resume(2000000); resumed=true; }
            if(!finished && delivered>=3000000) { writer.pause(3000000); finished=true; }
            // Camera callbacks are delayed by one frame; the microphone by
            // 80 ms plus the 20 ms buffer itself. Both describe the same events.
            while(qRound64(nextVideo*1000000.0/30)+33333<=delivered) {
                const qint64 captured=qRound64(nextVideo*1000000.0/30);
                QImage image(320,240,QImage::Format_RGB32);
                image.fill(events.contains(captured)?Qt::white:Qt::black);
                writer.video(QVideoFrame(image),captured); ++nextVideo;
            }
            while(nextAudio*20000LL+100000<=delivered) {
                const qint64 callbackAt=nextAudio*20000LL+100000;
                const qint64 captured=AudioCapture::captureTime(callbackAt,100000,false);
                QByteArray pcm(960*2,0); auto *samples=reinterpret_cast<qint16*>(pcm.data());
                for(int i=0;i<960;++i) {
                    const qint64 time=captured+qRound64(i*1000000.0/48000);
                    for(const auto event:events)
                        if(time>=event && time<event+10000) samples[i]=qint16(12000*std::sin(i*2*3.141592653589793*1000/48000));
                }
                writer.audio(pcm,captured); ++nextAudio;
            }
            QTest::qWait(10);
        }
        writer.finish(); QTRY_VERIFY_WITH_TIMEOUT(!ended.isEmpty(),15000);
        QVERIFY2(errors.isEmpty(),errors.isEmpty()?"":qPrintable(errors.first().first().toString()));
        QVERIFY(media::normalizeMp4(path,30).isEmpty());
        QProcess frames;
        frames.start("ffprobe",{"-v","error","-select_streams","v:0","-show_frames","-show_entries","frame=best_effort_timestamp_time","-of","json",path});
        QVERIFY(frames.waitForFinished());
        const auto timestamps=QJsonDocument::fromJson(frames.readAllStandardOutput()).object()["frames"].toArray();
        QProcess pixels;
        pixels.start("ffmpeg",{"-v","error","-i",path,"-an","-vf","scale=1:1","-pix_fmt","gray","-fps_mode","passthrough","-f","rawvideo","-"});
        QVERIFY(pixels.waitForFinished()); QCOMPARE(pixels.exitCode(),0);
        const auto values=pixels.readAllStandardOutput(); QCOMPARE(values.size(),timestamps.size());
        QList<double> flashes;
        for(int i=0;i<values.size();++i)
            if(quint8(values[i])>220) flashes.append(timestamps[i].toObject()["best_effort_timestamp_time"].toString().toDouble());
        QProcess audio;
        audio.start("ffmpeg",{"-v","error","-i",path,"-vn","-ac","1","-ar","48000","-f","s16le","-"});
        QVERIFY(audio.waitForFinished()); QCOMPARE(audio.exitCode(),0);
        const auto pcm=audio.readAllStandardOutput();
        QList<double> clicks; int lastLoud=-48000;
        for(int i=0;i<pcm.size()/2;++i) {
            qint16 sample; std::memcpy(&sample,pcm.constData()+i*2,2);
            if(std::abs(int(sample))>5000) {
                if(i-lastLoud>2400) clicks.append(i/48000.0);
                lastLoud=i;
            }
        }
        QCOMPARE(flashes.size(),4); QCOMPARE(clicks.size(),4);
        for(int i=0;i<4;++i) {
            const double expected=i<2 ? events[i]/1000000.0 : events[i]/1000000.0-1;
            QVERIFY2(std::abs(flashes[i]-expected)<.002,qPrintable(QString("Flash %1 at %2, expected %3").arg(i).arg(flashes[i]).arg(expected)));
            QVERIFY2(std::abs(flashes[i]-clicks[i])<.01,qPrintable(QString("Event %1: video %2, audio %3").arg(i).arg(flashes[i]).arg(clicks[i])));
        }
    }
};
int main(int argc,char**argv) {
    media::useFfmpeg();
    // Offscreen however it's started, so a test never opens a window on the desktop.
    qputenv("QT_QPA_PLATFORM","offscreen");
    // The desktop's platform theme plugin has no place in a test run.
    qputenv("QT_QPA_PLATFORMTHEME","");
    QTemporaryDir config;
    qputenv("XDG_CONFIG_HOME",config.filePath("config").toUtf8());
    qputenv("XDG_DATA_HOME",config.filePath("data").toUtf8());
    QGuiApplication app(argc,argv); app.setOrganizationName("omacom"); app.setApplicationName("monologue-tests");
    Tests tests; return QTest::qExec(&tests,argc,argv);
}
#include "backend_tests.moc"

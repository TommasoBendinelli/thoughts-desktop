// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QByteArray>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QString>
#include <QUrl>
#include <functional>

class QNetworkAccessManager;
class QNetworkReply;

namespace Thoughts
{
// Takes a picture with Mentra Live glasses running the ASG client's camera server (HTTP on the
// glasses, port 8089), as the phone's Send with picture does (GlassesCamera.kt): note the
// captures there, GET /api/take-picture?size=high, wait for a new IMG_… capture and download its
// base.jpg. Another device may archive the photo and move it to the glasses' trash within seconds,
// so the trash is read too. Asynchronous; one picture at a time.
//
// The glasses answer only computers on their allow-list (403 otherwise). Their address is the
// person's (Settings › Agents): address() is empty until it is set, and nothing is asked then.
class GlassesCamera : public QObject
{
    Q_OBJECT
public:
    enum class Problem {
        None,
        NotSetUp,  // no address, or not one
        NotConnected,  // no answer: off, asleep, another network, wrong address
        NotAllowed,  // 401/403: this computer is not on their allow-list
        CameraBusy,  // 409/503: recording or streaming
        NoPhoto,  // asked, but no new photo appeared in time
    };
    struct Photo {
        QByteArray jpeg;
        QString capture;  // IMG_…
    };

    explicit GlassesCamera(QObject *parent = nullptr);
    ~GlassesCamera() override;

    // The address saved in the app's settings ("AgentNotes/GlassesCamera"), as typed.
    static QString address();
    static void setAddress(const QString &typed);
    // "http://host:8089" from what the person typed (scheme added, the port when none, trailing
    // slash dropped), or an empty URL.
    static QUrl baseUrl(const QString &typed);
    static constexpr int DefaultPort = 8089;
    static constexpr qint64 MaxPhotoBytes = 20 * 1024 * 1024;
    static QString problemText(Problem problem);

    // The address used; empty: address(). Tests point it at a fake camera server.
    void setBaseUrl(const QUrl &url);
    void setTimingForTesting(int photoTimeoutMs, int pollMs);

    // Whether the glasses answer (GET /api/health, 2.5 s): Problem::None when they do.
    void checkReachable(std::function<void(Problem problem)> done);
    // One picture. @p done gets it, or the problem and a line for the log.
    void takePhoto(std::function<void(const Photo &photo, Problem problem, const QString &detail)> done);
    bool busy() const { return bool(m_done); }

private:
    struct Answer {
        int status = 0;
        QByteArray body;
        bool failed = false;  // no HTTP answer at all
    };
    void get(const QString &path, int timeoutMs, std::function<void(const Answer &answer)> done);
    // The IMG_ captures in the gallery (name -> file in it) and in the trash (name -> empty).
    void listCaptures(std::function<void(bool ok, Problem problem, const QHash<QString, QString> &captures)> done);
    void poll();
    void download(const QStringList &paths, std::function<void(const QByteArray &jpeg)> done);
    void finish(const Photo &photo, Problem problem, const QString &detail);
    QUrl effectiveBase() const;

    QNetworkAccessManager *m_network = nullptr;
    QUrl m_base;
    int m_photoTimeoutMs = 20000;
    int m_pollMs = 500;
    std::function<void(const Photo &, Problem, const QString &)> m_done;
    QSet<QString> m_before;
    qint64 m_deadline = 0;
    quint64 m_generation = 0;
};
}

// SPDX-License-Identifier: GPL-2.0-or-later
#include "glassescamera.h"

#include <KLocalizedString>
#include <algorithm>
#include <utility>
#include <QDateTime>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QSettings>
#include <QTimer>
#include <QUrlQuery>

namespace Thoughts
{
namespace
{
const QString SettingsKey = QStringLiteral("AgentNotes/GlassesCamera");
const QString Trash = QStringLiteral("_gallery_trash");

bool isCapture(const QString &name)
{
    static const QRegularExpression capture(QStringLiteral("^IMG_[0-9A-Za-z_]+$"));
    return capture.match(name).hasMatch();
}

bool isPhotoFile(const QString &name)
{
    static const QRegularExpression file(QStringLiteral("^[A-Za-z0-9][A-Za-z0-9._-]*\\.(?:jpe?g|JPE?G)$"));
    return file.match(name).hasMatch();
}

bool isJpeg(const QByteArray &bytes)
{
    return bytes.size() > 3 && quint8(bytes.at(0)) == 0xFF && quint8(bytes.at(1)) == 0xD8 && quint8(bytes.at(2)) == 0xFF;
}

QJsonObject data(const QByteArray &body)
{
    return QJsonDocument::fromJson(body).object().value(QLatin1String("data")).toObject();
}

GlassesCamera::Problem statusProblem(int status)
{
    if (status >= 200 && status < 300) return GlassesCamera::Problem::None;
    if (status == 401 || status == 403) return GlassesCamera::Problem::NotAllowed;
    return GlassesCamera::Problem::NotConnected;
}
}

GlassesCamera::GlassesCamera(QObject *parent)
    : QObject(parent)
    , m_network(new QNetworkAccessManager(this))
{
}

GlassesCamera::~GlassesCamera() = default;

QString GlassesCamera::address()
{
    return QSettings().value(SettingsKey).toString().trimmed();
}

void GlassesCamera::setAddress(const QString &typed)
{
    QSettings settings;
    if (typed.trimmed().isEmpty()) settings.remove(SettingsKey);
    else settings.setValue(SettingsKey, typed.trimmed());
    settings.sync();
}

QUrl GlassesCamera::baseUrl(const QString &typed)
{
    QString text = typed.trimmed();
    if (text.isEmpty()) return {};
    if (!text.contains(QLatin1String("://"))) text.prepend(QLatin1String("http://"));
    while (text.endsWith(QLatin1Char('/'))) text.chop(1);
    QUrl url(text, QUrl::StrictMode);
    const QString scheme = url.scheme().toLower();
    if (!url.isValid() || (scheme != QLatin1String("http") && scheme != QLatin1String("https")) || url.host().isEmpty() || !url.path().isEmpty()
        || url.hasQuery() || url.hasFragment() || !url.userInfo().isEmpty()) {
        return {};
    }
    if (url.port() == -1) url.setPort(DefaultPort);
    return url;
}

QString GlassesCamera::problemText(Problem problem)
{
    switch (problem) {
    case Problem::None:
        return {};
    case Problem::NotSetUp:
        return i18n("No glasses camera address is set (Settings › Agents).");
    case Problem::NotConnected:
        return i18n("The glasses did not answer: they may be off, asleep or on another network.");
    case Problem::NotAllowed:
        return i18n("The glasses do not let this computer in: add its address to their camera allow-list.");
    case Problem::CameraBusy:
        return i18n("The glasses camera is busy (recording or streaming).");
    case Problem::NoPhoto:
        return i18n("No photo arrived from the glasses.");
    }
    return {};
}

void GlassesCamera::setBaseUrl(const QUrl &url)
{
    m_base = url;
}

void GlassesCamera::setTimingForTesting(int photoTimeoutMs, int pollMs)
{
    m_photoTimeoutMs = photoTimeoutMs;
    m_pollMs = pollMs;
}

QUrl GlassesCamera::effectiveBase() const
{
    return m_base.isValid() && !m_base.isEmpty() ? m_base : baseUrl(address());
}

void GlassesCamera::get(const QString &path, int timeoutMs, std::function<void(const Answer &)> done)
{
    QNetworkRequest request(QUrl(effectiveBase().toString() + path));
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    request.setTransferTimeout(timeoutMs);
    QNetworkReply *reply = m_network->get(request);
    // An answer larger than a photo may be is cut off: it is not one.
    connect(reply, &QNetworkReply::downloadProgress, reply, [reply](qint64 received, qint64) {
        if (received > MaxPhotoBytes + 64 * 1024) reply->abort();
    });
    connect(reply, &QNetworkReply::finished, this, [reply, done = std::move(done)] {
        reply->deleteLater();
        Answer answer;
        answer.status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        answer.failed = answer.status == 0;
        if (!answer.failed && reply->error() != QNetworkReply::OperationCanceledError) answer.body = reply->readAll();
        done(answer);
    });
}

void GlassesCamera::checkReachable(std::function<void(Problem)> done)
{
    if (effectiveBase().isEmpty()) {
        done(Problem::NotSetUp);
        return;
    }
    get(QStringLiteral("/api/health"), 2500, [done = std::move(done)](const Answer &answer) {
        done(answer.failed ? Problem::NotConnected : statusProblem(answer.status));
    });
}

void GlassesCamera::listCaptures(std::function<void(bool, Problem, const QHash<QString, QString> &)> done)
{
    get(QStringLiteral("/api/gallery"), 10000, [this, done = std::move(done)](const Answer &gallery) {
        if (gallery.failed || statusProblem(gallery.status) != Problem::None) {
            done(false, gallery.failed ? Problem::NotConnected : statusProblem(gallery.status), {});
            return;
        }
        QHash<QString, QString> found;
        const QJsonArray photos = data(gallery.body).value(QLatin1String("photos")).toArray();
        for (const QJsonValue &value : photos) {
            const QString name = value.toObject().value(QLatin1String("name")).toString();
            const QString capture = name.section(QLatin1Char('/'), 0, 0);
            const QString file = name.contains(QLatin1Char('/')) ? name.section(QLatin1Char('/'), 1) : QString();
            if (isCapture(capture) && isPhotoFile(file) && (!found.contains(capture) || file.startsWith(QLatin1String("base.")))) found.insert(capture, file);
        }
        // Glasses builds without a trash list have none there.
        get(QStringLiteral("/api/v3/trash"), 10000, [found, done](const Answer &trash) mutable {
            if (!trash.failed && trash.status >= 200 && trash.status < 300) {
                const QJsonArray captures = data(trash.body).value(QLatin1String("captures")).toArray();
                for (const QJsonValue &value : captures) {
                    const QString capture = value.toObject().value(QLatin1String("capture_id")).toString();
                    if (isCapture(capture) && !found.contains(capture)) found.insert(capture, QString());
                }
            }
            done(true, Problem::None, found);
        });
    });
}

void GlassesCamera::takePhoto(std::function<void(const Photo &, Problem, const QString &)> done)
{
    if (m_done) {
        done({}, Problem::CameraBusy, QStringLiteral("a picture is being taken"));
        return;
    }
    if (effectiveBase().isEmpty()) {
        done({}, Problem::NotSetUp, QStringLiteral("no address"));
        return;
    }
    m_done = std::move(done);
    const quint64 generation = ++m_generation;
    listCaptures([this, generation](bool ok, Problem problem, const QHash<QString, QString> &captures) {
        if (generation != m_generation) return;
        if (!ok) {
            finish({}, problem, QStringLiteral("gallery"));
            return;
        }
        m_before = QSet<QString>(captures.keyBegin(), captures.keyEnd());
        get(QStringLiteral("/api/take-picture?size=high"), 10000, [this, generation](const Answer &shot) {
            if (generation != m_generation) return;
            if (shot.status == 409 || shot.status == 503) {
                finish({}, Problem::CameraBusy, QStringLiteral("take-picture HTTP %1").arg(shot.status));
                return;
            }
            if (shot.failed || statusProblem(shot.status) != Problem::None) {
                finish({}, shot.failed ? Problem::NotConnected : statusProblem(shot.status), QStringLiteral("take-picture HTTP %1").arg(shot.status));
                return;
            }
            m_deadline = QDateTime::currentMSecsSinceEpoch() + m_photoTimeoutMs;
            QTimer::singleShot(m_pollMs, this, [this, generation] {
                if (generation == m_generation) poll();
            });
        });
    });
}

void GlassesCamera::poll()
{
    const quint64 generation = m_generation;
    listCaptures([this, generation](bool ok, Problem, const QHash<QString, QString> &captures) {
        if (generation != m_generation) return;
        QStringList fresh;
        if (ok) {
            for (auto it = captures.cbegin(); it != captures.cend(); ++it) {
                if (!m_before.contains(it.key())) fresh.append(it.key());
            }
        }
        std::sort(fresh.begin(), fresh.end());
        const auto again = [this, generation] {
            if (generation != m_generation) return;
            if (QDateTime::currentMSecsSinceEpoch() >= m_deadline) {
                finish({}, Problem::NoPhoto, QStringLiteral("no new capture in %1 s").arg(m_photoTimeoutMs / 1000));
                return;
            }
            QTimer::singleShot(m_pollMs, this, [this, generation] {
                if (generation == m_generation) poll();
            });
        };
        if (fresh.isEmpty()) {
            again();
            return;
        }
        // The first new capture: from the gallery, else the trash (another device took it there).
        const QString capture = fresh.constFirst();
        const QString file = captures.value(capture);
        const QString inTrash = Trash + QLatin1Char('/') + capture + QLatin1Char('/') + (file.isEmpty() ? QStringLiteral("base.jpg") : file);
        const QStringList paths = file.isEmpty() ? QStringList {inTrash} : QStringList {capture + QLatin1Char('/') + file, inTrash};
        download(paths, [this, generation, capture, again](const QByteArray &jpeg) {
            if (generation != m_generation) return;
            if (jpeg.isEmpty()) {
                again();  // not readable yet
                return;
            }
            finish({jpeg, capture}, Problem::None, QString());
        });
    });
}

void GlassesCamera::download(const QStringList &paths, std::function<void(const QByteArray &)> done)
{
    if (paths.isEmpty()) {
        done({});
        return;
    }
    const QString path = paths.constFirst();
    const QString encoded = QString::fromLatin1(QUrl::toPercentEncoding(path, "/"));
    get(QStringLiteral("/api/download?file=") + encoded, 30000, [this, paths, done = std::move(done)](const Answer &answer) {
        if (!answer.failed && answer.status >= 200 && answer.status < 300 && isJpeg(answer.body) && answer.body.size() <= MaxPhotoBytes) {
            done(answer.body);
            return;
        }
        download(paths.mid(1), done);
    });
}

void GlassesCamera::finish(const Photo &photo, Problem problem, const QString &detail)
{
    ++m_generation;
    m_before.clear();
    auto done = std::exchange(m_done, {});
    if (done) done(photo, problem, detail);
}
}

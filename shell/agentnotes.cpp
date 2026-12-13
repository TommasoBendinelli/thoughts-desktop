// SPDX-License-Identifier: GPL-2.0-or-later
#include "agentnotes.h"

#include "../part/thoughtsplatform.h"
#include "developerlog.h"

#include <KLocalizedString>

#include <QBuffer>
#include <QCoreApplication>
#include <QGuiApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocale>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPainter>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSettings>
#include <QTimer>
#include <QUrlQuery>
#include <QUuid>

#include <algorithm>
#include <numeric>

namespace Thoughts::AgentNotes
{

namespace
{
QDateTime parseTime(const QJsonValue &value)
{
    const QString text = value.toString();
    if (text.isEmpty()) return {};
    QDateTime time = QDateTime::fromString(text, Qt::ISODateWithMs);
    if (!time.isValid()) time = QDateTime::fromString(text, Qt::ISODate);
    return time.isValid() ? time.toUTC() : QDateTime();
}

int intValue(const QJsonObject &json, const char *key)
{
    return int(json.value(QLatin1String(key)).toDouble());
}

bool validSha256(const QString &sha)
{
    static const QRegularExpression hex(QStringLiteral("^[0-9a-f]{64}$"));
    return hex.match(sha).hasMatch();
}

QString extensionFor(const QString &mediaType)
{
    return mediaType.compare(QLatin1String("image/jpeg"), Qt::CaseInsensitive) == 0 ? QStringLiteral("jpg") : QStringLiteral("png");
}

// image_url of a record: a path on this server below /v1/agent-notes/, nothing else.
bool validImagePath(const QString &url)
{
    const QUrl parsed(url);
    return parsed.isRelative() && parsed.host().isEmpty() && parsed.path().startsWith(QLatin1String("/v1/agent-notes/")) && !parsed.path().contains(QLatin1String(".."));
}

// What the window shows of the notes: a poll that changes none of it repaints nothing.
QByteArray signatureOf(const QList<Note> &notes)
{
    QCryptographicHash hash(QCryptographicHash::Sha256);
    const auto add = [&hash](const QString &text) {
        hash.addData(text.toUtf8());
        hash.addData(QByteArrayView("\x1f", 1));
    };
    for (const Note &note : notes) {
        for (const QString &field : {note.id, QString::number(note.sequence), note.title, note.message, note.imageSha256, note.documentId,
                                     note.documentFilename, note.reviewCardId, note.reviewQuestion, note.senderDeviceId,
                                     note.openedAt.toString(Qt::ISODateWithMs), QString::fromUtf8(QJsonDocument(note.origin).toJson(QJsonDocument::Compact))}) {
            add(field);
        }
        for (const Reply &reply : note.replies) {
            for (const QString &field : {reply.id, reply.message, reply.imageSha256, QString::number(reply.strokeCount), reply.photoSha256}) add(field);
            for (const Reply::Photo &photo : reply.photos) add(photo.sha256);
        }
        hash.addData(QByteArrayView("\x1e", 1));
    }
    return hash.result();
}

constexpr int SeenLimit = 5000;
constexpr int DecidedLimit = 2000;
constexpr int CachedImageLimit = 400;
constexpr int MaxAttentionPerPass = 3;
}

// ---------------------------------------------------------------- records

std::optional<Reply> Reply::fromJson(const QJsonObject &json)
{
    Reply reply;
    reply.id = json.value(QLatin1String("reply_id")).toString();
    if (reply.id.isEmpty()) return std::nullopt;
    reply.sequence = qint64(json.value(QLatin1String("sequence")).toDouble());
    reply.deviceId = json.value(QLatin1String("device_id")).toString();
    reply.createdAt = parseTime(json.value(QLatin1String("created_at")));
    reply.mediaType = json.value(QLatin1String("media_type")).toString(QStringLiteral("image/png"));
    reply.imageWidth = intValue(json, "image_width");
    reply.imageHeight = intValue(json, "image_height");
    reply.imageSha256 = json.value(QLatin1String("image_sha256")).toString();
    reply.imageUrl = json.value(QLatin1String("image_url")).toString();
    reply.strokeCount = intValue(json, "stroke_count");
    reply.message = json.value(QLatin1String("message")).toString();
    reply.sources = json.value(QLatin1String("sources")).toString();
    const QJsonObject photo = json.value(QLatin1String("photo")).toObject();
    if (!photo.isEmpty()) {
        reply.photoUrl = photo.value(QLatin1String("url")).toString();
        reply.photoSha256 = photo.value(QLatin1String("sha256")).toString();
        reply.photoMediaType = photo.value(QLatin1String("media_type")).toString(QStringLiteral("image/jpeg"));
        reply.photoCapture = photo.value(QLatin1String("capture")).toString();
        reply.photoWidth = intValue(photo, "width");
        reply.photoHeight = intValue(photo, "height");
    }
    const auto photoOf = [](const QJsonObject &record) {
        Reply::Photo each;
        each.url = record.value(QLatin1String("url")).toString();
        each.sha256 = record.value(QLatin1String("sha256")).toString();
        each.mediaType = record.value(QLatin1String("media_type")).toString(QStringLiteral("image/jpeg"));
        each.capture = record.value(QLatin1String("capture")).toString();
        each.width = intValue(record, "width");
        each.height = intValue(record, "height");
        return each;
    };
    for (const QJsonValue &value : json.value(QLatin1String("photos")).toArray()) {
        const Reply::Photo each = photoOf(value.toObject());
        if (!each.url.isEmpty()) reply.photos.append(each);
    }
    // A server before photo lists: its one photo.
    if (reply.photos.isEmpty() && !photo.isEmpty() && !reply.photoUrl.isEmpty()) reply.photos.append(photoOf(photo));
    return reply;
}

std::optional<ReplyPhoto> ReplyPhoto::fromBytes(const QByteArray &bytes, const QString &capture, QString *error)
{
    QBuffer buffer;
    buffer.setData(bytes);
    buffer.open(QIODevice::ReadOnly);
    QImageReader reader(&buffer);
    reader.setAutoTransform(true);
    const QByteArray format = reader.format().toLower();
    const QSize size = reader.size();
    const bool upright = reader.transformation() == QImageIOHandler::TransformationNone;
    const bool kept = (format == "jpeg" || format == "jpg" || format == "png") && upright && size.isValid() && size.width() <= MaxSide && size.height() <= MaxSide
        && qint64(size.width()) * size.height() <= MaxPixels && bytes.size() <= KeptBytes;
    if (kept) {
        ReplyPhoto photo;
        photo.bytes = bytes;
        photo.mediaType = format == "png" ? QStringLiteral("image/png") : QStringLiteral("image/jpeg");
        photo.capture = capture;
        photo.size = size;
        reader.setScaledSize(size.height() > 160 ? size.scaled(QSize(size.width(), 160), Qt::KeepAspectRatio) : size);
        photo.thumbnail = reader.read();
        if (photo.thumbnail.isNull()) {
            if (error) *error = i18n("This picture cannot be read.");
            return std::nullopt;
        }
        return photo;
    }
    const QImage image = reader.read();
    if (image.isNull()) {
        if (error) *error = format.isEmpty() ? i18n("This file is not a picture Thoughts can read.") : i18n("This picture cannot be read.");
        return std::nullopt;
    }
    auto photo = fromImage(image, error);
    if (photo) photo->capture = capture;
    return photo;
}

std::optional<ReplyPhoto> ReplyPhoto::fromImage(const QImage &source, QString *error)
{
    if (source.isNull()) {
        if (error) *error = i18n("This picture cannot be read.");
        return std::nullopt;
    }
    QImage image = source;
    if (image.width() > DrawnSide || image.height() > DrawnSide) image = image.scaled(DrawnSide, DrawnSide, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    image.setDevicePixelRatio(1.0);
    const auto encode = [](const QImage &picture, const char *format, int quality) {
        QByteArray encoded;
        QBuffer out(&encoded);
        out.open(QIODevice::WriteOnly);
        picture.save(&out, format, quality);
        return encoded;
    };
    ReplyPhoto photo;
    // Transparency (a screenshot of a window, a diagram) stays as PNG while it is not too large.
    if (image.hasAlphaChannel()) {
        photo.bytes = encode(image, "PNG", -1);
        photo.mediaType = QStringLiteral("image/png");
    }
    if (photo.bytes.isEmpty() || photo.bytes.size() > KeptBytes) {
        QImage flat(image.size(), QImage::Format_RGB32);
        flat.fill(Qt::white);
        {
            QPainter painter(&flat);
            painter.drawImage(0, 0, image);
        }
        photo.bytes = encode(flat, "JPEG", 90);
        photo.mediaType = QStringLiteral("image/jpeg");
    }
    if (photo.bytes.isEmpty() || photo.bytes.size() > MaxBytes) {
        if (error) *error = i18n("This picture is too large to send.");
        return std::nullopt;
    }
    photo.size = image.size();
    photo.thumbnail = image.height() > 160 ? image.scaledToHeight(160, Qt::SmoothTransformation) : image;
    return photo;
}

Listening listeningFromJson(const QJsonObject &json)
{
    const QString state = json.value(QLatin1String("state")).toString();
    if (state == QLatin1String("listening")) return Listening::Listening;
    if (state == QLatin1String("not_listening")) return Listening::NotListening;
    return Listening::Unknown;
}

namespace
{
constexpr QLatin1StringView SenderRole{"sender"};
constexpr QLatin1StringView OwnerRole{"owner"};
constexpr QLatin1StringView ResponderRole{"responder"};

QString agentLabel(const QJsonObject &json)
{
    return json.value(QLatin1String("label")).toString().trimmed().left(120);
}

// The live listener that answers first, from a listening answer's "listeners": the sender's
// agent, then a topic owner, then the reply agent, which waits for both. A listener from a
// server before topic owners has no "role": "responder": true is the reply agent, anything else
// the sender's agent.
std::optional<Agent> covererOf(const QJsonObject &json)
{
    if (listeningFromJson(json) != Listening::Listening) return std::nullopt;
    QList<Agent> coverers;
    for (const QJsonValue &value : json.value(QLatin1String("listeners")).toArray()) {
        const QJsonObject listener = value.toObject();
        if (listener.isEmpty()) continue;
        Agent agent;
        agent.role = listener.value(QLatin1String("role")).toString();
        if (agent.role.isEmpty()) agent.role = listener.value(QLatin1String("responder")).toBool() ? ResponderRole : SenderRole;
        if (agent.role != SenderRole && agent.role != OwnerRole && agent.role != ResponderRole) continue;
        agent.deviceId = listener.value(QLatin1String("device_id")).toString();
        agent.conversationId = listener.value(QLatin1String("conversation_id")).toString();
        agent.ownerId = listener.value(QLatin1String("owner_id")).toString();
        if (agent.role == OwnerRole) agent.label = agentLabel(listener);
        agent.live = true;
        coverers.append(agent);
    }
    for (const QLatin1StringView role : {SenderRole, OwnerRole, ResponderRole}) {
        const auto found = std::find_if(coverers.cbegin(), coverers.cend(), [role](const Agent &agent) { return agent.role == role; });
        if (found != coverers.cend()) return *found;
    }
    return std::nullopt;
}

bool sameRecord(const Agent &a, const Agent &b)
{
    return a.isSameAgent(b) && a.label == b.label && a.live == b.live;
}

bool sameRecord(const std::optional<Agent> &a, const std::optional<Agent> &b)
{
    return a.has_value() == b.has_value() && (!a || sameRecord(*a, *b));
}

bool sameWake(const std::optional<Wake> &a, const std::optional<Wake> &b)
{
    if (a.has_value() != b.has_value()) return false;
    return !a
        || (a->state == b->state && a->role == b->role && a->machine == b->machine && a->title == b->title && a->sessionState == b->sessionState
            && a->label == b->label && a->fallbackAt == b->fallbackAt);
}

bool sameAnswer(const ListeningAnswer &a, const ListeningAnswer &b)
{
    return a.state == b.state && sameRecord(a.coverer, b.coverer) && sameRecord(a.answerBy, b.answerBy)
        && std::equal(a.candidates.cbegin(), a.candidates.cend(), b.candidates.cbegin(), b.candidates.cend(),
                      [](const Agent &x, const Agent &y) { return sameRecord(x, y); })
        && sameWake(a.wake, b.wake);
}

// Whether the view names the listener rather than the session a waker wakes: an agent listens and
// it is not only the responder. The server's own waker listens as the responder so that older
// apps still see an agent listening; while it does, the session the waker wakes is who answers.
bool namesTheListener(Listening state, const std::optional<Agent> &named, const std::optional<Wake> &wake)
{
    return state == Listening::Listening && (!wake || !named || named->role != ResponderRole);
}
}

QString wakerMachineName(const QString &machine)
{
    return machine.compare(QLatin1String("mac"), Qt::CaseInsensitive) == 0 ? i18nc("@info the machine a session runs on", "the Mac")
                                                                           : i18nc("@info the machine a session runs on", "the server");
}

bool Wake::willBeWoken() const
{
    return state == QLatin1String("will_be_woken");
}

QString Wake::name() const
{
    if (role == ResponderRole) return i18nc("@info the session that answers what has no other home", "The study session");
    if (!title.isEmpty()) return title;
    Agent agent;
    agent.role = role;
    agent.label = label;
    return agent.name();
}

QString Wake::text() const
{
    if (!willBeWoken()) {
        QString machineName = wakerMachineName(machine);
        if (!machineName.isEmpty()) machineName[0] = machineName.at(0).toUpper();
        if (!fallbackAt.isValid()) {
            return i18nc("@info a machine", "%1 is offline; the study session answers later if it is still offline", machineName);
        }
        return i18nc("@info a machine, a time of day", "%1 is offline; the study session answers at %2 if it is still offline", machineName,
                     QLocale::system().toString(fallbackAt.toLocalTime().time(), QLocale::ShortFormat));
    }
    if (newSession) return i18nc("@info", "No study session is running · a new session will start");
    if (sessionState == QLatin1String("busy")) return i18nc("@info a session's title", "%1 answers when it finishes its current task", name());
    if (role == ResponderRole) return i18nc("@info a session's title", "%1 will be woken", name());
    return i18nc("@info a session's title, a machine", "%1 will be woken on %2", name(), wakerMachineName(machine));
}

QString Wake::sentText() const
{
    if (newSession) return i18nc("@info", "Sent ✓ · a new session will start");
    return i18nc("@info a session's title", "Sent ✓ · %1 will be woken", name());
}

std::optional<Wake> Wake::fromJson(const QJsonObject &json)
{
    Wake wake;
    wake.state = json.value(QLatin1String("state")).toString();
    if (wake.state != QLatin1String("will_be_woken") && wake.state != QLatin1String("waker_offline")) return std::nullopt;
    wake.role = json.value(QLatin1String("role")).toString();
    if (wake.role != SenderRole && wake.role != OwnerRole && wake.role != ResponderRole) return std::nullopt;
    wake.machine = json.value(QLatin1String("machine")).toString();
    if (wake.machine.trimmed().isEmpty()) return std::nullopt;
    wake.deviceId = json.value(QLatin1String("device_id")).toString();
    wake.title = json.value(QLatin1String("title")).toString().trimmed().left(120);
    wake.conversationId = json.value(QLatin1String("conversation_id")).toString().trimmed().toLower();
    wake.sessionState = json.value(QLatin1String("session_state")).toString();
    wake.label = agentLabel(json);
    wake.fallbackAt = parseTime(json.value(QLatin1String("fallback_at")));
    wake.newSession = wake.role == ResponderRole && json.value(QLatin1String("new_session")).toBool();
    return wake;
}

bool Agent::isSameAgent(const Agent &other) const
{
    return role == other.role && deviceId == other.deviceId && conversationId == other.conversationId && ownerId == other.ownerId;
}

QString Agent::name() const
{
    if (role == ResponderRole) return i18n("Thoughts reply agent");
    if (role == OwnerRole) return label.isEmpty() ? i18n("The topic's agent") : i18nc("@info a topic's agent, by the topic", "%1 agent", label);
    return i18n("The agent that sent it");
}

QJsonObject Agent::toChoiceJson() const
{
    return {{QStringLiteral("role"), role},
            {QStringLiteral("device_id"), deviceId},
            {QStringLiteral("conversation_id"), conversationId.isEmpty() ? QJsonValue() : QJsonValue(conversationId)},
            {QStringLiteral("owner_id"), ownerId.isEmpty() ? QJsonValue() : QJsonValue(ownerId)}};
}

std::optional<Agent> Agent::fromJson(const QJsonObject &json)
{
    Agent agent;
    agent.role = json.value(QLatin1String("role")).toString();
    if (agent.role != SenderRole && agent.role != OwnerRole && agent.role != ResponderRole) return std::nullopt;
    agent.deviceId = json.value(QLatin1String("device_id")).toString();
    if (agent.deviceId.trimmed().isEmpty()) return std::nullopt;
    agent.conversationId = json.value(QLatin1String("conversation_id")).toString();
    agent.ownerId = json.value(QLatin1String("owner_id")).toString();
    agent.label = agentLabel(json);
    agent.live = json.value(QLatin1String("live")).toBool();
    return agent;
}

ListeningAnswer ListeningAnswer::fromJson(const QJsonObject &json)
{
    ListeningAnswer answer;
    answer.state = listeningFromJson(json);
    answer.coverer = covererOf(json);
    answer.answerBy = Agent::fromJson(json.value(QLatin1String("answer_by")).toObject());
    for (const QJsonValue &value : json.value(QLatin1String("candidates")).toArray()) {
        if (const auto agent = Agent::fromJson(value.toObject())) answer.candidates.append(*agent);
    }
    answer.wake = Wake::fromJson(json.value(QLatin1String("wake")).toObject());
    return answer;
}

QString answerByCapability()
{
    return QStringLiteral("agent_note_answer_by_v1");
}

std::optional<AnswerLine> answerLine(const std::optional<ListeningAnswer> &answer, bool canChange, bool reachable, bool working)
{
    if (!answer || (answer->state == Listening::Unknown && !answer->wake)) return std::nullopt;
    AnswerLine line;
    line.changeOffered = canChange;
    line.changeEnabled = canChange && reachable;
    // With a choice the server says "listening" exactly while the chosen agent is live.
    const std::optional<Agent> &named = answer->answerBy ? answer->answerBy : answer->coverer;
    const bool listener = namesTheListener(answer->state, named, answer->wake);
    // The session that answers runs a task: what the user waits for may be under way.
    if (working && (listener || (answer->wake && answer->wake->willBeWoken() && !answer->wake->newSession))) {
        line.mark = AnswerLine::Mark::Working;
        const QString name = listener ? (named ? named->name() : i18n("An agent")) : answer->wake->name();
        line.text = i18nc("@info an agent's or a session's name", "%1 is working", name);
        return line;
    }
    if (listener) {
        line.mark = AnswerLine::Mark::Listening;
        line.text = named ? i18nc("@info an agent's name", "%1 is listening", named->name()) : i18n("An agent is listening");
    } else if (answer->wake) {
        line.mark = answer->wake->willBeWoken() ? AnswerLine::Mark::Woken : AnswerLine::Mark::Offline;
        line.text = answer->wake->text();
        line.muted = !answer->wake->willBeWoken();
    } else if (answer->answerBy) {
        line.mark = AnswerLine::Mark::Waiting;
        line.text = i18nc("@info an agent's name", "%1 is not listening right now. The Thoughts reply agent answers after 10 minutes.", answer->answerBy->name());
    } else {
        line.mark = AnswerLine::Mark::Nobody;
        line.text = i18n("No agent is listening right now");
        line.warning = true;
    }
    return line;
}

QList<AnswerChoice> answerChoices(const ListeningAnswer &answer)
{
    QList<Agent> agents;
    for (const Agent &candidate : answer.candidates) {
        if (std::none_of(agents.cbegin(), agents.cend(), [&candidate](const Agent &known) { return known.isSameAgent(candidate); })) agents.append(candidate);
    }
    QHash<QString, int> names;
    const auto numbered = [&names](const QString &name) {
        const int count = ++names[name];
        return count == 1 ? name : QStringLiteral("%1 (%2)").arg(name).arg(count);
    };
    const std::optional<Agent> &chosen = answer.answerBy;
    QList<AnswerChoice> choices;
    choices.append({std::nullopt, i18nc("@item who answers a reply", "Automatic"),
                    i18n("The agent that sent the note answers first, then the Thoughts reply agent"), !chosen});
    bool listed = false;
    for (const Agent &agent : std::as_const(agents)) {
        const bool checked = chosen && agent.isSameAgent(*chosen);
        listed = listed || checked;
        choices.append({agent, numbered(agent.name()), QString(), checked});
    }
    // What is chosen is always in the list, also when it could not answer now.
    if (chosen && !listed) choices.append({*chosen, i18nc("@item an agent's name", "%1 (not listening)", chosen->name()), QString(), true});
    return choices;
}

std::optional<Note> Note::fromJson(const QJsonObject &json)
{
    Note note;
    note.id = json.value(QLatin1String("note_id")).toString();
    if (note.id.isEmpty()) return std::nullopt;
    note.sequence = qint64(json.value(QLatin1String("sequence")).toDouble());
    note.createdAt = parseTime(json.value(QLatin1String("created_at")));
    note.senderDeviceId = json.value(QLatin1String("sender_device_id")).toString();
    note.title = json.value(QLatin1String("title")).toString();
    note.message = json.value(QLatin1String("message")).toString();
    note.mediaType = json.value(QLatin1String("media_type")).toString(QStringLiteral("image/png"));
    note.imageWidth = intValue(json, "image_width");
    note.imageHeight = intValue(json, "image_height");
    note.imageSha256 = json.value(QLatin1String("image_sha256")).toString();
    note.imageUrl = json.value(QLatin1String("image_url")).toString();
    note.documentId = json.value(QLatin1String("document_id")).toString();
    note.documentFilename = json.value(QLatin1String("document_filename")).toString();
    note.reviewCardId = json.value(QLatin1String("review_card_id")).toString();
    note.reviewQuestion = json.value(QLatin1String("review_question")).toString();
    note.origin = json.value(QLatin1String("origin")).toObject();
    note.openedAt = parseTime(json.value(QLatin1String("opened_at")));
    note.deleted = json.value(QLatin1String("deleted")).toBool();
    for (const QJsonValue &value : json.value(QLatin1String("links")).toArray()) {
        const QJsonObject link = value.toObject();
        const QJsonArray rect = link.value(QLatin1String("rect")).toArray();
        const QString href = link.value(QLatin1String("href")).toString();
        if (rect.size() != 4 || href.isEmpty()) continue;
        const QRectF area(rect.at(0).toDouble(), rect.at(1).toDouble(), rect.at(2).toDouble(), rect.at(3).toDouble());
        if (!(area.width() > 0) || !(area.height() > 0)) continue;
        note.links.append({area, href, link.value(QLatin1String("label")).toString()});
    }
    for (const QJsonValue &value : json.value(QLatin1String("replies")).toArray()) {
        if (auto reply = Reply::fromJson(value.toObject())) note.replies.append(*reply);
    }
    std::sort(note.replies.begin(), note.replies.end(), [](const Reply &a, const Reply &b) { return a.sequence < b.sequence; });
    return note;
}

bool Note::isPhonePage() const
{
    return origin.value(QLatin1String("kind")).toString() == QLatin1String("phone_page");
}

bool Note::isMarkNote() const
{
    return origin.value(QLatin1String("kind")).toString() == QLatin1String("overlay_mark");
}

bool Note::isCopyForAgent() const
{
    return origin.value(QLatin1String("copy_for_agent")).toBool();
}

QString Note::senderLabel() const
{
    if (isPhonePage()) return senderDeviceId == Platform::desktopDeviceAccount() ? i18n("You, from this computer") : i18n("You, from the phone");
    const QString conversationAgent = origin.value(QLatin1String("conversation_agent")).toString().trimmed();
    QString agent;
    if (conversationAgent.compare(QLatin1String("claude"), Qt::CaseInsensitive) == 0) agent = QStringLiteral("Claude");
    else if (conversationAgent.compare(QLatin1String("codex"), Qt::CaseInsensitive) == 0) agent = QStringLiteral("Codex");
    else if (!conversationAgent.isEmpty()) agent = conversationAgent.left(1).toUpper() + conversationAgent.mid(1);
    else agent = i18n("Agent");
    if (senderDeviceId == QLatin1String("connector")) return i18nc("@info agent name", "%1 via the connector", agent);
    if (!senderDeviceId.isEmpty()) return i18nc("@info agent name, device", "%1 on %2", agent, senderDeviceId);
    return agent;
}

QString Note::conversationId() const
{
    return origin.value(QLatin1String("conversation_id")).toString().trimmed().toLower();
}

QUrl Note::conversationUrl() const
{
    const QUrl url(origin.value(QLatin1String("conversation_url")).toString(), QUrl::StrictMode);
    return url.isValid() && url.scheme() == QLatin1String("https") && !url.host().isEmpty() ? url : QUrl();
}

QString ContinuedConversation::text() const
{
    return title.isEmpty() ? i18n("Your reply goes back to the agent's conversation.")
                           : i18nc("@info a conversation's title", "Your reply goes back to the agent's conversation “%1”.", title);
}

QString Recipient::agentName() const
{
    const QString value = kind.trimmed().toLower();
    if (value.isEmpty()) return {};
    if (value == QLatin1String("codex")) return QStringLiteral("Codex");
    if (value == QLatin1String("antigravity")) return QStringLiteral("Antigravity");
    return QStringLiteral("Claude");
}

QString Recipient::label() const
{
    const QString name = title.trimmed().isEmpty() ? i18nc("@item a Claude session without a title", "Session %1", sessionId.left(8)) : title.simplified();
    const QString agent = agentName();
    if (!agent.isEmpty()) return i18nc("@item session title · its agent (Claude, Codex, Antigravity)", "%1 · %2", name, agent);
    return machine.isEmpty() ? name : i18nc("@item session title · machine", "%1 · %2", name, machine);
}

QString Recipient::choiceText() const
{
    if (!live) return i18nc("@item session · its machine is offline", "%1 · offline", label());
    if (state == QLatin1String("busy")) return i18nc("@item session · working now", "%1 · busy", label());
    if (state == QLatin1String("closed")) return i18nc("@item session · not running", "%1 · closed", label());
    return label();
}

QString Recipient::whereText() const
{
    const QString name = title.trimmed().isEmpty() ? i18nc("@item a Claude session without a title", "Session %1", sessionId.left(8)) : title.simplified();
    const QString value = kind.trimmed().toLower();
    const QString agent = value.isEmpty()                      ? QString()
        : value == QLatin1String("codex")                     ? QStringLiteral("Codex")
        : value == QLatin1String("antigravity")               ? QStringLiteral("Antigravity")
                                                               : QStringLiteral("Claude Code");
    if (agent.isEmpty()) return machine.isEmpty() ? name : i18nc("@item session title · machine", "%1 · %2", name, machine);
    if (machine.isEmpty()) return i18nc("@item session title · its agent (Claude Code, Codex, Antigravity)", "%1 · %2", name, agent);
    return i18nc("@item session title · its agent on its machine", "%1 · %2 on %3", name, agent, machine);
}

QSet<QString> busySessions(const QJsonObject &wakersAnswer)
{
    QSet<QString> busy;
    for (const QJsonValue &waker : wakersAnswer.value(QLatin1String("wakers")).toArray()) {
        const QJsonObject record = waker.toObject();
        // A waker that stopped beating says nothing about now.
        if (!record.value(QLatin1String("live")).toBool()) continue;
        for (const QJsonValue &value : record.value(QLatin1String("sessions")).toArray()) {
            const QJsonObject session = value.toObject();
            const QString id = session.value(QLatin1String("session_id")).toString().trimmed().toLower();
            if (!id.isEmpty() && session.value(QLatin1String("state")).toString() == QLatin1String("busy")) busy.insert(id);
        }
    }
    return busy;
}

QList<Recipient> recipients(const QJsonObject &wakersAnswer)
{
    QList<Recipient> result;
    QSet<QString> seen;
    for (const QJsonValue &waker : wakersAnswer.value(QLatin1String("wakers")).toArray()) {
        const QJsonObject record = waker.toObject();
        const QString machine = record.value(QLatin1String("machine")).toString();
        const bool live = record.value(QLatin1String("live")).toBool();
        for (const QJsonValue &value : record.value(QLatin1String("sessions")).toArray()) {
            const QJsonObject session = value.toObject();
            const QString id = session.value(QLatin1String("session_id")).toString().trimmed();
            if (id.isEmpty() || (session.contains(QLatin1String("wakeable")) && !session.value(QLatin1String("wakeable")).toBool())) continue;
            Recipient recipient{id, session.value(QLatin1String("title")).toString(), machine, session.value(QLatin1String("state")).toString(), live,
                                parseTime(session.value(QLatin1String("last_active_at"))), session.value(QLatin1String("kind")).toString()};
            result.append(recipient);
        }
    }
    // Live wakers first, open sessions before closed ones, then the most recent; a session listed
    // twice (by two machines) keeps its first place.
    std::stable_sort(result.begin(), result.end(), [](const Recipient &a, const Recipient &b) {
        if (a.live != b.live) return a.live;
        const bool aOpen = a.state != QLatin1String("closed");
        const bool bOpen = b.state != QLatin1String("closed");
        if (aOpen != bOpen) return aOpen;
        return a.lastActive.isValid() && (!b.lastActive.isValid() || a.lastActive > b.lastActive);
    });
    result.erase(std::remove_if(result.begin(), result.end(), [&seen](const Recipient &recipient) {
                     if (seen.contains(recipient.sessionId)) return true;
                     seen.insert(recipient.sessionId);
                     return false;
                 }),
                 result.end());
    return result;
}

QList<Recipient> availableRecipients(const QList<Recipient> &sessions)
{
    QList<Recipient> result;
    QSet<QString> seen;
    for (const Recipient &session : sessions) {
        if (!session.live || session.state == QLatin1String("closed") || seen.contains(session.sessionId)) continue;
        seen.insert(session.sessionId);
        result.append(session);
    }
    std::stable_sort(result.begin(), result.end(), [](const Recipient &a, const Recipient &b) {
        return a.lastActive.isValid() && (!b.lastActive.isValid() || a.lastActive > b.lastActive);
    });
    return result;
}

QJsonArray recipientsJson(const QList<Recipient> &sessions)
{
    QJsonArray json;
    for (const Recipient &session : sessions) {
        QJsonObject record{{QStringLiteral("session_id"), session.sessionId}, {QStringLiteral("title"), session.title}, {QStringLiteral("machine"), session.machine},
                           {QStringLiteral("state"), session.state}, {QStringLiteral("live"), session.live}};
        if (session.lastActive.isValid()) record.insert(QStringLiteral("last_active_at"), session.lastActive.toUTC().toString(Qt::ISODateWithMs));
        if (!session.kind.isEmpty()) record.insert(QStringLiteral("kind"), session.kind);
        json.append(record);
    }
    return json;
}

QList<Recipient> recipientsFromJson(const QJsonArray &json)
{
    QList<Recipient> sessions;
    for (const QJsonValue &value : json) {
        const QJsonObject record = value.toObject();
        const QString id = record.value(QLatin1String("session_id")).toString();
        if (id.isEmpty()) continue;
        sessions.append({id, record.value(QLatin1String("title")).toString(), record.value(QLatin1String("machine")).toString(),
                         record.value(QLatin1String("state")).toString(), record.value(QLatin1String("live")).toBool(),
                         parseTime(record.value(QLatin1String("last_active_at"))), record.value(QLatin1String("kind")).toString()});
    }
    return sessions;
}

bool belongsTo(const QString &sourceFile, const DocumentSources &document)
{
    if (document.source.isEmpty() || sourceFile.isEmpty()) return false;
    if (sourceFile == document.source) return true;
    if (!document.source.endsWith(QLatin1String(".tex"), Qt::CaseInsensitive) || document.otherDocuments.contains(sourceFile)) return false;
    const QString folder = document.source.section(QLatin1Char('/'), 0, -2);
    return !folder.isEmpty() && sourceFile.startsWith(folder + QLatin1Char('/'));
}

QHash<QString, ProposalCounts> proposalCounts(const QList<ProposalAuthorship> &proposals, const DocumentSources &document)
{
    QHash<QString, ProposalCounts> counts;
    for (const ProposalAuthorship &proposal : proposals) {
        if (proposal.conversationId.isEmpty()) continue;
        ProposalCounts &count = counts[proposal.conversationId.toLower()];
        ++count.all;
        if (belongsTo(proposal.sourceFile, document)) ++count.here;
    }
    return counts;
}

QString countLabel(const ProposalCounts &counts)
{
    if (counts.here > 0) return i18nc("@item proposals a session made on this document", "— %1 here", counts.here);
    if (counts.all > 0) return i18nc("@item proposals a session made in the whole Library", "— %1 in all", counts.all);
    return QString();
}

bool isAutoNamed(const Recipient &session)
{
    static const QRegularExpression automatic(QStringLiteral("^[a-z]+[-_ ][0-9a-f]{1,12}$"));
    const QString title = session.title.trimmed();
    return title.isEmpty() || title == session.sessionId || automatic.match(title).hasMatch();
}

SessionMenu sessionMenu(const QList<Recipient> &sessions, const QHash<QString, ProposalCounts> &counts, const QString &lastSession)
{
    const auto countsOf = [&counts](const Recipient &session) { return counts.value(session.sessionId.toLower()); };
    QList<int> order(sessions.size());
    std::iota(order.begin(), order.end(), 0);
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
        const ProposalCounts first = countsOf(sessions.at(a));
        const ProposalCounts second = countsOf(sessions.at(b));
        if (first.here != second.here) return first.here > second.here;
        return first.all > second.all;
    });
    SessionMenu menu;
    QSet<int> shown;
    for (const int index : std::as_const(order)) {
        if (shown.size() >= MenuSessions) break;
        const Recipient &session = sessions.at(index);
        if (isAutoNamed(session) && countsOf(session).here == 0) continue;
        shown.insert(index);
        menu.shown.append(session);
    }
    // The session sent to last is always there, in the last place when it ranks lower.
    for (int index = 0; index < sessions.size(); ++index) {
        if (lastSession.isEmpty() || sessions.at(index).sessionId != lastSession || shown.contains(index)) continue;
        if (menu.shown.size() >= MenuSessions) {
            const QString dropped = menu.shown.takeLast().sessionId;
            for (int other = 0; other < sessions.size(); ++other) {
                if (sessions.at(other).sessionId == dropped) shown.remove(other);
            }
        }
        shown.insert(index);
        menu.shown.append(sessions.at(index));
    }
    for (int index = 0; index < sessions.size(); ++index) {
        if (!shown.contains(index)) menu.more.append(sessions.at(index));
    }
    return menu;
}

QString answeringConversation(const Note &note, const std::optional<ListeningAnswer> &answer)
{
    if (answer) {
        const std::optional<Agent> &named = answer->answerBy ? answer->answerBy : answer->coverer;
        if (namesTheListener(answer->state, named, answer->wake) && named && !named->conversationId.isEmpty()) return named->conversationId.trimmed().toLower();
        if (answer->wake && !answer->wake->conversationId.isEmpty()) return answer->wake->conversationId;
        // Someone else answers (a responder, a topic's owner, the user's choice): not the note's own session.
        if (answer->answerBy || (named && named->role != SenderRole)) return {};
    }
    return note.conversationId();
}

std::optional<Handling> Handling::fromJson(const QJsonObject &json)
{
    if (json.value(QLatin1String("item_id")).toString().isEmpty()) return std::nullopt;
    Handling handling;
    handling.arrivedAt = parseTime(json.value(QLatin1String("arrived_at")));
    const QJsonObject claim = json.value(QLatin1String("claim")).toObject();
    if (!claim.isEmpty()) {
        handling.claim = Claim{claim.value(QLatin1String("device_id")).toString(),
                               claim.value(QLatin1String("conversation_id")).toString().trimmed().toLower(),
                               claim.value(QLatin1String("role")).toString(),
                               parseTime(claim.value(QLatin1String("claimed_at"))),
                               claim.value(QLatin1String("answer_note_id")).toString()};
    }
    for (const QJsonValue &value : json.value(QLatin1String("covered_by")).toArray()) {
        const QJsonObject entry = value.toObject();
        Coverer coverer;
        coverer.role = entry.value(QLatin1String("role")).toString();
        if (coverer.role.isEmpty()) coverer.role = entry.value(QLatin1String("responder")).toBool() ? QString(ResponderRole) : QString(SenderRole);
        coverer.deviceId = entry.value(QLatin1String("device_id")).toString();
        coverer.conversationId = entry.value(QLatin1String("conversation_id")).toString().trimmed().toLower();
        coverer.label = agentLabel(entry);
        coverer.title = entry.value(QLatin1String("title")).toString().trimmed().left(120);
        coverer.live = entry.value(QLatin1String("live")).toBool();
        coverer.woken = entry.value(QLatin1String("woken")).toBool();
        handling.coveredBy.append(coverer);
    }
    handling.wakeTarget = Wake::fromJson(json.value(QLatin1String("wake_target")).toObject());
    handling.inferredAnswerNoteId = json.value(QLatin1String("inferred_answer_note_id")).toString();
    return handling;
}

QHash<QString, KnownSession> knownSessions(const QJsonObject &wakersAnswer)
{
    QHash<QString, KnownSession> sessions;
    for (const QJsonValue &waker : wakersAnswer.value(QLatin1String("wakers")).toArray()) {
        const QJsonObject record = waker.toObject();
        const QString machine = record.value(QLatin1String("machine")).toString();
        const bool live = record.value(QLatin1String("live")).toBool();
        for (const QJsonValue &value : record.value(QLatin1String("sessions")).toArray()) {
            const QJsonObject session = value.toObject();
            const QString id = session.value(QLatin1String("session_id")).toString().trimmed().toLower();
            if (id.isEmpty()) continue;
            const auto known = sessions.constFind(id);
            if (known != sessions.cend() && (known->wakerLive || !live)) continue;
            sessions.insert(id, {session.value(QLatin1String("title")).toString().simplified().left(120), machine, session.value(QLatin1String("state")).toString(), live});
        }
    }
    return sessions;
}

namespace
{
constexpr QLatin1StringView ConnectorDevice{"connector"};
constexpr QLatin1StringView ServerAgentPrefix{"server-agent:"};

// The first note that answers a page: a note (not the user's own page) the agent sent after it
// arrived, from the same conversation, or, for an agent of a whole device, from that device on the
// same document or card. The notes run newest first.
const Note *answerTo(const Note &page, const QDateTime &arrived, const QString &conversation, const QString &device, const QList<Note> &notes)
{
    const Note *answer = nullptr;
    for (const Note &candidate : notes) {
        if (candidate.id == page.id || candidate.isPhonePage() || candidate.deleted || !candidate.createdAt.isValid() || candidate.createdAt <= arrived) continue;
        bool matches = false;
        if (!conversation.isEmpty()) {
            matches = candidate.conversationId() == conversation;
        } else if (!device.isEmpty() && candidate.senderDeviceId == device) {
            matches = (!page.documentId.isEmpty() && candidate.documentId == page.documentId) || (!page.reviewCardId.isEmpty() && candidate.reviewCardId == page.reviewCardId);
        }
        if (matches && (!answer || candidate.createdAt < answer->createdAt)) answer = &candidate;
    }
    return answer;
}
}

QString PageDelivery::text() const
{
    if (to.isEmpty()) {
        QString line = status;
        if (!line.isEmpty()) line[0] = line.at(0).toUpper();
        return line;
    }
    return i18nc("@info who a page went to · where its answer stands", "To: %1 · %2", to, status);
}

QString PageDelivery::listText() const
{
    if (name.isEmpty()) return i18nc("@info the user · where the answer to their page stands", "You · %1", shortStatus);
    return i18nc("@info the user → who their page went to · where its answer stands", "You → %1 · %2", name, shortStatus);
}

std::optional<PageDelivery> pageDelivery(const Note &page, const std::optional<Handling> &handling, const QHash<QString, KnownSession> &sessions,
                                         const QList<Note> &notes, const QDateTime &now)
{
    if (!page.isPhonePage() || page.isUnlisted() || !handling) return std::nullopt;
    PageDelivery delivery;
    const QDateTime arrived = handling->arrivedAt.isValid() ? handling->arrivedAt : page.createdAt;
    const std::optional<Handling::Claim> &claim = handling->claim;
    const std::optional<Wake> &wake = handling->wakeTarget;

    // Who has it: the agent that took it, else the session a reply waker wakes for it, else an agent
    // that listens and takes it by itself.
    QString conversation;
    QString device;
    QString role;
    QString label;
    QString title;
    QString machine;
    bool listener = false;
    if (claim) {
        conversation = claim->conversationId;
        device = claim->deviceId;
        role = claim->role;
    } else if (wake) {
        conversation = wake->conversationId;
        device = wake->deviceId;
        role = wake->role;
        label = wake->label;
        title = wake->title;
        machine = wake->machine;
    } else {
        for (const Handling::Coverer &coverer : handling->coveredBy) {
            if (!coverer.live || coverer.woken) continue;
            conversation = coverer.conversationId;
            device = coverer.deviceId;
            role = coverer.role;
            label = coverer.label;
            listener = true;
            break;
        }
    }
    // What the server knows of the session it is for, and what a waker reports of it.
    if (!conversation.isEmpty()) {
        if (wake && wake->conversationId == conversation) {
            if (title.isEmpty()) title = wake->title;
            if (machine.isEmpty()) machine = wake->machine;
            if (label.isEmpty()) label = wake->label;
        }
        for (const Handling::Coverer &coverer : handling->coveredBy) {
            if (coverer.conversationId != conversation) continue;
            if (title.isEmpty()) title = coverer.title;
            if (label.isEmpty()) label = coverer.label;
        }
    }
    const auto knownAt = conversation.isEmpty() ? sessions.cend() : sessions.constFind(conversation);
    const KnownSession *known = knownAt == sessions.cend() ? nullptr : &*knownAt;
    if (known) {
        if (!known->title.isEmpty()) title = known->title;
        machine = known->machine;
    }
    const bool serverAgent = conversation.startsWith(ServerAgentPrefix);
    // A chat no reply waker can wake: an agent through the connector (claude.ai, ChatGPT) that no waker
    // reports. Only said once some waker reported its sessions: without them nothing is known.
    const bool chat = !serverAgent && !known && !sessions.isEmpty() && device == ConnectorDevice && role != ResponderRole
                      && !(wake && wake->conversationId == conversation && !conversation.isEmpty());
    const bool startsSession = page.origin.value(QLatin1String("start_session")).toBool();

    // Its name.
    if (serverAgent) {
        delivery.name = i18n("Server agent");
        delivery.to = delivery.name;
    } else if (!claim && ((wake && wake->newSession) || startsSession)) {
        delivery.to = i18nc("@info who a page went to", "a new session");
    } else if (!title.isEmpty()) {
        delivery.name = title;
        delivery.to = machine.isEmpty() ? title : i18nc("@info a session's title, its machine", "%1 on %2", title, wakerMachineName(machine));
    } else if (!conversation.isEmpty() && known) {
        delivery.name = i18nc("@info a session without a title", "Session %1", conversation.left(8));
        delivery.to = i18nc("@info a session's title, its machine", "%1 on %2", delivery.name, wakerMachineName(machine));
    } else if (chat) {
        if (label.isEmpty()) {
            delivery.name = i18nc("@info who a page went to", "a connector chat");
            delivery.to = i18nc("@info who a page went to", "a chat through the connector (claude.ai or ChatGPT)");
        } else {
            delivery.name = i18nc("@info a topic's agent, by the topic", "%1 agent", label);
            delivery.to = i18nc("@info a topic's agent, by the topic", "%1 agent, a chat through the connector (claude.ai or ChatGPT)", label);
        }
    } else if (role == OwnerRole) {
        delivery.name = label.isEmpty() ? i18n("The topic's agent") : i18nc("@info a topic's agent, by the topic", "%1 agent", label);
        delivery.to = delivery.name;
    } else if (role == ResponderRole) {
        delivery.name = i18n("Thoughts reply agent");
        delivery.to = delivery.name;
    } else if (!device.isEmpty()) {
        delivery.name = i18nc("@info an agent, its device", "an agent on %1", device);
        delivery.to = delivery.name;
    }
    delivery.conversationId = conversation;

    // Its answer.
    QString answerId = claim ? claim->answerNoteId : QString();
    if (answerId.isEmpty()) answerId = handling->inferredAnswerNoteId;
    const Note *answer = nullptr;
    for (const Note &candidate : notes) {
        if (!answerId.isEmpty() && candidate.id == answerId) answer = &candidate;
    }
    if (!answer && (!conversation.isEmpty() || !device.isEmpty())) answer = answerTo(page, arrived, conversation, device, notes);
    if (answer || !answerId.isEmpty()) {
        delivery.state = PageDelivery::State::Answered;
        delivery.answerNoteId = answer ? answer->id : answerId;
        delivery.shortStatus = i18nc("@info where the answer to a page stands", "answered");
        if (answer && answer->createdAt.isValid()) {
            const QDateTime local = answer->createdAt.toLocalTime();
            const QLocale locale;
            delivery.status = local.date() == now.toLocalTime().date()
                                  ? i18nc("@info a time of today", "answered at %1", locale.toString(local.time(), QLocale::ShortFormat))
                                  : i18nc("@info a date and time", "answered %1", locale.toString(local, QLocale::ShortFormat));
        } else {
            delivery.status = delivery.shortStatus;
        }
        return delivery;
    }

    const QString name = delivery.name.isEmpty() ? i18n("The agent") : delivery.name;
    const bool wakerOffline = (known && !known->wakerLive) || (!known && wake && wake->conversationId == conversation && !wake->willBeWoken());
    if (serverAgent) {
        delivery.state = PageDelivery::State::ServerAgent;
        delivery.status = i18nc("@info", "the Thoughts server runs it");
        delivery.shortStatus = i18nc("@info where the answer to a page stands", "on the server");
    } else if (chat) {
        delivery.state = PageDelivery::State::Chat;
        delivery.status = i18nc("@info", "no waker can start it: open that chat to get an answer");
        delivery.shortStatus = i18nc("@info where the answer to a page stands", "open the chat");
        delivery.warning = true;
    } else if (known && known->wakerLive && known->state == QLatin1String("busy")) {
        delivery.state = PageDelivery::State::Working;
        delivery.status = i18nc("@info a session's name", "%1 is working", name);
        delivery.shortStatus = i18nc("@info where the answer to a page stands", "working");
    } else if (!claim && ((wake && wake->newSession) || startsSession)) {
        delivery.state = PageDelivery::State::NewSession;
        delivery.status = i18nc("@info", "waiting for the session to start");
        delivery.shortStatus = i18nc("@info where the answer to a page stands", "session starting");
    } else if (wakerOffline) {
        delivery.state = PageDelivery::State::Offline;
        QString machineName = wakerMachineName(machine.isEmpty() && wake ? wake->machine : machine);
        if (!machineName.isEmpty()) machineName[0] = machineName.at(0).toUpper();
        const QDateTime fallbackAt = !claim && wake ? wake->fallbackAt : QDateTime();
        delivery.status = fallbackAt.isValid()
                              ? i18nc("@info a machine, a time of day", "%1 is offline; the study session answers at %2 if it is still offline", machineName,
                                      QLocale().toString(fallbackAt.toLocalTime().time(), QLocale::ShortFormat))
                              : i18nc("@info a machine", "%1 is offline; it answers when it is back", machineName);
        delivery.shortStatus = i18nc("@info where the answer to a page stands", "offline");
        delivery.muted = true;
    } else if (claim) {
        const bool done = claim->claimedAt.isValid() && claim->claimedAt.secsTo(now) >= PageTakenMinutes * 60;
        if (done) {
            // It took the page and is not at work: it may have answered in its own chat or with a proposal.
            delivery.state = PageDelivery::State::NoAnswer;
            delivery.status = i18nc("@info", "no note back yet");
            delivery.shortStatus = i18nc("@info where the answer to a page stands", "no note yet");
            delivery.muted = true;
        } else if (known) {
            delivery.state = PageDelivery::State::Woken;
            delivery.status = i18nc("@info", "being woken");
            delivery.shortStatus = delivery.status;
        } else {
            delivery.state = PageDelivery::State::Listening;
            delivery.status = i18nc("@info", "it took the page");
            delivery.shortStatus = i18nc("@info where the answer to a page stands", "taken");
        }
    } else if (wake) {
        delivery.state = PageDelivery::State::Woken;
        delivery.status = wake->sessionState == QLatin1String("busy") ? i18nc("@info", "it takes the page when it finishes its current task") : i18nc("@info", "will be woken");
        delivery.shortStatus = i18nc("@info where the answer to a page stands", "will be woken");
    } else if (listener) {
        delivery.state = PageDelivery::State::Listening;
        delivery.status = i18nc("@info", "listening");
        delivery.shortStatus = delivery.status;
    } else {
        delivery.state = PageDelivery::State::Nobody;
        if (arrived.isValid() && arrived.secsTo(now) >= PageWaitHours * 3600) {
            delivery.status = i18nc("@info", "no agent took it");
            delivery.muted = true;
        } else {
            delivery.status = i18nc("@info", "no agent is listening right now");
            delivery.warning = true;
        }
        delivery.shortStatus = i18nc("@info where the answer to a page stands", "no agent");
    }
    return delivery;
}

std::optional<ContinuedConversation> continuedConversation(const Note &note, const std::optional<ListeningAnswer> &answer)
{
    if (note.isPhonePage()) return std::nullopt;
    const QString conversationId = note.origin.value(QLatin1String("conversation_id")).toString().trimmed();
    if (conversationId.isEmpty() && !note.conversationUrl().isValid()) return std::nullopt;
    ContinuedConversation conversation;
    if (!answer) return conversation;
    // The sender's agent of this very conversation (a sender of no conversation is device-wide).
    const auto ownSender = [&conversationId](const Agent &agent) {
        return agent.role == SenderRole && (agent.conversationId.isEmpty() || conversationId.isEmpty() || agent.conversationId == conversationId);
    };
    const std::optional<Agent> &named = answer->answerBy ? answer->answerBy : answer->coverer;
    const bool ownWake = answer->wake && answer->wake->role == SenderRole;
    if (ownWake) conversation.title = answer->wake->title;
    if (namesTheListener(answer->state, named, answer->wake)) {
        if (named && !ownSender(*named)) return std::nullopt;
        return conversation;
    }
    // A reply waker wakes the session that answers: the note's own, or another.
    if (answer->wake) {
        if (!ownWake || (answer->answerBy && !ownSender(*answer->answerBy))) return std::nullopt;
        return conversation;
    }
    // Nobody listens, or the agent chosen does not: the Thoughts reply agent may answer it afresh.
    if (answer->state != Listening::Unknown || answer->answerBy) return std::nullopt;
    return conversation;
}

std::optional<QList<Note>> parseNotes(const QByteArray &json, QString *error)
{
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(json, &parseError);
    if (!document.isObject() || !document.object().value(QLatin1String("notes")).isArray()) {
        if (error) *error = parseError.error != QJsonParseError::NoError ? parseError.errorString() : QStringLiteral("the answer has no notes list");
        return std::nullopt;
    }
    QList<Note> notes;
    for (const QJsonValue &value : document.object().value(QLatin1String("notes")).toArray()) {
        if (auto note = Note::fromJson(value.toObject()); note && !note->deleted) notes.append(*note);
    }
    return notes;
}

// ---------------------------------------------------------------- read state

QList<LibraryDocument> libraryDocuments(const QJsonObject &catalogue)
{
    QList<LibraryDocument> documents;
    for (const QJsonValue &projectValue : catalogue.value(QLatin1String("projects")).toArray()) {
        const QJsonObject project = projectValue.toObject();
        const QString projectId = project.value(QLatin1String("id")).toString();
        const QString projectName = project.value(QLatin1String("name")).toString().trimmed();
        for (const QJsonValue &documentValue : project.value(QLatin1String("documents")).toArray()) {
            const QJsonObject document = documentValue.toObject();
            LibraryDocument entry{document.value(QLatin1String("document_id")).toString(), document.value(QLatin1String("filename")).toString(),
                                  document.value(QLatin1String("name")).toString().trimmed(), projectId, projectName};
            if (!entry.id.isEmpty() || !entry.filename.isEmpty()) documents.append(entry);
        }
    }
    return documents;
}

bool Filter::matches(const Note &note) const
{
    if (isEmpty()) return true;
    return (!note.documentId.isEmpty() && documentIds.contains(note.documentId))
        || (!note.documentFilename.isEmpty() && filenames.contains(note.documentFilename));
}

std::optional<Filter> Filter::project(const QList<LibraryDocument> &documents, const QString &idOrName)
{
    const QString wanted = idOrName.trimmed();
    if (wanted.isEmpty()) return std::nullopt;
    // The id first; a name only when no project has that id.
    for (const bool byName : {false, true}) {
        Filter filter;
        for (const LibraryDocument &document : documents) {
            const bool match = byName ? document.projectName.compare(wanted, Qt::CaseInsensitive) == 0 : document.projectId == wanted;
            if (!match || (!filter.key.isEmpty() && filter.key != document.projectId)) continue;
            filter.kind = QStringLiteral("project");
            filter.key = document.projectId;
            filter.label = document.projectName.isEmpty() ? document.projectId : document.projectName;
            if (!document.id.isEmpty()) filter.documentIds.append(document.id);
            if (!document.filename.isEmpty()) filter.filenames.append(document.filename);
        }
        if (!filter.isEmpty()) return filter;
    }
    return std::nullopt;
}

std::optional<Filter> Filter::document(const QList<LibraryDocument> &documents, const QString &idFilenameOrName)
{
    const QString wanted = idFilenameOrName.trimmed();
    if (wanted.isEmpty()) return std::nullopt;
    const auto make = [&documents](const LibraryDocument &document) {
        const int siblings = int(std::count_if(documents.cbegin(), documents.cend(), [&](const LibraryDocument &other) { return other.projectId == document.projectId; }));
        // The only document of its project: the same notes as the project's.
        if (siblings == 1 && !document.projectId.isEmpty()) {
            if (const auto project = Filter::project(documents, document.projectId)) return *project;
        }
        Filter filter;
        filter.kind = QStringLiteral("document");
        filter.key = !document.id.isEmpty() ? document.id : document.filename;
        const QString name = !document.name.isEmpty() ? document.name : document.filename;
        filter.label = document.projectName.isEmpty() ? name : siblings > 1 ? QStringLiteral("%1 › %2").arg(document.projectName, name) : document.projectName;
        if (!document.id.isEmpty()) filter.documentIds.append(document.id);
        if (!document.filename.isEmpty()) filter.filenames.append(document.filename);
        return filter;
    };
    for (const LibraryDocument &document : documents) {
        if ((!document.id.isEmpty() && document.id == wanted) || (!document.filename.isEmpty() && document.filename == wanted)) return make(document);
    }
    // A name: only when exactly one document has it.
    std::optional<LibraryDocument> named;
    for (const LibraryDocument &document : documents) {
        if (document.name.compare(wanted, Qt::CaseInsensitive) != 0) continue;
        if (named) return std::nullopt;
        named = document;
    }
    if (named) return make(*named);
    return std::nullopt;
}

ReadState::ReadState(QString path)
    : m_path(std::move(path))
{
    load();
}

void ReadState::load()
{
    QFile file(m_path);
    if (m_path.isEmpty() || !file.open(QIODevice::ReadOnly)) return;
    const QJsonObject json = QJsonDocument::fromJson(file.readAll()).object();
    for (const QJsonValue &value : json.value(QLatin1String("seen")).toArray()) {
        const QString id = value.toString();
        if (!id.isEmpty() && !m_seen.contains(id)) {
            m_seen.insert(id);
            m_seenOrder.append(id);
        }
    }
    for (const QJsonValue &value : json.value(QLatin1String("decided")).toArray()) {
        const QString id = value.toString();
        if (!id.isEmpty() && !m_decided.contains(id)) {
            m_decided.insert(id);
            m_decidedOrder.append(id);
        }
    }
    const QJsonValue baseline = json.value(QLatin1String("notification_baseline"));
    m_baseline = baseline.isDouble() ? qint64(baseline.toDouble()) : -1;
}

void ReadState::save() const
{
    if (m_path.isEmpty()) return;
    QDir().mkpath(QFileInfo(m_path).absolutePath());
    const QJsonObject json{{QStringLiteral("schema_version"), 1},
                           {QStringLiteral("seen"), QJsonArray::fromStringList(m_seenOrder)},
                           {QStringLiteral("decided"), QJsonArray::fromStringList(m_decidedOrder)},
                           {QStringLiteral("notification_baseline"), m_baseline < 0 ? QJsonValue() : QJsonValue(double(m_baseline))}};
    QSaveFile file(m_path);
    if (!file.open(QIODevice::WriteOnly)) return;
    file.write(QJsonDocument(json).toJson(QJsonDocument::Compact));
    file.commit();
}

void ReadState::remember(QStringList &order, QSet<QString> &set, const QString &id, int limit)
{
    set.insert(id);
    order.append(id);
    while (order.size() > limit) set.remove(order.takeFirst());
}

bool ReadState::markSeen(const QString &noteId)
{
    if (noteId.isEmpty() || m_seen.contains(noteId)) return false;
    remember(m_seenOrder, m_seen, noteId, SeenLimit);
    save();
    return true;
}

void ReadState::setNotificationBaseline(qint64 sequence)
{
    if (m_baseline == sequence) return;
    m_baseline = sequence;
    save();
}

void ReadState::markDecided(const QString &noteId)
{
    if (noteId.isEmpty() || m_decided.contains(noteId)) return;
    remember(m_decidedOrder, m_decided, noteId, DecidedLimit);
    save();
}

bool isUnread(const Note &note, const ReadState &state)
{
    return !note.isPhonePage() && !note.openedAt.isValid() && !state.isSeen(note.id);
}

// ---------------------------------------------------------------- client

Client::Client(QString cacheRoot, QObject *parent)
    : QObject(parent)
    , m_cacheRoot(std::move(cacheRoot))
{
}

void Client::setServer(const QUrl &baseUrl, const QByteArray &token)
{
    m_link.setServer(baseUrl, token);
}

bool Client::ensureServer(QString *error)
{
    if (!m_link.ensure()) {
        if (error) *error = i18n("This Mac is not connected to a Thoughts server.");
        return false;
    }
    if (!m_network) m_network = new QNetworkAccessManager(this);
    return true;
}

QNetworkRequest Client::request(const QString &pathAndQuery, int timeoutMs) const
{
    QNetworkRequest request = m_link.request(pathAndQuery, timeoutMs, "thoughts-desktop-agent-notes/1");
    request.setRawHeader("Accept", "application/json, image/*");
    return request;
}

QNetworkReply *Client::get(const QString &pathAndQuery, int timeoutMs)
{
    return m_network->get(request(pathAndQuery, timeoutMs));
}

namespace
{
Client::Failure failureOf(QNetworkReply *reply)
{
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (status == 401 || status == 403) return Client::Failure::Unauthorized;
    if (status == 404) return Client::Failure::Unsupported;
    if (status == 0 && reply->error() != QNetworkReply::NoError) return Client::Failure::Unreachable;
    if (status >= 400 || reply->error() != QNetworkReply::NoError) return Client::Failure::Failed;
    return Client::Failure::None;
}

QString describe(Client::Failure failure, QNetworkReply *reply)
{
    switch (failure) {
    case Client::Failure::Unauthorized:
        return i18n("The Thoughts server refused this computer's device token.");
    case Client::Failure::Unsupported:
        return i18n("This Thoughts server has no agent notes.");
    case Client::Failure::Unreachable:
        return i18n("The Thoughts server could not be reached: %1", reply->errorString());
    default:
        return i18n("The Thoughts server answered with an error: %1", reply->errorString());
    }
}
}

void Client::list(int limit, QObject *context, std::function<void(const Result &)> done, const QString &documentId)
{
    QString error;
    if (!ensureServer(&error)) {
        QPointer<QObject> guard(context);
        QTimer::singleShot(0, this, [guard, done = std::move(done), error] {
            if (guard) done({{}, Failure::NotConnected, error, false});
        });
        return;
    }
    QUrlQuery query;
    if (!documentId.isEmpty()) query.addQueryItem(QStringLiteral("document_id"), documentId);
    query.addQueryItem(QStringLiteral("limit"), QString::number(qBound(1, limit, 200)));
    const QString pathAndQuery = QStringLiteral("/v1/agent-notes?") + query.toString(QUrl::FullyEncoded);
    QNetworkRequest listRequest = request(pathAndQuery, 30000);
    // The version the server gave this list last time: unchanged, it answers 304 without the notes.
    const QByteArray version = m_listVersions.value(pathAndQuery);
    if (!version.isEmpty()) listRequest.setRawHeader("If-None-Match", version);
    QNetworkReply *reply = m_network->get(listRequest);
    QPointer<QObject> guard(context);
    connect(reply, &QNetworkReply::finished, this, [this, reply, guard, pathAndQuery, done = std::move(done)] {
        reply->deleteLater();
        const Failure failure = failureOf(reply);
        // A refused token is read again next time (the Mac may have been paired again).
        if (failure == Failure::Unauthorized) m_link.tokenRefused();
        if (failure != Failure::None) m_listVersions.remove(pathAndQuery);
        if (!guard) return;
        if (failure != Failure::None) {
            done({{}, failure, describe(failure, reply), false, reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(), int(reply->error())});
            return;
        }
        if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 304) {
            done({{}, Failure::None, {}, true});
            return;
        }
        QString parseError;
        const auto notes = parseNotes(reply->readAll(), &parseError);
        if (!notes) {
            m_listVersions.remove(pathAndQuery);
            done({{}, Failure::Failed, i18n("The Thoughts server sent an unreadable list of agent notes: %1", parseError), false});
            return;
        }
        // A few lists are asked for (the newest 20, the newest 100, a document's): keep each one's version.
        const QByteArray answered = reply->rawHeader("ETag");
        if (answered.isEmpty()) {
            m_listVersions.remove(pathAndQuery);
        } else {
            if (m_listVersions.size() >= 64 && !m_listVersions.contains(pathAndQuery)) m_listVersions.clear();
            m_listVersions.insert(pathAndQuery, answered);
        }
        done({*notes, Failure::None, {}, false});
    });
}

void Client::post(const QString &path, const QJsonObject &body, QObject *context, std::function<void(const WriteResult &)> done)
{
    QString error;
    if (!ensureServer(&error)) {
        QPointer<QObject> guard(context);
        QTimer::singleShot(0, this, [guard, done = std::move(done), error] {
            if (guard) done({0, {}, Failure::NotConnected, error, {}});
        });
        return;
    }
    QNetworkRequest post = request(path, 180000);
    post.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
    finishWrite(m_network->post(post, QJsonDocument(body).toJson(QJsonDocument::Compact)), context, std::move(done));
}

void Client::put(const QString &path, const QJsonObject &body, QObject *context, std::function<void(const WriteResult &)> done)
{
    QString error;
    if (!ensureServer(&error)) {
        QPointer<QObject> guard(context);
        QTimer::singleShot(0, this, [guard, done = std::move(done), error] {
            if (guard) done({0, {}, Failure::NotConnected, error, {}});
        });
        return;
    }
    QNetworkRequest put = request(path, 30000);
    put.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
    finishWrite(m_network->put(put, QJsonDocument(body).toJson(QJsonDocument::Compact)), context, std::move(done));
}

void Client::remove(const QString &path, QObject *context, std::function<void(const WriteResult &)> done)
{
    QString error;
    if (!ensureServer(&error)) {
        QPointer<QObject> guard(context);
        QTimer::singleShot(0, this, [guard, done = std::move(done), error] {
            if (guard) done({0, {}, Failure::NotConnected, error, {}});
        });
        return;
    }
    finishWrite(m_network->deleteResource(request(path, 30000)), context, std::move(done));
}

void Client::changes(const QString &after, int waitSeconds, QObject *context, std::function<void(const ChangesResult &)> done)
{
    QPointer<QObject> guard(context);
    QString error;
    if (!ensureServer(&error)) {
        QTimer::singleShot(0, this, [guard, done = std::move(done)] {
            if (guard) done({Failure::NotConnected, {}, false});
        });
        return;
    }
    const int wait = qBound(0, waitSeconds, 30);
    QUrlQuery query;
    if (!after.isEmpty()) {
        query.addQueryItem(QStringLiteral("after"), after);
        query.addQueryItem(QStringLiteral("wait"), QString::number(wait));
    }
    const QString pathAndQuery = QStringLiteral("/v1/agent-notes/changes") + (query.isEmpty() ? QString() : QStringLiteral("?") + query.toString(QUrl::FullyEncoded));
    QNetworkReply *reply = get(pathAndQuery, (wait + 15) * 1000);
    connect(reply, &QNetworkReply::finished, this, [this, reply, guard, done = std::move(done)] {
        reply->deleteLater();
        ChangesResult result;
        result.failure = failureOf(reply);
        if (result.failure == Failure::Unauthorized) m_link.tokenRefused();
        if (result.failure == Failure::None) {
            const QJsonObject json = QJsonDocument::fromJson(reply->readAll()).object();
            result.cursor = json.value(QLatin1String("cursor")).toString();
            result.changed = json.value(QLatin1String("changed")).toBool();
            if (result.cursor.isEmpty()) result.failure = Failure::Failed;
        }
        if (guard) done(result);
    });
}

void Client::pages(qint64 after, int waitSeconds, QObject *context, std::function<void(const PagesResult &)> done)
{
    QPointer<QObject> guard(context);
    QString error;
    if (!ensureServer(&error)) {
        QTimer::singleShot(0, this, [guard, done = std::move(done), error] {
            if (guard) done({Failure::NotConnected, error, {}, -1});
        });
        return;
    }
    const int wait = after < 0 ? 0 : qBound(0, waitSeconds, 60);
    QUrlQuery query;
    if (after >= 0) {
        query.addQueryItem(QStringLiteral("after"), QString::number(after));
        query.addQueryItem(QStringLiteral("wait"), QString::number(wait));
    }
    const QString pathAndQuery = QStringLiteral("/v1/agent-notes/pages") + (query.isEmpty() ? QString() : QStringLiteral("?") + query.toString(QUrl::FullyEncoded));
    QNetworkReply *reply = get(pathAndQuery, (wait + 15) * 1000);
    connect(reply, &QNetworkReply::finished, this, [this, reply, guard, after, done = std::move(done)] {
        reply->deleteLater();
        PagesResult result;
        result.failure = failureOf(reply);
        if (result.failure == Failure::Unauthorized) m_link.tokenRefused();
        if (result.failure == Failure::None) {
            const QJsonObject json = QJsonDocument::fromJson(reply->readAll()).object();
            const QJsonValue cursor = json.value(QLatin1String("cursor"));
            if (!cursor.isDouble() || !json.value(QLatin1String("notes")).isArray()) {
                result.failure = Failure::Failed;
                result.error = i18n("The Thoughts server sent an unreadable list of pages.");
            } else {
                result.cursor = qMax(after, qint64(cursor.toDouble()));
                for (const QJsonValue &value : json.value(QLatin1String("notes")).toArray()) {
                    if (auto note = Note::fromJson(value.toObject())) result.notes.append(*note);
                }
            }
        } else {
            result.error = describe(result.failure, reply);
        }
        if (guard) done(result);
    });
}

void Client::handling(const QString &itemId, QObject *context, std::function<void(const WriteResult &)> done)
{
    QString error;
    if (!ensureServer(&error)) {
        QPointer<QObject> guard(context);
        QTimer::singleShot(0, this, [guard, done = std::move(done), error] {
            if (guard) done({0, {}, Failure::NotConnected, error, {}});
        });
        return;
    }
    finishWrite(get(QStringLiteral("/v1/agent-notes/handling/%1").arg(QString::fromLatin1(QUrl::toPercentEncoding(itemId))), 30000), context, std::move(done));
}

void Client::finishWrite(QNetworkReply *reply, QObject *context, std::function<void(const WriteResult &)> done)
{
    QPointer<QObject> guard(context);
    connect(reply, &QNetworkReply::finished, this, [this, reply, guard, done = std::move(done)] {
        reply->deleteLater();
        WriteResult result;
        result.status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        result.json = QJsonDocument::fromJson(reply->readAll()).object();
        result.errorCode = result.json.value(QLatin1String("error_code")).toString();
        result.failure = failureOf(reply);
        // A 404 that names the note is the note gone, not a server without agent notes.
        if (result.failure == Failure::Unsupported && !result.errorCode.isEmpty()) result.failure = Failure::Failed;
        if (result.failure == Failure::Unauthorized) m_link.tokenRefused();
        if (result.failure != Failure::None) {
            const QString detail = result.json.value(QLatin1String("detail")).toString();
            if (result.errorCode == QLatin1String("agent_note_not_found")) result.error = i18n("This note is no longer on the Thoughts server.");
            else if (!detail.isEmpty() && result.failure == Failure::Failed) result.error = i18n("The Thoughts server refused it: %1", detail);
            else result.error = describe(result.failure, reply);
        }
        if (guard) done(result);
    });
}

QString Client::cachedImagePath(const QString &sha256, const QString &mediaType) const
{
    if (m_cacheRoot.isEmpty() || !validSha256(sha256)) return {};
    return QDir(m_cacheRoot).filePath(sha256 + QLatin1Char('.') + extensionFor(mediaType));
}

void Client::listening(const QString &noteId, QObject *context, std::function<void(const ListeningResult &)> done)
{
    QPointer<QObject> guard(context);
    QString error;
    if (!ensureServer(&error)) {
        QTimer::singleShot(0, this, [guard, done = std::move(done)] {
            if (guard) done({Failure::NotConnected, {}});
        });
        return;
    }
    QNetworkReply *reply = get(QStringLiteral("/v1/agent-notes/%1/listening").arg(QString::fromLatin1(QUrl::toPercentEncoding(noteId))), 15000);
    connect(reply, &QNetworkReply::finished, this, [this, reply, guard, done = std::move(done)] {
        reply->deleteLater();
        const Failure failure = failureOf(reply);
        if (failure == Failure::Unauthorized) m_link.tokenRefused();
        if (!guard) return;
        // A server before agent_note_listening_v1 has no such route: it cannot tell.
        if (failure == Failure::Unsupported) {
            done({Failure::None, {}});
            return;
        }
        if (failure != Failure::None) {
            done({failure, {}});
            return;
        }
        done({Failure::None, ListeningAnswer::fromJson(QJsonDocument::fromJson(reply->readAll()).object())});
    });
}

void Client::setAnswerBy(const QString &noteId, const std::optional<Agent> &agent, QObject *context, std::function<void(const WriteResult &)> done)
{
    put(QStringLiteral("/v1/agent-notes/%1/answer-by").arg(QString::fromLatin1(QUrl::toPercentEncoding(noteId))),
        {{QStringLiteral("agent"), agent ? QJsonValue(agent->toChoiceJson()) : QJsonValue()}}, context, std::move(done));
}

void Client::capabilities(QObject *context, std::function<void(bool, const QStringList &)> done)
{
    QPointer<QObject> guard(context);
    QString error;
    if (!ensureServer(&error)) {
        QTimer::singleShot(0, this, [guard, done = std::move(done)] {
            if (guard) done(false, {});
        });
        return;
    }
    QNetworkReply *reply = get(QStringLiteral("/v1/health"), 15000);
    connect(reply, &QNetworkReply::finished, this, [reply, guard, done = std::move(done)] {
        reply->deleteLater();
        if (!guard) return;
        const QByteArray body = reply->readAll();
        const bool ok = failureOf(reply) == Failure::None && QJsonDocument::fromJson(body).object().value(QLatin1String("capabilities")).isArray();
        done(ok, ok ? serverCapabilities(body) : QStringList());
    });
}

void Client::wakers(QObject *context, std::function<void(const std::optional<QJsonObject> &, const QString &)> done)
{
    QPointer<QObject> guard(context);
    QString error;
    if (!ensureServer(&error)) {
        QTimer::singleShot(0, this, [guard, done = std::move(done), error] {
            if (guard) done(std::nullopt, error);
        });
        return;
    }
    QNetworkReply *reply = get(QStringLiteral("/v1/agent-notes/wakers"), 15000);
    connect(reply, &QNetworkReply::finished, this, [this, reply, guard, done = std::move(done)] {
        reply->deleteLater();
        const Failure failure = failureOf(reply);
        if (failure == Failure::Unauthorized) m_link.tokenRefused();
        if (!guard) return;
        if (failure != Failure::None) {
            done(std::nullopt, failure == Failure::Unsupported ? i18n("The server does not list the sessions it can wake.") : describe(failure, reply));
            return;
        }
        const QJsonDocument answer = QJsonDocument::fromJson(reply->readAll());
        if (!answer.isObject() || !answer.object().value(QLatin1String("wakers")).isArray()) {
            done(std::nullopt, i18n("The Thoughts server sent an unreadable list of sessions."));
            return;
        }
        done(answer.object(), {});
    });
}

void Client::note(const QString &noteId, QObject *context, std::function<void(const std::optional<Note> &, Failure, const QString &)> done)
{
    QPointer<QObject> guard(context);
    QString error;
    if (!ensureServer(&error)) {
        QTimer::singleShot(0, this, [guard, done = std::move(done), error] {
            if (guard) done(std::nullopt, Failure::NotConnected, error);
        });
        return;
    }
    QNetworkReply *reply = get(QStringLiteral("/v1/agent-notes/%1").arg(QString::fromLatin1(QUrl::toPercentEncoding(noteId))), 30000);
    connect(reply, &QNetworkReply::finished, this, [this, reply, guard, noteId, done = std::move(done)] {
        reply->deleteLater();
        const Failure failure = failureOf(reply);
        if (failure == Failure::Unauthorized) m_link.tokenRefused();
        if (!guard) return;
        if (failure != Failure::None) {
            done(std::nullopt, failure, failure == Failure::Unsupported ? i18n("The note is not on the server.") : describe(failure, reply));
            return;
        }
        const auto note = Note::fromJson(QJsonDocument::fromJson(reply->readAll()).object());
        if (!note || note->id != noteId) {
            done(std::nullopt, Failure::Failed, i18n("The Thoughts server sent an unreadable agent note."));
            return;
        }
        if (note->deleted) {
            // As one the server no longer has.
            done(std::nullopt, Failure::Unsupported, i18n("This note was deleted."));
            return;
        }
        done(note, Failure::None, {});
    });
}

void Client::image(const QString &url, const QString &sha256, const QString &mediaType, QObject *context,
                   std::function<void(const QImage &, const QString &)> done)
{
    QPointer<QObject> guard(context);
    const auto answer = [this, guard](std::function<void(const QImage &, const QString &)> callback, QImage image, QString error) {
        QTimer::singleShot(0, this, [guard, callback = std::move(callback), image = std::move(image), error = std::move(error)] {
            if (guard) callback(image, error);
        });
    };
    const QString cached = cachedImagePath(sha256, mediaType);
    if (!cached.isEmpty() && QFileInfo::exists(cached)) {
        QImageReader reader(cached);
        reader.setAutoTransform(true);
        QImage image = reader.read();
        if (!image.isNull()) {
            answer(std::move(done), std::move(image), {});
            return;
        }
        QFile::remove(cached);
    }
    QString error;
    if (!ensureServer(&error)) {
        answer(std::move(done), {}, error);
        return;
    }
    if (!validImagePath(url)) {
        answer(std::move(done), {}, i18n("The server named an unexpected picture address."));
        return;
    }
    QNetworkReply *reply = get(url, 120000);
    connect(reply, &QNetworkReply::finished, this, [this, reply, guard, cached, sha256, done = std::move(done)] {
        reply->deleteLater();
        const Failure failure = failureOf(reply);
        if (failure != Failure::None) {
            if (guard) done({}, failure == Failure::Unsupported ? i18n("The picture is no longer on the server.") : describe(failure, reply));
            return;
        }
        const QByteArray bytes = reply->readAll();
        if (validSha256(sha256) && QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex()) != sha256) {
            if (guard) done({}, i18n("The picture the server sent does not match its checksum."));
            return;
        }
        QImage image;
        image.loadFromData(bytes);
        if (image.isNull()) {
            if (guard) done({}, i18n("The picture could not be read."));
            return;
        }
        if (!cached.isEmpty()) {
            QDir().mkpath(QFileInfo(cached).absolutePath());
            QSaveFile file(cached);
            if (file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size()) file.commit();
            if (++m_downloadsSincePrune >= 20) pruneCache();
        }
        if (guard) done(image, {});
    });
}

void Client::pruneCache()
{
    m_downloadsSincePrune = 0;
    QDir dir(m_cacheRoot);
    QFileInfoList files = dir.entryInfoList(QDir::Files, QDir::Time);
    for (int index = CachedImageLimit; index < files.size(); ++index) QFile::remove(files.at(index).absoluteFilePath());
}

// ---------------------------------------------------------------- center

Center *Center::instance()
{
    static QPointer<Center> center;
    if (!center) {
        const QString root = QDir(Platform::applicationDataRoot()).filePath(QStringLiteral("agent-notes"));
        auto *client = new Client(QDir(root).filePath(QStringLiteral("images")));
        center = new Center(client, QDir(root).filePath(QStringLiteral("state.json")), {}, QCoreApplication::instance());
        client->setParent(center);
        // Behind another application nobody looks at the notes: the slow pace is enough.
        if (auto *application = qobject_cast<QGuiApplication *>(QCoreApplication::instance())) {
            center->setForeground(application->applicationState() == Qt::ApplicationActive);
            connect(application, &QGuiApplication::applicationStateChanged, center, [](Qt::ApplicationState state) {
                if (center) center->setForeground(state == Qt::ApplicationActive);
            });
        }
    }
    return center;
}

Center::Center(Client *client, QString statePath, Clock clock, QObject *parent)
    : QObject(parent)
    , m_client(client)
    , m_state(std::move(statePath))
    , m_clock(clock ? std::move(clock) : Clock([] { return QDateTime::currentDateTimeUtc(); }))
    , m_timer(new QTimer(this))
    , m_changesTimer(new QTimer(this))
    , m_decideTimer(new QTimer(this))
{
    qRegisterMetaType<Thoughts::AgentNotes::Note>();
    m_timer->setSingleShot(true);
    connect(m_timer, &QTimer::timeout, this, &Center::poll);
    m_changesTimer->setSingleShot(true);
    connect(m_changesTimer, &QTimer::timeout, this, &Center::waitForChanges);
    m_decideTimer->setSingleShot(true);
    connect(m_decideTimer, &QTimer::timeout, this, &Center::decideNotifications);
}

Center::~Center() = default;

std::optional<Note> Center::note(const QString &noteId) const
{
    for (const Note &note : m_notes) {
        if (note.id == noteId) return note;
    }
    const auto unlisted = m_unlisted.constFind(noteId);
    if (unlisted != m_unlisted.cend()) return *unlisted;
    return std::nullopt;
}

Note *Center::knownNote(const QString &noteId)
{
    for (Note &note : m_notes) {
        if (note.id == noteId) return &note;
    }
    const auto unlisted = m_unlisted.find(noteId);
    return unlisted != m_unlisted.end() ? &*unlisted : nullptr;
}

void Center::fetchNote(const QString &noteId, std::function<void(const std::optional<Note> &, const QString &)> done)
{
    if (noteId.isEmpty()) {
        if (done) done(std::nullopt, i18n("No note was named."));
        return;
    }
    m_client->note(noteId, this, [this, noteId, done = std::move(done)](const std::optional<Note> &fetched, Client::Failure failure, const QString &error) {
        if (!fetched) {
            // Gone from the server: gone here too, when it was kept apart.
            if (failure == Client::Failure::Unsupported) {
                if (m_unlisted.remove(noteId) > 0) Q_EMIT notesChanged();
            }
            if (done) done(std::nullopt, error);
            return;
        }
        if (Note *known = knownNote(noteId); known && m_unlisted.contains(noteId)) {
            const bool changed = signatureOf({*known}) != signatureOf({*fetched});
            *known = *fetched;
            if (changed) Q_EMIT notesChanged();
        } else if (known) {
            replaceNote(*fetched);
        } else if (fetched->isUnlisted()) {
            // Never listed: kept apart.
            m_unlisted.insert(noteId, *fetched);
            Q_EMIT notesChanged();
        } else {
            merge({*fetched});
        }
        if (done) done(fetched, {});
    });
}

int Center::unreadCount() const
{
    return int(std::count_if(m_notes.cbegin(), m_notes.cend(), [this](const Note &note) { return isUnread(note); }));
}

void Center::emitUnreadIfChanged()
{
    const int count = unreadCount();
    if (count == m_lastUnread) return;
    m_lastUnread = count;
    Q_EMIT unreadCountChanged(count);
}

void Center::markSeen(const QString &noteId)
{
    if (!m_state.markSeen(noteId)) return;
    Q_EMIT seenChanged();
    emitUnreadIfChanged();
}

void Center::markAllSeen()
{
    bool changed = false;
    for (const Note &note : std::as_const(m_notes)) {
        if (isUnread(note)) changed = m_state.markSeen(note.id) || changed;
    }
    if (!changed) return;
    Q_EMIT seenChanged();
    emitUnreadIfChanged();
}

void Center::start(int firstDelayMs)
{
    if (m_started) return;
    m_started = true;
    schedule(firstDelayMs);
    m_changesTimer->start(qMax(0, firstDelayMs));
}

void Center::waitForChanges()
{
    if (!m_started || m_changesInFlight) return;
    m_changesInFlight = true;
    m_client->changes(m_changesCursor, m_changesCursor.isEmpty() ? 0 : ChangesWaitSeconds, this,
                      [this](const Client::ChangesResult &result) { changesFinished(result); });
}

void Center::changesFinished(const Client::ChangesResult &result)
{
    m_changesInFlight = false;
    if (result.failure != Client::Failure::None) {
        if (std::exchange(m_live, false)) {
            DeveloperLog::record(QStringLiteral("agent_notes.live.stopped"), {{QStringLiteral("failure"), int(result.failure)}});
        }
        // A server without it, or no server yet: asked again in a while (it may be updated). A
        // dropped connection: again soon, then less often (2 s up to a minute).
        int delay = 2000;
        if (result.failure == Client::Failure::Unsupported || result.failure == Client::Failure::NotConnected
            || result.failure == Client::Failure::Unauthorized) {
            delay = 30 * 60 * 1000;
        } else {
            for (int step = 0; step < m_changesFailures && delay < 60 * 1000; ++step) delay *= 2;
            delay = qMin(delay, 60 * 1000);
        }
        ++m_changesFailures;
        // Starts over from the server's cursor then, and asks for the list once (changes may have been missed).
        m_changesCursor.clear();
        m_changesRestart = true;
        m_changesTimer->start(delay);
        return;
    }
    m_changesFailures = 0;
    if (!std::exchange(m_live, true)) DeveloperLog::record(QStringLiteral("agent_notes.live.started"), {});
    const bool restarted = m_changesCursor.isEmpty() && std::exchange(m_changesRestart, false);
    m_changesCursor = result.cursor;
    // A note or a reply was added (or, starting over after a failure, may have been): the list now, as Refresh asks it.
    if (result.changed || (restarted && m_listed)) {
        m_unchangedPolls = 0;
        if (m_inFlight) m_refreshAgain = true;
        else poll();
    }
    m_changesTimer->start(0);
}

void Center::setWatching(const QObject *viewer, bool watching)
{
    if (watching) {
        m_watchers.insert(viewer);
        if (std::exchange(m_watching, true)) return;
        refresh();
        return;
    }
    if (!m_watchers.remove(viewer) || !m_watchers.isEmpty()) return;
    // Settled once control returns: one view hidden for another (a tab's sidebar for the
    // next tab's) keeps watching without asking the server again.
    QTimer::singleShot(0, this, [this] {
        if (!m_watchers.isEmpty() || !std::exchange(m_watching, false)) return;
        if (m_started && !m_inFlight) schedule(IdleIntervalMs);
    });
}

void Center::setForeground(bool foreground)
{
    if (m_foreground == foreground) return;
    m_foreground = foreground;
    Q_EMIT foregroundChanged(foreground);
    if (!foreground) return;
    // The user is back: the pace starts over, and a list older than the fast pace is asked for now.
    m_unchangedPolls = 0;
    if (!m_watching || m_inFlight) return;
    if (!m_lastUpdated.isValid() || m_lastUpdated.msecsTo(m_clock()) >= WatchingIntervalMs) {
        refresh();
    } else {
        schedule(WatchingIntervalMs);
    }
}

// The pace of the kind of poll that is due. It doubles with each poll in a row that found
// nothing new, after the first: 15, 15, 30 seconds while a view is watched, and 1, 1, 2
// minutes otherwise.
int Center::pollInterval() const
{
    const int maximum = watchingNow() ? WatchingMaximumIntervalMs : IdleMaximumIntervalMs;
    qint64 interval = watchingNow() ? WatchingIntervalMs : IdleIntervalMs;
    for (int poll = 1; poll < m_unchangedPolls && interval < maximum; ++poll) interval *= 2;
    return int(qMin<qint64>(interval, maximum));
}

int Center::nextPollDelayMs() const
{
    return m_timer->isActive() ? m_timer->interval() : -1;
}

void Center::pollNow()
{
    m_timer->stop();
    poll();
}

// Asked for (the window's Refresh, a view coming on screen, a reply sent): the pace starts over.
void Center::refresh()
{
    m_unchangedPolls = 0;
    m_timer->stop();
    poll();
    // The notes no list brings (mark notes opened here): their replies, as the list brings others'.
    for (const QString &noteId : m_unlisted.keys()) fetchNote(noteId);
}

void Center::requestOpen(const QString &noteId)
{
    Q_EMIT openRequested(noteId);
}

void Center::noteShown(const QString &noteId)
{
    markSeen(noteId);
    const auto shown = note(noteId);
    if (!shown || shown->openedAt.isValid() || shown->isPhonePage() || m_openedPosted.contains(noteId)) return;
    m_openedPosted.insert(noteId);
    m_client->post(QStringLiteral("/v1/agent-notes/%1/receipt").arg(noteId), {{QStringLiteral("state"), QStringLiteral("opened")}}, this,
                   [this, noteId](const Client::WriteResult &result) {
                       if (result.failure != Client::Failure::None) {
                           // Said again when the note is shown again.
                           m_openedPosted.remove(noteId);
                           DeveloperLog::record(QStringLiteral("agent_notes.receipt.failed"), {{QStringLiteral("status"), result.status}});
                           return;
                       }
                       if (const auto updated = Note::fromJson(result.json)) replaceNote(*updated);
                   });
}

void Center::replaceNote(const Note &updated)
{
    for (Note &existing : m_notes) {
        if (existing.id != updated.id) continue;
        existing = updated;
        const QByteArray signature = signatureOf(m_notes);
        if (signature != m_signature) {
            m_signature = signature;
            Q_EMIT notesChanged();
        }
        emitUnreadIfChanged();
        return;
    }
    // A note kept apart from the list (a mark note): its receipt, a reply.
    const auto unlisted = m_unlisted.find(updated.id);
    if (unlisted == m_unlisted.end()) return;
    const bool changed = signatureOf({*unlisted}) != signatureOf({updated});
    *unlisted = updated;
    if (changed) Q_EMIT notesChanged();
}

std::shared_ptr<Center::Draft> Center::draft(const QString &noteId)
{
    auto &draft = m_drafts[noteId];
    if (!draft) draft = std::make_shared<Draft>();
    return draft;
}

void Center::setDraftMessage(const QString &noteId, const QString &message)
{
    const auto current = draft(noteId);
    if (current->message == message) return;
    current->message = message;
    Q_EMIT draftChanged(noteId);
}

bool Center::addDraftPhoto(const QString &noteId, const ReplyPhoto &photo, QString *error)
{
    if (!note(noteId)) {
        if (error) *error = i18n("This note is no longer listed.");
        return false;
    }
    const auto current = draft(noteId);
    if (current->sending) {
        if (error) *error = i18n("The reply is being sent.");
        return false;
    }
    if (current->photos.size() >= MaxReplyPhotos) {
        if (error) *error = i18np("A reply carries at most 1 picture.", "A reply carries at most %1 pictures.", MaxReplyPhotos);
        return false;
    }
    qint64 total = photo.bytes.size();
    for (const ReplyPhoto &added : std::as_const(current->photos)) total += added.bytes.size();
    if (total > MaxReplyPhotoBytes) {
        if (error) *error = i18n("The pictures are too large together for one reply (at most %1 MB).", MaxReplyPhotoBytes / (1024 * 1024));
        return false;
    }
    current->photos.append(photo);
    current->error.clear();
    Q_EMIT draftChanged(noteId);
    return true;
}

void Center::removeDraftPhoto(const QString &noteId, int index)
{
    const auto current = existingDraft(noteId);
    if (!current || current->sending || index < 0 || index >= current->photos.size()) return;
    current->photos.removeAt(index);
    Q_EMIT draftChanged(noteId);
}

void Center::draftDrawingChanged(const QString &noteId)
{
    if (m_drafts.contains(noteId)) Q_EMIT draftChanged(noteId);
}

void Center::sendReply(const QString &noteId, std::function<void(bool, const QString &)> done)
{
    const auto target = note(noteId);
    const auto current = draft(noteId);
    if (!target || current->sending) {
        if (done) done(false, target ? i18n("The reply is being sent.") : i18n("This note is no longer listed."));
        return;
    }
    current->sending = true;
    current->error.clear();
    m_replyCallbacks.insert(noteId, std::move(done));
    Q_EMIT draftChanged(noteId);
    if (target->imageUrl.isEmpty()) {
        // A note of words alone (agent_note_text_pages_v1): nothing to draw on, the words go alone.
        postReply(noteId, QByteArray(), QString(), QSize());
        return;
    }
    const bool drawn = !current->drawing.isNull() && !current->drawing.isEmpty();
    // The picture from the cache (downloaded if it went): drawn on, or sent as it is.
    m_client->image(target->imageUrl, target->imageSha256, target->mediaType, this,
                    [this, noteId, drawn, sha = target->imageSha256, mediaType = target->mediaType](const QImage &image, const QString &error) {
                        const auto current = existingDraft(noteId);
                        if (!current) return;
                        if (image.isNull()) {
                            finishReply(noteId, false, error.isEmpty() ? i18n("The note's picture could not be loaded.") : error);
                            return;
                        }
                        if (drawn) {
                            QByteArray png;
                            QBuffer buffer(&png);
                            buffer.open(QIODevice::WriteOnly);
                            current->drawing.composite(image).save(&buffer, "PNG");
                            postReply(noteId, png, QStringLiteral("image/png"), image.size());
                            return;
                        }
                        QFile file(m_client->cachedImagePath(sha, mediaType));
                        if (file.open(QIODevice::ReadOnly)) {
                            postReply(noteId, file.readAll(), mediaType, image.size());
                            return;
                        }
                        // No copy on disk (no cache folder): the decoded picture as PNG.
                        QByteArray png;
                        QBuffer buffer(&png);
                        buffer.open(QIODevice::WriteOnly);
                        image.save(&buffer, "PNG");
                        postReply(noteId, png, QStringLiteral("image/png"), image.size());
                    });
}

QStringList ReplySources::all()
{
    return {None, LinkedPdf, Library, LibraryAndMentalModel};
}

QString ReplySources::label(const QString &value)
{
    if (value == None) return i18nc("what the agent may use to answer a reply", "No Thoughts documents");
    if (value == LinkedPdf) return i18nc("what the agent may use to answer a reply", "Linked PDF only");
    if (value == Library) return i18nc("what the agent may use to answer a reply", "All documents");
    if (value == LibraryAndMentalModel) return i18nc("what the agent may use to answer a reply", "All documents + Mental Model");
    return {};
}

QString ReplySources::description(const QString &value)
{
    if (value == None) return i18n("The agent answers without reading anything in your Thoughts Library or your Mental Model.");
    if (value == LinkedPdf) return i18n("The agent reads only the PDF this note is linked to.");
    if (value == Library) return i18n("The agent may read every document in your Library, but not your Mental Model.");
    if (value == LibraryAndMentalModel) return i18n("The agent may read every document in your Library and your Mental Model.");
    return {};
}

QString Center::replySources() const
{
    const QString value = QSettings().value(QStringLiteral("AgentNotes/ReplySources"), ReplySources::defaultValue()).toString();
    return ReplySources::all().contains(value) ? value : ReplySources::defaultValue();
}

void Center::setReplySources(const QString &value)
{
    if (!ReplySources::all().contains(value) || value == replySources()) return;
    QSettings settings;
    settings.setValue(QStringLiteral("AgentNotes/ReplySources"), value);
    settings.sync();
    Q_EMIT replySourcesChanged();
}

void Center::postReply(const QString &noteId, const QByteArray &image, const QString &mediaType, const QSize &size)
{
    const auto current = existingDraft(noteId);
    const auto target = note(noteId);
    if (!current || !target) {
        finishReply(noteId, false, i18n("This note is no longer listed."));
        return;
    }
    // Without a drawing: an empty stroke document at the picture's size, as the phone sends. A note
    // without a picture: neither picture nor strokes.
    const bool pictured = !image.isEmpty();
    const AnnotationDocument strokes = !current->drawing.isNull() ? current->drawing : AnnotationDocument(size.width(), size.height());
    const QString message = current->message.trimmed();
    if (!pictured && message.isEmpty() && current->photos.isEmpty()) {
        finishReply(noteId, false, i18n("Write something to send."));
        return;
    }
    // A reply that continues the conversation that sent the note asks nothing about sources
    // (the view says where it goes instead): it carries the default, what agents used before.
    const QString sources = continuedConversation(*target, answer(noteId)) ? ReplySources::defaultValue() : replySources();
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(image);
    if (pictured) hash.addData(strokes.toJson());
    hash.addData(message.toUtf8());
    hash.addData(sources.toUtf8());
    for (const ReplyPhoto &photo : std::as_const(current->photos)) {
        hash.addData(photo.bytes);
        hash.addData(photo.capture.toUtf8());
    }
    const QByteArray content = hash.result();
    // A retry of the same reply keeps its id: the server answers it once.
    if (current->replyId.isEmpty() || current->sentContent != content) current->replyId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    current->sentContent = content;
    QJsonObject body{{QStringLiteral("reply_id"), current->replyId}};
    if (pictured) {
        body.insert(QStringLiteral("image"), QJsonObject{{QStringLiteral("media_type"), mediaType}, {QStringLiteral("data_base64"), QString::fromLatin1(image.toBase64())}});
        body.insert(QStringLiteral("strokes"), QJsonDocument::fromJson(strokes.toJson()).object());
    }
    if (!message.isEmpty()) body.insert(QStringLiteral("message"), message);
    // One picture as "photo", which every server with reply photos takes; several as "photos"
    // (agent_note_reply_photo_lists_v1).
    QJsonArray photos;
    for (const ReplyPhoto &photo : std::as_const(current->photos)) {
        QJsonObject record{{QStringLiteral("media_type"), photo.mediaType}, {QStringLiteral("data_base64"), QString::fromLatin1(photo.bytes.toBase64())}};
        if (!photo.capture.isEmpty()) record.insert(QStringLiteral("capture"), photo.capture);
        photos.append(record);
    }
    if (photos.size() == 1) body.insert(QStringLiteral("photo"), photos.first());
    else if (!photos.isEmpty()) body.insert(QStringLiteral("photos"), photos);
    // A server before agent_note_reply_sources_v1 ignores it, and its agents use everything.
    body.insert(QStringLiteral("sources"), sources);
    m_client->post(QStringLiteral("/v1/agent-notes/%1/replies").arg(noteId), body, this, [this, noteId](const Client::WriteResult &result) {
        if (result.failure != Client::Failure::None) {
            finishReply(noteId, false, result.error);
            return;
        }
        // Whether an agent hears it, and which, or who a reply waker wakes for it (the server's
        // answer; older servers send none).
        m_sentStatus.remove(noteId);
        if (result.json.contains(QLatin1String("listening"))) {
            const ListeningAnswer heard = ListeningAnswer::fromJson(result.json.value(QLatin1String("listening")).toObject());
            setListening(noteId, heard.state, heard.coverer, heard.wake);
            const std::optional<Agent> &named = heard.coverer;
            if (heard.wake && !namesTheListener(heard.state, named, heard.wake)) m_sentStatus.insert(noteId, heard.wake->sentText());
        }
        // The reply belongs to the note now; the next list shows it.
        if (const auto reply = Reply::fromJson(result.json)) {
            Note *existing = knownNote(noteId);
            if (existing && std::none_of(existing->replies.cbegin(), existing->replies.cend(), [&](const Reply &known) { return known.id == reply->id; })) {
                existing->replies.append(*reply);
                m_signature = signatureOf(m_notes);
                Q_EMIT notesChanged();
            }
        }
        finishReply(noteId, true, {});
        refresh();
    });
}

Listening Center::listening(const QString &noteId) const
{
    const auto known = m_answers.constFind(noteId);
    return known == m_answers.cend() ? Listening::Unknown : known->state;
}

std::optional<ListeningAnswer> Center::answer(const QString &noteId) const
{
    const auto known = m_answers.constFind(noteId);
    return known == m_answers.cend() ? std::nullopt : std::optional<ListeningAnswer>(*known);
}

void Center::checkListening(const QString &noteId)
{
    if (noteId.isEmpty() || m_listeningAsked.contains(noteId)) return;
    m_listeningAsked.insert(noteId);
    learnWhetherTheChoiceIsOffered();
    m_client->listening(noteId, this, [this, noteId, choices = m_choices.value(noteId)](const Client::ListeningResult &result) {
        m_listeningAsked.remove(noteId);
        // A transport failure means the server cannot be reached now; a refusal does not.
        if (result.failure == Client::Failure::Unreachable) setServerReachable(false);
        else if (result.failure != Client::Failure::NotConnected) setServerReachable(true);
        // An answer from before a choice the user made meanwhile is older than the answer to that choice.
        if (result.failure == Client::Failure::None && choices == m_choices.value(noteId)) setAnswer(noteId, result.answer);
    });
}

void Center::checkListeningIfOlder(const QString &noteId, int maximumAgeMs)
{
    const QDateTime answered = m_answeredAt.value(noteId);
    if (!answered.isValid() || answered.msecsTo(m_clock()) >= maximumAgeMs) checkListening(noteId);
}

bool Center::isWorking(const QString &conversationId) const
{
    return !conversationId.isEmpty() && m_busySessions.contains(conversationId.trimmed().toLower());
}

void Center::checkWorkingIfOlder(int maximumAgeMs)
{
    if (m_busyAsked || (m_busyAnsweredAt.isValid() && m_busyAnsweredAt.msecsTo(m_clock()) < maximumAgeMs)) return;
    m_busyAsked = true;
    m_client->wakers(this, [this](const std::optional<QJsonObject> &answer, const QString &) {
        m_busyAsked = false;
        m_busyAnsweredAt = m_clock();
        // Without an answer nobody is known to work: no dot rather than a stale one.
        setWakers(answer ? *answer : QJsonObject());
    });
}

void Center::setBusySessions(const QSet<QString> &sessions)
{
    if (sessions == m_busySessions) return;
    m_busySessions = sessions;
    Q_EMIT workingChanged();
}

void Center::setWakers(const QJsonObject &wakersAnswer)
{
    const QSet<QString> busy = busySessions(wakersAnswer);
    const QHash<QString, KnownSession> sessions = knownSessions(wakersAnswer);
    const auto same = [](const KnownSession &a, const KnownSession &b) {
        return a.title == b.title && a.machine == b.machine && a.state == b.state && a.wakerLive == b.wakerLive;
    };
    bool changed = !m_sessionsKnown || busy != m_busySessions || sessions.size() != m_sessions.size();
    for (auto it = sessions.cbegin(); !changed && it != sessions.cend(); ++it) {
        const auto known = m_sessions.constFind(it.key());
        changed = known == m_sessions.cend() || !same(*known, *it);
    }
    m_sessionsKnown = true;
    if (!changed) return;
    m_busySessions = busy;
    m_sessions = sessions;
    Q_EMIT workingChanged();
}

std::optional<Handling> Center::handling(const QString &itemId) const
{
    const auto known = m_handling.constFind(itemId);
    return known == m_handling.cend() ? std::nullopt : std::optional<Handling>(*known);
}

void Center::checkHandling(const QString &itemId)
{
    if (itemId.isEmpty() || m_handlingUnsupported || m_handlingAsked.contains(itemId)) return;
    m_handlingAsked.insert(itemId);
    m_client->handling(itemId, this, [this, itemId](const Client::WriteResult &result) {
        m_handlingAsked.remove(itemId);
        // A server before claims has no such route: it never tells.
        if (result.failure == Client::Failure::Unsupported) m_handlingUnsupported = true;
        if (result.failure != Client::Failure::None) return;
        if (const auto handling = Handling::fromJson(result.json)) setHandling(itemId, *handling);
    });
}

void Center::checkPagesIfOlder(int maximumAgeMs)
{
    if (m_handlingUnsupported) return;
    const QDateTime now = m_clock();
    int asked = 0;
    // The list runs newest first.
    for (const Note &page : std::as_const(m_notes)) {
        if (asked >= PagesPerCheck) break;
        if (!page.isPhonePage() || page.isUnlisted() || !page.createdAt.isValid()) continue;
        if (page.createdAt.secsTo(now) > qint64(PagesWatchedDays) * 24 * 3600) break;
        if (m_handlingAsked.contains(page.id)) continue;
        const auto known = m_handling.constFind(page.id);
        if (known != m_handling.cend()) {
            const auto delivery = pageDelivery(page.id);
            if (delivery && delivery->state == PageDelivery::State::Answered) continue;
            // Who took it no longer changes (a hand-over comes within the hour); nobody takes a page waiting this long.
            if (known->claim && known->claim->claimedAt.isValid() && known->claim->claimedAt.secsTo(now) > 3600) continue;
            if (!known->claim && page.createdAt.secsTo(now) > qint64(PageWaitHours) * 3600) continue;
            const QDateTime answered = m_handlingAt.value(page.id);
            if (answered.isValid() && answered.msecsTo(now) < maximumAgeMs) continue;
        }
        checkHandling(page.id);
        ++asked;
    }
}

void Center::setHandling(const QString &itemId, const Handling &handling)
{
    const auto same = [](const Handling &a, const Handling &b) {
        const bool sameClaim = a.claim.has_value() == b.claim.has_value()
            && (!a.claim
                || (a.claim->deviceId == b.claim->deviceId && a.claim->conversationId == b.claim->conversationId && a.claim->role == b.claim->role
                    && a.claim->claimedAt == b.claim->claimedAt && a.claim->answerNoteId == b.claim->answerNoteId));
        const bool sameCoverers = std::equal(a.coveredBy.cbegin(), a.coveredBy.cend(), b.coveredBy.cbegin(), b.coveredBy.cend(), [](const Handling::Coverer &x, const Handling::Coverer &y) {
            return x.role == y.role && x.deviceId == y.deviceId && x.conversationId == y.conversationId && x.label == y.label && x.title == y.title && x.live == y.live
                && x.woken == y.woken;
        });
        return sameClaim && sameCoverers && a.arrivedAt == b.arrivedAt && sameWake(a.wakeTarget, b.wakeTarget) && a.inferredAnswerNoteId == b.inferredAnswerNoteId
            && (!a.wakeTarget || (a.wakeTarget->conversationId == b.wakeTarget->conversationId && a.wakeTarget->newSession == b.wakeTarget->newSession));
    };
    const auto known = m_handling.constFind(itemId);
    const bool changed = known == m_handling.cend() || !same(*known, handling);
    m_handling.insert(itemId, handling);
    m_handlingAt.insert(itemId, m_clock());
    if (changed) Q_EMIT deliveryChanged(itemId);
}

std::optional<PageDelivery> Center::pageDelivery(const QString &noteId) const
{
    if (!m_sessionsKnown) return std::nullopt;
    const auto page = note(noteId);
    if (!page) return std::nullopt;
    return AgentNotes::pageDelivery(*page, handling(noteId), m_sessions, m_notes, m_clock());
}

void Center::setAnswer(const QString &noteId, const ListeningAnswer &answer)
{
    const auto known = m_answers.constFind(noteId);
    const bool changed = known == m_answers.cend() || !sameAnswer(*known, answer);
    m_answers.insert(noteId, answer);
    m_answeredAt.insert(noteId, m_clock());
    if (changed) Q_EMIT listeningChanged(noteId);
}

void Center::setListening(const QString &noteId, Listening state, const std::optional<Agent> &coverer, const std::optional<Wake> &wake)
{
    ListeningAnswer merged = m_answers.value(noteId);
    merged.state = state;
    merged.coverer = coverer;
    merged.wake = wake;
    setAnswer(noteId, merged);
}

QString Center::sentStatus(const QString &noteId) const
{
    // A new reply started meanwhile: what it says is about that one.
    return existingDraft(noteId) ? QString() : m_sentStatus.value(noteId);
}

void Center::learnWhetherTheChoiceIsOffered()
{
    if (m_canChangeAnswerer || m_capabilitiesAsked) return;
    if (m_capabilitiesAnsweredAt.isValid() && m_capabilitiesAnsweredAt.secsTo(m_clock()) < CapabilitiesKeptSeconds) return;
    m_capabilitiesAsked = true;
    m_client->capabilities(this, [this](bool ok, const QStringList &capabilities) {
        m_capabilitiesAsked = false;
        if (!ok) return;  // asked again with the next check
        m_capabilitiesAnsweredAt = m_clock();
        if (!capabilities.contains(answerByCapability())) return;
        m_canChangeAnswerer = true;
        Q_EMIT answerOptionsChanged();
    });
}

void Center::setServerReachable(bool reachable)
{
    if (m_serverReachable == reachable) return;
    m_serverReachable = reachable;
    Q_EMIT answerOptionsChanged();
}

void Center::chooseAnswerer(const QString &noteId, const std::optional<Agent> &agent, std::function<void(bool, const QString &)> done)
{
    if (noteId.isEmpty() || m_choosing.contains(noteId)) {
        if (done) done(false, i18n("The choice before this one is still being sent."));
        return;
    }
    m_choosing.insert(noteId);
    ++m_choices[noteId];
    Q_EMIT answerOptionsChanged();
    m_client->setAnswerBy(noteId, agent, this, [this, noteId, done = std::move(done)](const Client::WriteResult &result) {
        m_choosing.remove(noteId);
        ++m_choices[noteId];
        if (result.failure == Client::Failure::Unreachable) setServerReachable(false);
        else if (result.failure != Client::Failure::NotConnected) setServerReachable(true);
        if (result.failure != Client::Failure::None) {
            DeveloperLog::record(QStringLiteral("agent_notes.answer_by.failed"), {{QStringLiteral("status"), result.status}});
            Q_EMIT answerOptionsChanged();
            const bool unknownAgent = result.errorCode == QLatin1String("agent_note_answerer_unknown");
            // The agents to choose from are no longer the ones listed: list them again.
            if (unknownAgent) checkListening(noteId);
            if (done) {
                done(false, unknownAgent ? i18n("The server no longer knows that agent. The choice stays as it was.")
                                         : i18n("The server did not save the choice. It stays as it was."));
            }
            return;
        }
        // The server's answer is the note's listening answer from now on.
        setAnswer(noteId, ListeningAnswer::fromJson(result.json));
        Q_EMIT answerOptionsChanged();
        if (done) done(true, {});
    });
}

void Center::finishReply(const QString &noteId, bool ok, const QString &error)
{
    if (ok) {
        m_drafts.remove(noteId);
    } else if (const auto current = existingDraft(noteId)) {
        current->sending = false;
        current->error = error;
    }
    DeveloperLog::record(ok ? QStringLiteral("agent_notes.reply.sent") : QStringLiteral("agent_notes.reply.failed"), {});
    Q_EMIT draftChanged(noteId);
    if (auto done = m_replyCallbacks.take(noteId)) done(ok, error);
}

// New notes have a single image on every client. Keep the annotated page above the pictures,
// in selection order, and fit the whole sheet within the server's image limits.
static QImage noteSheet(const QImage &page, const QList<ReplyPhoto> &photos)
{
    const int columns = photos.size() > 2 ? 2 : 1;
    const int gap = 16;
    const int width = qBound(1600, qMax(page.width(), columns * 1280), 3200);
    const int cell = (width - (columns - 1) * gap) / columns;
    QSize pageSize = page.size();
    if (pageSize.width() > width || pageSize.height() > 4096) pageSize.scale(width, 4096, Qt::KeepAspectRatio);
    int height = pageSize.height();
    QList<QRect> boxes;
    for (int i = 0; i < photos.size(); i += columns) {
        if (height) height += gap;
        int rowHeight = 0;
        for (int j = 0; j < columns && i + j < photos.size(); ++j) {
            QSize size = photos.at(i + j).size;
            if (size.width() > cell || size.height() > 1800) size.scale(cell, 1800, Qt::KeepAspectRatio);
            boxes.append(QRect(QPoint(j * (cell + gap) + (cell - size.width()) / 2, height), size));
            rowHeight = qMax(rowHeight, size.height());
        }
        height += rowHeight;
    }
    const double scale = qMin(1.0, double(ReplyPhoto::MaxSide) / height);
    QImage sheet(qRound(width * scale), qRound(height * scale), QImage::Format_RGB32);
    if (sheet.isNull()) return {};
    sheet.fill(Qt::white);
    QPainter painter(&sheet);
    painter.scale(scale, scale);
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    if (!page.isNull()) painter.drawImage(QRect(QPoint((width - pageSize.width()) / 2, 0), pageSize), page);
    for (int i = 0; i < photos.size(); ++i) {
        const QImage photo = QImage::fromData(photos.at(i).bytes);
        if (photo.isNull()) return {};
        painter.drawImage(boxes.at(i), photo);
    }
    return sheet;
}

void Center::sendPage(const Page &page, std::function<void(bool, const QString &)> done)
{
    sendPageWithPictures(page, {}, std::move(done));
}

void Center::sendPageWithPictures(const Page &page, const QList<ReplyPhoto> &pictures, std::function<void(bool, const QString &)> done)
{
    const bool pictured = !page.image.isNull() || !pictures.isEmpty();
    const QString words = page.verbatim ? page.message : page.message.trimmed();
    if (!pictured && words.isEmpty()) {
        if (done) done(false, i18n("Write something to send."));
        return;
    }
    const bool drawn = !page.image.isNull() && !page.drawing.isNull() && !page.drawing.isEmpty();
    QByteArray bytes;
    QString type = QStringLiteral("image/png");
    if (page.image.isNull() && pictures.size() == 1) {
        bytes = pictures.first().bytes;
        type = pictures.first().mediaType;
    } else if (pictured) {
        QImage image = drawn ? page.drawing.composite(page.image) : page.image.convertToFormat(QImage::Format_RGB32);
        if (!pictures.isEmpty()) image = noteSheet(image, pictures);
        const auto encode = [&](const char *format, int quality) {
            QBuffer buffer(&bytes);
            buffer.open(QIODevice::WriteOnly | QIODevice::Truncate);
            return image.save(&buffer, format, quality);
        };
        if (pictures.isEmpty()) encode("PNG", -1);
        else {
            type = QStringLiteral("image/jpeg");
            for (const int quality : {95, 85, 70}) {
                if (encode("JPEG", quality) && bytes.size() <= ReplyPhoto::MaxBytes) break;
                bytes.clear();
            }
        }
    }
    if (pictured && (bytes.isEmpty() || bytes.size() > ReplyPhoto::MaxBytes)) {
        if (done) done(false, i18n("Could not prepare the picture. Try smaller images."));
        return;
    }
    // As the phone's study mode: a note from this device, origin.kind "phone_page".
    QJsonObject origin{{QStringLiteral("kind"), QStringLiteral("phone_page")},
                       {QStringLiteral("device"), QStringLiteral("mac")},
                       {QStringLiteral("stroke_count"), drawn ? int(page.drawing.strokes().size()) : 0}};
    if (page.page > 0) origin.insert(QStringLiteral("page"), page.page);
    if (page.pages > 0) origin.insert(QStringLiteral("pages"), page.pages);
    if (!page.documentName.isEmpty()) origin.insert(QStringLiteral("document_name"), page.documentName);
    // What this page adds (Ask About This: the overlay's conversation and mark); never in place of
    // the fields above.
    for (auto it = page.origin.constBegin(); it != page.origin.constEnd(); ++it) {
        if (!origin.contains(it.key())) origin.insert(it.key(), it.value());
    }
    QJsonObject body{{QStringLiteral("note_id"), page.noteId.isEmpty() ? QUuid::createUuid().toString(QUuid::WithoutBraces) : page.noteId},
                     {QStringLiteral("title"), page.title.trimmed().left(200)},
                     {QStringLiteral("origin"), origin}};
    if (pictured)
        body.insert(QStringLiteral("image"),
                    QJsonObject{{QStringLiteral("media_type"), type}, {QStringLiteral("data_base64"), QString::fromLatin1(bytes.toBase64())}});
    if (!words.isEmpty()) body.insert(QStringLiteral("message"), words);
    if (!page.documentId.isEmpty()) body.insert(QStringLiteral("document_id"), page.documentId);
    if (!page.documentFilename.isEmpty()) body.insert(QStringLiteral("document_filename"), page.documentFilename);
    if (!page.reviewCardId.isEmpty()) body.insert(QStringLiteral("review_card_id"), page.reviewCardId);
    m_client->post(QStringLiteral("/v1/agent-notes"), body, this, [this, pictured, done = std::move(done)](const Client::WriteResult &result) {
        DeveloperLog::record(result.failure == Client::Failure::None ? QStringLiteral("agent_notes.page.sent") : QStringLiteral("agent_notes.page.failed"),
                             {{QStringLiteral("status"), result.status}, {QStringLiteral("pictured"), pictured}});
        if (result.failure != Client::Failure::None) {
            // A server before agent_note_text_pages_v1 wants a picture with every note.
            const bool tooOld = !pictured && result.status == 400 && result.error.contains(QLatin1String("image is required"));
            if (done) done(false, tooOld ? i18n("The server takes a note without a page only after its next update. Open a PDF and send its page instead.") : result.error);
            return;
        }
        refresh();
        if (done) done(true, {});
    });
}

void Center::deleteNote(const QString &noteId, std::function<void(bool, const QString &)> done)
{
    m_client->remove(QStringLiteral("/v1/agent-notes/%1").arg(noteId), this, [this, noteId, done = std::move(done)](const Client::WriteResult &result) {
        // Gone already counts as deleted.
        const bool gone = result.failure == Client::Failure::None || result.errorCode == QLatin1String("agent_note_not_found");
        if (gone) {
            const auto before = m_notes.size();
            m_notes.erase(std::remove_if(m_notes.begin(), m_notes.end(), [&](const Note &note) { return note.id == noteId; }), m_notes.end());
            m_drafts.remove(noteId);
            m_answers.remove(noteId);
            m_answeredAt.remove(noteId);
            m_choices.remove(noteId);
            const bool unlisted = m_unlisted.remove(noteId) > 0;
            if (m_notes.size() != before || unlisted) {
                m_signature = signatureOf(m_notes);
                Q_EMIT notesChanged();
                emitUnreadIfChanged();
            }
        }
        if (done) done(gone, gone ? QString() : result.error);
    });
}

void Center::schedule(int ms)
{
    m_timer->start(qMax(0, ms));
}

void Center::poll()
{
    if (m_inFlight) {
        m_refreshAgain = true;
        return;
    }
    m_inFlight = true;
    Q_EMIT stateChanged();
    m_client->list(watchingNow() ? WatchingLimit : IdleLimit, this, [this](const Client::Result &result) { finished(result); });
}

void Center::finished(const Client::Result &result)
{
    m_inFlight = false;
    const bool again = std::exchange(m_refreshAgain, false);
    if (result.failure != Client::Failure::None) {
        if (m_lastFailure != result.failure) {
            // The status and the network error say whether the server or the connection failed.
            DeveloperLog::record(QStringLiteral("agent_notes.list.failed"),
                                 {{QStringLiteral("failure"), int(result.failure)},
                                  {QStringLiteral("http_status"), result.httpStatus},
                                  {QStringLiteral("network_error"), result.networkError}});
        }
        m_lastFailure = result.failure;
        m_lastError = result.error;
        ++m_failures;
        int delay = watchingNow() ? WatchingIntervalMs : IdleIntervalMs;
        if (result.failure == Client::Failure::NotConnected || result.failure == Client::Failure::Unsupported
            || result.failure == Client::Failure::Unauthorized) {
            delay = 30 * 60 * 1000;
        } else {
            for (int step = 1; step < m_failures && delay < 10 * 60 * 1000; ++step) delay *= 2;
            delay = qMin(delay, 10 * 60 * 1000);
        }
        Q_EMIT stateChanged();
        if (again) poll();
        else if (m_started || m_watching) schedule(delay);
        return;
    }
    m_failures = 0;
    m_lastFailure = Client::Failure::None;
    m_lastError.clear();
    m_lastUpdated = m_clock();
    // The server's list is the one already shown (304), or the same notes came again.
    const bool changed = !result.notModified && apply(result.notes);
    m_unchangedPolls = changed ? 0 : qMin(m_unchangedPolls + 1, 16);
    Q_EMIT stateChanged();
    if (again) {
        poll();
        return;
    }
    if (!m_started && !m_watching) return;
    int delay = pollInterval();
    // A new note still inside its grace period: look again once it ends.
    const QDateTime now = m_clock();
    for (const Note &note : std::as_const(m_notes)) {
        if (note.sequence <= m_state.notificationBaseline() || m_state.isDecided(note.id) || !note.createdAt.isValid()) continue;
        const qint64 remaining = qint64(GracePeriodSeconds) * 1000 - note.createdAt.msecsTo(now);
        if (remaining > 0) delay = int(qBound(qint64(2000), remaining + 1000, qint64(delay)));
    }
    schedule(delay);
}

bool Center::apply(const QList<Note> &fetched)
{
    QList<Note> merged;
    if (!fetched.isEmpty()) {
        qint64 lowest = fetched.first().sequence;
        for (const Note &note : fetched) lowest = qMin(lowest, note.sequence);
        // The answer is the newest notes: everything from its lowest sequence up is what the
        // server has now (a note missing there was deleted); older notes stay as they were.
        // Mark notes are never listed, also when a server before reading_overlay_mark_notes_v1
        // lists them, nor Copy for agent's text (the owner's own pages for an agent).
        std::copy_if(fetched.cbegin(), fetched.cend(), std::back_inserter(merged), [](const Note &note) { return !note.isUnlisted(); });
        for (const Note &note : std::as_const(m_notes)) {
            if (note.sequence < lowest) merged.append(note);
        }
        std::sort(merged.begin(), merged.end(), [](const Note &a, const Note &b) { return a.sequence > b.sequence; });
    }
    m_notes = merged;
    if (m_state.notificationBaseline() < 0) {
        m_state.setNotificationBaseline(m_notes.isEmpty() ? 0 : m_notes.first().sequence);
    }
    const bool firstList = !std::exchange(m_listed, true);
    decideNotifications();
    const QByteArray signature = signatureOf(m_notes);
    const bool changed = firstList || signature != m_signature;
    if (changed) {
        m_signature = signature;
        Q_EMIT notesChanged();
    }
    emitUnreadIfChanged();
    return changed;
}

void Center::merge(const QList<Note> &fetched)
{
    bool changed = false;
    for (const Note &note : fetched) {
        if (note.isUnlisted()) continue;  // never listed (apply())
        auto existing = std::find_if(m_notes.begin(), m_notes.end(), [&](const Note &known) { return known.id == note.id; });
        if (existing == m_notes.end()) {
            m_notes.append(note);
            changed = true;
        } else {
            *existing = note;
        }
    }
    if (changed) std::sort(m_notes.begin(), m_notes.end(), [](const Note &a, const Note &b) { return a.sequence > b.sequence; });
    const QByteArray signature = signatureOf(m_notes);
    if (signature != m_signature) {
        m_signature = signature;
        Q_EMIT notesChanged();
    }
    emitUnreadIfChanged();
}

void Center::fetchDocuments(const QStringList &documentIds)
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    int asked = 0;
    for (const QString &id : documentIds) {
        if (id.isEmpty() || asked >= 20) continue;
        if (m_documentFetched.contains(id) && now - m_documentFetched.value(id) < 60 * 1000) continue;
        m_documentFetched.insert(id, now);
        ++asked;
        m_client->list(200, this, [this, id](const Client::Result &result) {
            if (result.failure != Client::Failure::None) {
                m_documentFetched.remove(id);  // asked again next time
                return;
            }
            merge(result.notes);
        }, id);
    }
}

void Center::decideNotifications()
{
    const QDateTime now = m_clock();
    QList<Note> attention;
    for (auto it = m_notes.crbegin(); it != m_notes.crend(); ++it) {
        const Note &note = *it;
        if (note.sequence <= m_state.notificationBaseline() || m_state.isDecided(note.id)) continue;
        if (!isUnread(note) || !note.createdAt.isValid()) {
            m_state.markDecided(note.id);
            continue;
        }
        const qint64 age = note.createdAt.secsTo(now);
        if (age > NotifyWithinSeconds) {
            m_state.markDecided(note.id);
            continue;
        }
        if (age < GracePeriodSeconds) {
            // Decided again when its grace period is over, whether or not the list is asked for by then.
            const qint64 remainingMs = (GracePeriodSeconds - age) * 1000 + 500;
            if (!m_decideTimer->isActive() || m_decideTimer->remainingTime() > remainingMs) m_decideTimer->start(int(remainingMs));
            continue;
        }
        m_state.markDecided(note.id);
        attention.append(note);
    }
    // Several at once (the Mac was asleep): the newest few, not a stack of banners.
    const qsizetype first = qMax<qsizetype>(0, attention.size() - MaxAttentionPerPass);
    for (qsizetype index = first; index < attention.size(); ++index) Q_EMIT noteNeedsAttention(attention.at(index));
}

QString relativeTime(const QDateTime &time, const QDateTime &now)
{
    if (!time.isValid()) return {};
    const QDateTime local = time.toLocalTime();
    const QDate today = now.toLocalTime().date();
    const QLocale locale;
    const QString clock = locale.toString(local.time(), QLocale::ShortFormat);
    const qint64 days = local.date().daysTo(today);
    if (days == 0) return i18nc("@info time of today", "Today, %1", clock);
    if (days == 1) return i18nc("@info time of yesterday", "Yesterday, %1", clock);
    if (days > 1 && days < 7) return i18nc("@info weekday, time", "%1, %2", locale.dayName(local.date().dayOfWeek(), QLocale::LongFormat), clock);
    return locale.toString(local, QLocale::ShortFormat);
}

}

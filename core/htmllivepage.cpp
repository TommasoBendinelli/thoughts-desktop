// SPDX-License-Identifier: GPL-2.0-or-later
#include "htmllivepage.h"
#include "../part/thoughtsplatform.h"

#include <QCryptographicHash>
#include <QDebug>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QPixmap>
#include <QPolygonF>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QSettings>
#include <QStandardPaths>
#include <QStringDecoder>

#include <algorithm>

namespace
{
using namespace Thoughts;

// One tag of an HTML text: what the snapshot and stub rules need of the HTML tokenizer.
struct Tag {
    qsizetype start = 0; // its '<'
    qsizetype end = 0; // one past its '>'
    QString name; // lower case
    bool closing = false;
    QStringView attributes;
};

bool isSpace(QChar c)
{
    return c == QLatin1Char(' ') || c == QLatin1Char('\t') || c == QLatin1Char('\n') || c == QLatin1Char('\r') || c == QLatin1Char('\f');
}

bool isAsciiLetter(QChar c)
{
    return (c >= QLatin1Char('a') && c <= QLatin1Char('z')) || (c >= QLatin1Char('A') && c <= QLatin1Char('Z'));
}

// Elements whose content is text up to their closing tag (no tags inside).
bool isRawText(const QString &name)
{
    static const QStringList names{QStringLiteral("script"), QStringLiteral("style"), QStringLiteral("textarea"), QStringLiteral("title"),
                                   QStringLiteral("xmp"), QStringLiteral("iframe"), QStringLiteral("noembed"), QStringLiteral("noframes"),
                                   QStringLiteral("noscript"), QStringLiteral("plaintext")};
    return names.contains(name);
}

// Visits the tags of @p html in order: comments, doctypes and the text of raw-text elements are
// stepped over (their closing tags are visited). @p visit returns false to stop.
template<typename Visit>
void forEachTag(QStringView html, Visit visit)
{
    const qsizetype n = html.size();
    qsizetype i = 0;
    while (i < n) {
        const qsizetype lt = html.indexOf(QLatin1Char('<'), i);
        if (lt < 0) return;
        const QStringView rest = html.mid(lt);
        if (rest.startsWith(QLatin1String("<!--"))) {
            const qsizetype end = html.indexOf(QLatin1String("-->"), lt + 4);
            i = end < 0 ? n : end + 3;
            continue;
        }
        if (rest.startsWith(QLatin1String("<!")) || rest.startsWith(QLatin1String("<?"))) {
            const qsizetype end = html.indexOf(QLatin1Char('>'), lt);
            i = end < 0 ? n : end + 1;
            continue;
        }
        qsizetype j = lt + 1;
        Tag tag;
        tag.start = lt;
        if (j < n && html[j] == QLatin1Char('/')) {
            tag.closing = true;
            ++j;
        }
        if (j >= n || !isAsciiLetter(html[j])) {
            i = lt + 1;
            continue;
        }
        const qsizetype nameStart = j;
        while (j < n && !isSpace(html[j]) && html[j] != QLatin1Char('/') && html[j] != QLatin1Char('>')) ++j;
        tag.name = html.mid(nameStart, j - nameStart).toString().toLower();
        const qsizetype attributesStart = j;
        // To the '>' that ends the tag: a quote opens a value only after '='.
        QChar quote;
        QChar last;
        while (j < n) {
            const QChar c = html[j];
            if (!quote.isNull()) {
                if (c == quote) quote = QChar();
            } else if ((c == QLatin1Char('"') || c == QLatin1Char('\'')) && last == QLatin1Char('=')) {
                quote = c;
            } else if (c == QLatin1Char('>')) {
                break;
            }
            if (!isSpace(c)) last = c;
            ++j;
        }
        tag.attributes = html.mid(attributesStart, j - attributesStart);
        tag.end = j < n ? j + 1 : n;
        if (!visit(tag)) return;
        i = tag.end;
        if (!tag.closing && isRawText(tag.name)) {
            // The element's text ends at its closing tag.
            const QString closing = QStringLiteral("</") + tag.name;
            qsizetype k = i;
            while (true) {
                k = html.indexOf(closing, k, Qt::CaseInsensitive);
                if (k < 0) return;
                const qsizetype after = k + closing.size();
                if (after >= n || isSpace(html[after]) || html[after] == QLatin1Char('>') || html[after] == QLatin1Char('/')) break;
                k = after;
            }
            i = k;
        }
    }
}

QString decodeEntities(QStringView text)
{
    if (!text.contains(QLatin1Char('&'))) return text.toString();
    static const QHash<QString, QString> named{{QStringLiteral("amp"), QStringLiteral("&")},   {QStringLiteral("lt"), QStringLiteral("<")},
                                               {QStringLiteral("gt"), QStringLiteral(">")},    {QStringLiteral("quot"), QStringLiteral("\"")},
                                               {QStringLiteral("apos"), QStringLiteral("'")}, {QStringLiteral("nbsp"), QString(QChar(0xa0))}};
    QString out;
    out.reserve(text.size());
    qsizetype i = 0;
    while (i < text.size()) {
        const QChar c = text[i];
        const qsizetype semicolon = c == QLatin1Char('&') ? text.indexOf(QLatin1Char(';'), i + 1) : -1;
        if (semicolon > i + 1 && semicolon - i <= 12) {
            const QStringView entity = text.mid(i + 1, semicolon - i - 1);
            QString decoded;
            if (entity.startsWith(QLatin1Char('#'))) {
                bool ok = false;
                const bool hex = entity.size() > 1 && (entity[1] == QLatin1Char('x') || entity[1] == QLatin1Char('X'));
                const uint code = (hex ? entity.mid(2) : entity.mid(1)).toUInt(&ok, hex ? 16 : 10);
                if (ok && code > 0 && code <= 0x10ffff && !(code >= 0xd800 && code <= 0xdfff)) {
                    const char32_t point = code;
                    decoded = QString::fromUcs4(&point, 1);
                }
            } else {
                decoded = named.value(entity.toString());
            }
            if (!decoded.isEmpty()) {
                out += decoded;
                i = semicolon + 1;
                continue;
            }
        }
        out += c;
        ++i;
    }
    return out;
}

// The attributes of a tag (names in lower case, values decoded; the first of a name wins).
QHash<QString, QString> attributesOf(QStringView text)
{
    QHash<QString, QString> out;
    const qsizetype n = text.size();
    qsizetype i = 0;
    while (i < n) {
        while (i < n && (isSpace(text[i]) || text[i] == QLatin1Char('/'))) ++i;
        if (i >= n) break;
        const qsizetype nameStart = i;
        while (i < n && !isSpace(text[i]) && text[i] != QLatin1Char('=') && text[i] != QLatin1Char('>') && text[i] != QLatin1Char('/')) ++i;
        const QString name = text.mid(nameStart, i - nameStart).toString().toLower();
        while (i < n && isSpace(text[i])) ++i;
        QString value;
        if (i < n && text[i] == QLatin1Char('=')) {
            ++i;
            while (i < n && isSpace(text[i])) ++i;
            if (i < n && (text[i] == QLatin1Char('"') || text[i] == QLatin1Char('\''))) {
                const QChar quote = text[i];
                const qsizetype end = text.indexOf(quote, i + 1);
                const qsizetype stop = end < 0 ? n : end;
                value = decodeEntities(text.mid(i + 1, stop - i - 1));
                i = end < 0 ? n : end + 1;
            } else {
                const qsizetype valueStart = i;
                while (i < n && !isSpace(text[i]) && text[i] != QLatin1Char('>')) ++i;
                value = decodeEntities(text.mid(valueStart, i - valueStart));
            }
        }
        if (!name.isEmpty() && !out.contains(name)) out.insert(name, value);
    }
    return out;
}

QString escaped(const QString &text)
{
    QString out = text.toHtmlEscaped();
    out.replace(QLatin1Char('\''), QStringLiteral("&#39;"));
    return out;
}

QString headText(const QByteArray &html, qint64 scanLimit)
{
    return QString::fromUtf8(html.left(scanLimit));
}

QByteArray readHead(const QString &file, qint64 limit)
{
    QFile page(file);
    return page.open(QIODevice::ReadOnly) ? page.read(limit) : QByteArray();
}

bool validUtf8(const QByteArray &bytes)
{
    QStringDecoder decoder(QStringDecoder::Utf8);
    const QString text = decoder.decode(bytes);
    Q_UNUSED(text)
    return !decoder.hasError();
}

QString sha256Of(const QByteArray &bytes)
{
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

QString sha256OfFile(const QString &path, qint64 limit)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || file.size() < 1 || file.size() > limit) return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    return hash.addData(&file) ? QString::fromLatin1(hash.result().toHex()) : QString();
}

QString writesRoot()
{
    return QDir(Platform::applicationDataRoot()).filePath(QStringLiteral("html-page-writes"));
}

QJsonObject readWrites()
{
    QFile file(QDir(writesRoot()).filePath(QStringLiteral("writes.json")));
    if (!file.open(QIODevice::ReadOnly) || file.size() > 4000000) return {};
    return QJsonDocument::fromJson(file.readAll()).object();
}

bool storeWrites(const QJsonObject &writes)
{
    QDir().mkpath(writesRoot());
    QSaveFile file(QDir(writesRoot()).filePath(QStringLiteral("writes.json")));
    return file.open(QIODevice::WriteOnly) && file.write(QJsonDocument(writes).toJson()) >= 0 && file.commit();
}

void forgetWrite(const QString &path)
{
    QJsonObject writes = readWrites();
    const QString sha = writes.value(path).toString();
    if (!writes.contains(path)) return;
    writes.remove(path);
    storeWrites(writes);
    // Its copy, unless another page was written with the same bytes.
    for (auto it = writes.constBegin(); it != writes.constEnd(); ++it) {
        if (it.value().toString() == sha) return;
    }
    if (QRegularExpression(QStringLiteral("^[0-9a-f]{64}$")).match(sha).hasMatch()) QFile::remove(QDir(writesRoot()).filePath(sha));
}

std::function<bool(const QString &)> &trashForTests()
{
    static std::function<bool(const QString &)> trash;
    return trash;
}

const QString AllowedOriginsKey = QStringLiteral("html-live-pages/allowed-origins");
}

namespace Thoughts::LivePage
{
QUrl validAddress(const QString &text, QString *error)
{
    const auto fail = [error](const QString &why) {
        if (error) *error = why;
        return QUrl();
    };
    const QString address = text.trimmed();
    if (address.isEmpty()) return fail(QStringLiteral("The live page names no address."));
    if (address.size() > AddressLimit) return fail(QStringLiteral("The address is longer than %1 characters.").arg(AddressLimit));
    if (std::any_of(address.cbegin(), address.cend(), [](QChar c) { return c.unicode() <= 32 || c.unicode() == 127; }))
        return fail(QStringLiteral("The address has spaces or control characters in it."));
    const QUrl url(address, QUrl::StrictMode);
    const QString scheme = url.scheme().toLower();
    if (!url.isValid() || url.isRelative()) return fail(QStringLiteral("The address is not an absolute URL."));
    if (scheme != QLatin1String("http") && scheme != QLatin1String("https")) return fail(QStringLiteral("The address is not an http or https URL."));
    if (url.host().isEmpty()) return fail(QStringLiteral("The address has no host."));
    if (url.authority(QUrl::FullyEncoded).contains(QLatin1Char('@')) || !url.userName().isEmpty() || !url.password().isEmpty())
        return fail(QStringLiteral("The address has a user name or password in it."));
    if (error) error->clear();
    return url;
}

QString metaContent(const QByteArray &html, const QString &name, qint64 scanLimit)
{
    const QString text = headText(html, scanLimit);
    QString found;
    forEachTag(text, [&](const Tag &tag) {
        if (tag.closing || tag.name != QLatin1String("meta")) return true;
        const auto attributes = attributesOf(tag.attributes);
        if (attributes.value(QStringLiteral("name")).compare(name, Qt::CaseInsensitive) != 0) return true;
        found = attributes.value(QStringLiteral("content"));
        if (found.isNull()) found = QLatin1String("");
        return false;
    });
    return found;
}

QString title(const QByteArray &html, qint64 scanLimit)
{
    const QString text = headText(html, scanLimit);
    QString found;
    forEachTag(text, [&](const Tag &tag) {
        if (tag.closing || tag.name != QLatin1String("title")) return true;
        const qsizetype close = text.indexOf(QLatin1String("</title"), tag.end, Qt::CaseInsensitive);
        found = decodeEntities(QStringView(text).mid(tag.end, (close < 0 ? text.size() : close) - tag.end)).simplified();
        return false;
    });
    return found;
}

QUrl stubAddress(const QByteArray &html)
{
    // A malformed stub is shown as the embedded page it is (sealed off), never loaded.
    if (html.isEmpty() || html.size() > StubLimit || !validUtf8(html) || html.toLower().contains("<script")) return {};
    const QString content = metaContent(html, QStringLiteral("thoughts-live-page"), StubLimit);
    return content.isNull() ? QUrl() : validAddress(content);
}

QUrl stubAddressOfFile(const QString &file)
{
    if (QFileInfo(file).size() > StubLimit) return {};
    return stubAddress(readHead(file, StubLimit + 1));
}

QUrl snapshotSource(const QByteArray &html)
{
    if (stubAddress(html).isValid()) return {};
    const QString content = metaContent(html, QStringLiteral("thoughts-live-source"));
    return content.isNull() ? QUrl() : validAddress(content);
}

QUrl snapshotSourceOfFile(const QString &file)
{
    return snapshotSource(readHead(file, 256 * 1024));
}

QString origin(const QUrl &address)
{
    const QUrl url = validAddress(address.toString(QUrl::FullyEncoded));
    if (!url.isValid()) return {};
    QUrl out;
    out.setScheme(url.scheme().toLower());
    out.setHost(url.host(QUrl::FullyEncoded).toLower());
    const int fallback = out.scheme() == QLatin1String("https") ? 443 : 80;
    const int port = url.port(fallback);
    out.setPort(port == fallback ? -1 : port);
    return out.toString(QUrl::FullyEncoded);
}

bool navigationStays(const QUrl &address, const QUrl &target, bool mainFrame)
{
    const QString scheme = target.scheme().toLower();
    if (scheme == QLatin1String("about")) return true;
    if (!mainFrame) return scheme == QLatin1String("http") || scheme == QLatin1String("https") || scheme == QLatin1String("data") || scheme == QLatin1String("blob");
    const QString here = origin(address);
    if (here.isEmpty()) return false;
    if (origin(target) == here) return true;
    // An http address its server moves to https on the same host (a common redirect).
    const QUrl from = validAddress(address.toString(QUrl::FullyEncoded));
    const QUrl to = validAddress(target.toString(QUrl::FullyEncoded));
    return from.scheme().toLower() == QLatin1String("http") && to.scheme().toLower() == QLatin1String("https")
        && from.host(QUrl::FullyEncoded).toLower() == to.host(QUrl::FullyEncoded).toLower();
}

bool isBrowserLink(const QUrl &target)
{
    const QString scheme = target.scheme().toLower();
    return target.isValid() && (scheme == QLatin1String("http") || scheme == QLatin1String("https") || scheme == QLatin1String("mailto"));
}

QString webPagePath(const QUrl &address)
{
    const QString scheme = address.scheme().toLower();
    if (!address.isValid() || address.host().isEmpty() || (scheme != QLatin1String("http") && scheme != QLatin1String("https"))) return {};
    const QString path = address.adjusted(QUrl::RemoveFragment).toString(QUrl::FullyEncoded);
    return path.size() <= 1024 ? path : QString();
}

bool isWebPagePath(const QString &path)
{
    return path.startsWith(QLatin1String("http://"), Qt::CaseInsensitive) || path.startsWith(QLatin1String("https://"), Qt::CaseInsensitive);
}

QString webPageSha256(const QString &path)
{
    return QString::fromLatin1(QCryptographicHash::hash(path.toUtf8(), QCryptographicHash::Sha256).toHex());
}

QByteArray stubHtml(const QUrl &address, const QString &title)
{
    const QUrl url = validAddress(address.toString(QUrl::FullyEncoded));
    if (!url.isValid()) return {};
    const QString href = escaped(url.toString(QUrl::FullyEncoded));
    QString name = title.simplified().left(200);
    if (name.isEmpty()) name = url.host();
    const QString head = QStringLiteral("<!doctype html>\n<html lang=\"en\"><head><meta charset=\"utf-8\">\n<meta name=\"thoughts-live-page\" content=\"%1\">\n<title>%2</title></head>\n")
                             .arg(href, escaped(name));
    QByteArray stub = (head + QStringLiteral("<body><p>Live page: <a href=\"%1\">%1</a>.\nIt opens in Thoughts, on a device that can reach this address.</p></body></html>\n").arg(href)).toUtf8();
    // A long address with much to escape: the stub without the link still says it is live.
    if (stub.size() > StubLimit) stub = (head + QStringLiteral("<body><p>Live page. It opens in Thoughts.</p></body></html>\n")).toUtf8();
    return stub.size() <= StubLimit ? stub : QByteArray();
}

QByteArray finishSnapshot(const QString &serialized, const QUrl &address, const QString &title, const QDateTime &takenAt, const QString &shownTime, QString *error)
{
    struct Edit {
        qsizetype start;
        qsizetype end;
        QString text;
    };
    QList<Edit> edits;
    qsizetype headInsert = -1;
    qsizetype htmlInsert = -1;
    qsizetype headClose = -1;
    qsizetype bodyInsert = -1;
    bool inHead = false;
    const QString source = escaped(address.toString(QUrl::FullyEncoded));
    const bool ownTitle = !title.simplified().isEmpty();
    static const QStringList dropped{QStringLiteral("thoughts-live-page"), QStringLiteral("thoughts-live-source"), QStringLiteral("thoughts-snapshot-at")};
    // What was only part of the live page: its scripts, base address, charset and http-equiv
    // instructions (refresh, CSP), and earlier live or snapshot marks.
    forEachTag(serialized, [&](const Tag &tag) {
        if (tag.closing) {
            if (tag.name == QLatin1String("head") && headClose < 0) {
                headClose = tag.start;
                inHead = false;
            }
            return true;
        }
        if (tag.name == QLatin1String("html") && htmlInsert < 0) {
            htmlInsert = tag.end;
        } else if (tag.name == QLatin1String("head") && headInsert < 0) {
            headInsert = tag.end;
            inHead = true;
        } else if (tag.name == QLatin1String("body") && bodyInsert < 0) {
            bodyInsert = tag.end;
            inHead = false;
        } else if (tag.name == QLatin1String("script") || (tag.name == QLatin1String("title") && inHead && ownTitle)) {
            const QString closing = QStringLiteral("</") + tag.name;
            qsizetype close = serialized.indexOf(closing, tag.end, Qt::CaseInsensitive);
            qsizetype end = close < 0 ? serialized.size() : serialized.indexOf(QLatin1Char('>'), close);
            end = end < 0 ? serialized.size() : end + 1;
            edits.append({tag.start, end, QString()});
        } else if (tag.name == QLatin1String("base")) {
            edits.append({tag.start, tag.end, QString()});
        } else if (tag.name == QLatin1String("meta")) {
            const auto attributes = attributesOf(tag.attributes);
            if (attributes.contains(QStringLiteral("charset")) || attributes.contains(QStringLiteral("http-equiv"))
                || dropped.contains(attributes.value(QStringLiteral("name")).toLower()))
                edits.append({tag.start, tag.end, QString()});
        }
        return true;
    });
    const QString utc = takenAt.toUTC().toString(Qt::ISODate);
    QString head = QStringLiteral("<meta charset=\"utf-8\">\n<meta name=\"thoughts-live-source\" content=\"%1\">\n<meta name=\"thoughts-snapshot-at\" content=\"%2\">\n")
                       .arg(source, escaped(utc));
    if (ownTitle) head += QStringLiteral("<title>%1</title>\n").arg(escaped(title.simplified()));
    const QString line = QStringLiteral(
                             "<div data-thoughts-snapshot=\"\" style=\"all:initial;display:block;box-sizing:border-box;margin:0;padding:6px 12px;"
                             "font:13px/1.4 -apple-system,BlinkMacSystemFont,'Segoe UI',sans-serif;color:#3c3c3c;background:#f1f1f1;border-bottom:1px solid #d6d6d6\">"
                             "Snapshot of <a href=\"%1\" style=\"color:inherit\">%1</a>, %2</div>\n")
                             .arg(source, escaped(shownTime));
    if (headInsert >= 0) {
        edits.append({headInsert, headInsert, QStringLiteral("\n") + head});
    } else if (htmlInsert >= 0) {
        edits.append({htmlInsert, htmlInsert, QStringLiteral("<head>\n") + head + QStringLiteral("</head>")});
    } else {
        edits.append({0, 0, QStringLiteral("<head>\n") + head + QStringLiteral("</head>")});
    }
    if (bodyInsert >= 0) {
        edits.append({bodyInsert, bodyInsert, QStringLiteral("\n") + line});
    } else {
        // No <body> tag: the parser starts the body after the head.
        qsizetype at = headClose >= 0 ? serialized.indexOf(QLatin1Char('>'), headClose) + 1 : headInsert >= 0 ? headInsert : htmlInsert >= 0 ? htmlInsert : 0;
        edits.append({at, at, line});
    }
    // In order; an insertion at a removed range's start goes before the removal.
    std::stable_sort(edits.begin(), edits.end(), [](const Edit &a, const Edit &b) { return a.start < b.start || (a.start == b.start && a.end == a.start && b.end != b.start); });
    QString out = QStringLiteral("<!doctype html>\n");
    out.reserve(serialized.size() + 2048);
    qsizetype at = 0;
    for (const Edit &edit : std::as_const(edits)) {
        if (edit.start < at) continue; // inside a range already removed
        out += QStringView(serialized).mid(at, edit.start - at);
        out += edit.text;
        at = edit.end;
    }
    out += QStringView(serialized).mid(at);
    QByteArray bytes = out.toUtf8();
    if (bytes.size() > PageLimit) {
        if (error) *error = QStringLiteral("The snapshot is larger than 100 MB, the limit of a page.");
        return {};
    }
    if (error) error->clear();
    return bytes;
}

bool originAllowed(const QString &origin)
{
    return !origin.isEmpty() && QSettings().value(AllowedOriginsKey).toStringList().contains(origin);
}

void allowOrigin(const QString &origin)
{
    if (origin.isEmpty()) return;
    QSettings settings;
    QStringList origins = settings.value(AllowedOriginsKey).toStringList();
    if (origins.contains(origin)) return;
    origins.append(origin);
    settings.setValue(AllowedOriginsKey, origins);
}

void forgetOrigins()
{
    QSettings().remove(AllowedOriginsKey);
}

bool rememberWrite(const QString &path, const QByteArray &bytes, QString *error)
{
    const QString sha = sha256Of(bytes);
    const QString copy = QDir(writesRoot()).filePath(sha);
    if (sha256OfFile(copy, PageLimit) != sha) {
        QDir().mkpath(writesRoot());
        QSaveFile file(copy);
        if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit()) {
            if (error) *error = QStringLiteral("Could not keep a copy of the page: %1").arg(file.errorString());
            return false;
        }
    }
    QJsonObject writes = readWrites();
    const QString previous = writes.value(path).toString();
    writes.insert(path, sha);
    if (!storeWrites(writes)) {
        if (error) *error = QStringLiteral("Could not remember the written page.");
        return false;
    }
    // The copy of what this page was written with before (unless still in use).
    if (!previous.isEmpty() && previous != sha) {
        bool used = false;
        for (auto it = writes.constBegin(); it != writes.constEnd(); ++it) used = used || it.value().toString() == previous;
        if (!used && QRegularExpression(QStringLiteral("^[0-9a-f]{64}$")).match(previous).hasMatch()) QFile::remove(QDir(writesRoot()).filePath(previous));
    }
    return true;
}

HtmlAttachmentTarget writtenPage(const QString &path, const HtmlAttachmentTarget &built, const QString &docsRoot)
{
    const QString sha = readWrites().value(path).toString();
    if (sha.isEmpty()) return {};
    // Built (the PDFs carry it now), or the page changed since (another device, Sync): the bundle's.
    if ((built.isValid() && built.sha256 == sha) || docsRoot.isEmpty() || sha256OfFile(QDir(docsRoot).filePath(path), PageLimit) != sha) {
        forgetWrite(path);
        return {};
    }
    const QString copy = QDir(writesRoot()).filePath(sha);
    if (sha256OfFile(copy, PageLimit) != sha) {
        forgetWrite(path);
        return {};
    }
    HtmlAttachmentTarget target;
    target.path = path;
    target.file = copy;
    target.sha256 = sha;
    return target;
}

void forgetWrites()
{
    QDir(writesRoot()).removeRecursively();
}

bool writeLibraryPage(const QString &docsRoot, const QString &path, const QByteArray &bytes, QString *error)
{
    const auto fail = [error](const QString &why) {
        if (error) *error = why;
        return false;
    };
    if (!isHtmlSourcePath(path)) return fail(QStringLiteral("This is not a page of a source folder."));
    if (bytes.isEmpty() || bytes.size() > PageLimit || !validUtf8(bytes)) return fail(QStringLiteral("A page must be a UTF-8 HTML file no larger than 100 MB."));
    const QString folder = htmlSourceFolder(path);
    if (docsRoot.isEmpty() || !QFileInfo(QDir(docsRoot).filePath(folder)).isDir())
        return fail(QStringLiteral("The page's folder %1 is not on this computer.").arg(folder));
    const QString file = QDir(docsRoot).filePath(path);
    if (!QDir().mkpath(QFileInfo(file).absolutePath())) return fail(QStringLiteral("Could not make the folder of %1.").arg(path));
    QSaveFile save(file);
    if (!save.open(QIODevice::WriteOnly) || save.write(bytes) != bytes.size() || !save.commit())
        return fail(QStringLiteral("Could not write %1: %2").arg(path, save.errorString()));
    if (error) error->clear();
    return true;
}

QString sameAddressKey(const QUrl &address)
{
    QUrl url = validAddress(address.toString(QUrl::FullyEncoded));
    if (!url.isValid()) return {};
    url = url.adjusted(QUrl::RemoveFragment);
    url.setScheme(url.scheme().toLower());
    url.setHost(url.host(QUrl::FullyEncoded).toLower());
    const int fallback = url.scheme() == QLatin1String("https") ? 443 : 80;
    if (url.port() == fallback) url.setPort(-1);
    if (url.path().isEmpty()) url.setPath(QStringLiteral("/"));
    return url.toString(QUrl::FullyEncoded);
}

QString defaultName(const QUrl &address)
{
    const QUrl url = validAddress(address.toString(QUrl::FullyEncoded));
    if (!url.isValid()) return {};
    QString name = url.host();
    const int fallback = url.scheme().toLower() == QLatin1String("https") ? 443 : 80;
    if (url.port(fallback) != fallback) name += QLatin1Char(':') + QString::number(url.port());
    QString path = url.path(QUrl::PrettyDecoded);
    while (path.endsWith(QLatin1Char('/'))) path.chop(1);
    return QString(name + path).left(200);
}

QString findLivePage(const QString &docsRoot, const QStringList &folders, const QUrl &address)
{
    const QString wanted = sameAddressKey(address);
    if (wanted.isEmpty() || docsRoot.isEmpty()) return {};
    for (const QString &folder : folders) {
        if (folder.isEmpty() || htmlSourceFolder(folder + QStringLiteral("/tex/x.html")) != folder) continue;
        const QDir html(QDir(docsRoot).filePath(folder + QStringLiteral("/tex/support/html")));
        for (const QFileInfo &file : html.entryInfoList({QStringLiteral("*.html")}, QDir::Files, QDir::Name)) {
            const QUrl live = stubAddressOfFile(file.absoluteFilePath());
            if (live.isValid() && sameAddressKey(live) == wanted) return folder + QStringLiteral("/tex/support/html/") + file.fileName();
        }
    }
    return {};
}

QString newPagePath(const QString &docsRoot, const QString &folder, const QString &name, const QUrl &address)
{
    if (folder.isEmpty() || htmlSourceFolder(folder + QStringLiteral("/tex/x.html")) != folder) return {};
    // ASCII letters and digits of the name (accents dropped), its words joined by "-".
    const auto slugOf = [](const QString &text) {
        QString slug;
        for (const QChar c : text.normalized(QString::NormalizationForm_KD)) {
            if (c.unicode() < 128 && c.isLetterOrNumber()) slug += c.toLower();
            else if (c.category() != QChar::Mark_NonSpacing && !slug.isEmpty() && !slug.endsWith(QLatin1Char('-'))) slug += QLatin1Char('-');
        }
        slug.truncate(60);
        while (slug.endsWith(QLatin1Char('-'))) slug.chop(1);
        return slug;
    };
    QString slug = slugOf(name);
    if (slug.isEmpty()) slug = slugOf(address.host());
    if (slug.isEmpty()) slug = QStringLiteral("live-page");
    // Names taken, case aside (the Mac's and Windows' file systems ignore it): the folder's files and
    // the pages of its list.
    QSet<QString> taken;
    const QString pages = folder + QStringLiteral("/tex/support/html/");
    const QDir html(QDir(docsRoot).filePath(pages));
    for (const QString &file : html.entryList(QDir::Files | QDir::Dirs | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot)) taken.insert(file.toLower());
    QFile list(QDir(docsRoot).filePath(folder + QStringLiteral("/tex/support/thoughts_html_attachments.txt")));
    if (list.size() <= 16 * 1024 * 1024 && list.open(QIODevice::ReadOnly)) {
        const QJsonObject value = QJsonDocument::fromJson(list.readAll()).object();
        for (const QJsonValue &entry : value.value(QStringLiteral("attachments")).toArray()) {
            const QString path = entry.toObject().value(QStringLiteral("path")).toString();
            if (path.startsWith(pages)) taken.insert(path.mid(pages.size()).toLower());
        }
    }
    for (int number = 1; number < 10000; ++number) {
        const QString file = slug + (number == 1 ? QString() : QStringLiteral("-%1").arg(number)) + QStringLiteral(".html");
        if (!taken.contains(file.toLower())) return pages + file;
    }
    return {};
}

AddedLivePage addLivePage(const QString &docsRoot, const QString &folder, const QStringList &projectFolders, const QString &addressText, const QString &name)
{
    AddedLivePage added;
    const QUrl address = validAddress(addressText, &added.error);
    if (!address.isValid()) return added;
    QStringList folders = projectFolders;
    if (!folders.contains(folder)) folders.prepend(folder);
    added.existing = findLivePage(docsRoot, folders, address);
    if (!added.existing.isEmpty()) return added;
    const QString title = name.simplified().isEmpty() ? defaultName(address) : name.simplified();
    const QByteArray stub = stubHtml(address, title);
    if (stub.isEmpty()) {
        added.error = QStringLiteral("The address is too long for a live page.");
        return added;
    }
    const QString path = newPagePath(docsRoot, folder, title, address);
    if (path.isEmpty()) {
        added.error = QStringLiteral("%1 is not a source folder of the Project.").arg(folder);
        return added;
    }
    if (!writeLibraryPage(docsRoot, path, stub, &added.error)) return added;
    // Opened from here until the folder's PDFs carry it (Sync publishes it, they rebuild).
    QString kept;
    if (!rememberWrite(path, stub, &kept)) qWarning().noquote() << "Live page:" << kept;
    added.path = path;
    return added;
}

QStringList notesLinkingPage(const QString &docsRoot, const QString &page)
{
    QStringList notes;
    const QString folder = htmlSourceFolder(page);
    if (docsRoot.isEmpty() || folder.isEmpty()) return notes;
    const QDir root(docsRoot);
    // thoughts-html:<path> up to white space, a quote, a bracket, a brace or a backslash (as the
    // proposal checks read them): \href{thoughts-html:...} in LaTeX, (thoughts-html:...) in Markdown.
    static const QRegularExpression link(QStringLiteral("thoughts-html:([^\\s{}()<>\\[\\]\"'\\\\]+)"));
    const QString pages = folder + QStringLiteral("/tex/support/html/");
    QDirIterator files(root.filePath(folder), {QStringLiteral("*.tex"), QStringLiteral("*.md"), QStringLiteral("*.markdown")}, QDir::Files,
                       QDirIterator::Subdirectories);
    int read = 0;
    while (files.hasNext() && read < 20000) {
        const QFileInfo info(files.next());
        const QString relative = root.relativeFilePath(info.absoluteFilePath());
        if (relative.startsWith(pages) || info.isSymLink() || info.size() > 32 * 1024 * 1024) continue;
        ++read;
        QFile file(info.absoluteFilePath());
        if (!file.open(QIODevice::ReadOnly)) continue;
        const QString text = QString::fromUtf8(file.readAll());
        if (!text.contains(QLatin1String("thoughts-html:"), Qt::CaseInsensitive)) continue;
        for (auto it = link.globalMatch(text); it.hasNext();) {
            const QString target = QUrl::fromPercentEncoding(it.next().captured(1).section(QLatin1Char('#'), 0, 0).toUtf8());
            if (target == page) {
                notes.append(relative);
                break;
            }
        }
    }
    std::sort(notes.begin(), notes.end());
    return notes;
}

QString pageRemovalsFile()
{
    // FedoraRepository keeps its Sync state, the publisher's with it, in <application data>/thoughts-server.
    return QDir(Platform::applicationDataRoot()).filePath(QStringLiteral("thoughts-server/html-page-removals.json"));
}

bool removeLibraryPage(const QString &docsRoot, const QString &page, QString *error)
{
    const auto fail = [error](const QString &why) {
        if (error) *error = why;
        return false;
    };
    if (!isHtmlSourcePath(page)) return fail(QStringLiteral("This is not a page of a source folder."));
    const QString path = QDir(docsRoot).filePath(page);
    const QFileInfo info(path);
    if (docsRoot.isEmpty() || !info.isFile() || info.isSymLink()) return fail(QStringLiteral("The page %1 is not on this computer.").arg(page));
    const QString sha = sha256OfFile(path, PageLimit);
    if (sha.isEmpty()) return fail(QStringLiteral("Could not read the page %1.").arg(page));
    // Recorded first: a page that went to the Trash unrecorded could come back with the next Sync.
    QFile recordFile(pageRemovalsFile());
    QJsonObject record;
    if (recordFile.open(QIODevice::ReadOnly) && recordFile.size() < 4000000) record = QJsonDocument::fromJson(recordFile.readAll()).object();
    recordFile.close();
    const QJsonObject before = record;
    QJsonObject removed = record.value(QStringLiteral("pages")).toObject();
    removed.insert(page, sha);
    record.insert(QStringLiteral("schema_version"), 1);
    record.insert(QStringLiteral("pages"), removed);
    const auto store = [](const QJsonObject &value) {
        QDir().mkpath(QFileInfo(pageRemovalsFile()).path());
        QSaveFile file(pageRemovalsFile());
        return file.open(QIODevice::WriteOnly) && file.write(QJsonDocument(value).toJson()) >= 0 && file.commit();
    };
    if (!store(record)) return fail(QStringLiteral("Could not remember that the page was removed."));
    bool trashed = false;
    if (const auto &trash = trashForTests()) {
        trashed = trash(path);
    } else if (!QStandardPaths::isTestModeEnabled()) {
        trashed = QFile::moveToTrash(path);
    }
    if (!trashed) {
        if (before.isEmpty()) QFile::remove(pageRemovalsFile());
        else store(before);
#ifdef Q_OS_WIN
        return fail(QStringLiteral("Could not move %1 to the Recycle Bin.").arg(info.fileName()));
#else
        return fail(QStringLiteral("Could not move %1 to the Trash.").arg(info.fileName()));
#endif
    }
    forgetWrite(page);
    if (error) error->clear();
    return true;
}

void setTrashForTests(const std::function<bool(const QString &file)> &trash)
{
    trashForTests() = trash;
}

QColor answeringColor(const QPalette &palette, bool text)
{
    const bool dark = palette.color(QPalette::Base).lightness() < 128;
    if (text) return dark ? QColor(110, 205, 130) : QColor(26, 127, 55);
    return dark ? QColor(70, 190, 100) : QColor(40, 167, 69);
}

QIcon pageKindIcon(PageKind kind, const QPalette &palette)
{
    const QColor ink = palette.color(QPalette::Text);
    const QColor base = palette.color(QPalette::Base);
    // One icon per kind and colours (tabs refresh often; the same icon keeps its cache key).
    static QHash<QString, QIcon> drawn;
    const QString key = QStringLiteral("%1/%2/%3").arg(int(kind)).arg(ink.rgba()).arg(base.rgba());
    if (const auto found = drawn.constFind(key); found != drawn.constEnd()) return *found;
    QIcon icon;
    const QColor grey((ink.red() + base.red()) / 2, (ink.green() + base.green()) / 2, (ink.blue() + base.blue()) / 2);
    for (int size : {16, 20, 24, 32, 40, 48, 64}) {
        QPixmap pixmap(size, size);
        pixmap.fill(Qt::transparent);
        QPainter painter(&pixmap);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.scale(size / 24.0, size / 24.0);
        painter.setPen(QPen(ink, 1.5, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        if (kind == PageKind::Saved) {
            QPainterPath sheet;
            sheet.moveTo(4, 2.5); sheet.lineTo(12, 2.5); sheet.lineTo(16.5, 7); sheet.lineTo(16.5, 10.5);
            sheet.moveTo(10, 21.5); sheet.lineTo(4, 21.5); sheet.lineTo(4, 2.5);
            painter.drawPath(sheet);
            painter.drawPolyline(QPolygonF({QPointF(12, 2.5), QPointF(12, 7), QPointF(16.5, 7)}));
            painter.drawEllipse(QPointF(16, 16), 5.5, 5.5);
            painter.setPen(QPen(ink, 1.2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            painter.drawEllipse(QPointF(16, 16), 2.2, 5.5);
            painter.drawLine(QPointF(10.5, 16), QPointF(21.5, 16));
        } else {
            painter.drawEllipse(QPointF(12, 12), 8.5, 8.5);
            painter.drawEllipse(QPointF(12, 12), 3.6, 8.5);
            painter.drawLine(QPointF(3.5, 12), QPointF(20.5, 12));
            painter.drawLine(QPointF(5.2, 7.5), QPointF(18.8, 7.5));
            painter.drawLine(QPointF(5.2, 16.5), QPointF(18.8, 16.5));
            if (kind != PageKind::Web) {
                painter.setPen(QPen(base, 2));
                painter.setBrush(base);
                painter.drawEllipse(QPointF(18.5, 18.5), 4.6, 4.6);
                if (kind == PageKind::Live) {
                    painter.setPen(QPen(grey, 1.4));
                    painter.setBrush(Qt::NoBrush);
                    painter.drawEllipse(QPointF(18.5, 18.5), 3.2, 3.2);
                } else {
                    painter.setPen(Qt::NoPen);
                    painter.setBrush(kind == PageKind::LiveAnswering ? answeringColor(palette, false) : grey);
                    painter.drawEllipse(QPointF(18.5, 18.5), 3.9, 3.9);
                }
            }
        }
        painter.end();
        icon.addPixmap(pixmap);
    }
    drawn.insert(key, icon);
    return icon;
}
}

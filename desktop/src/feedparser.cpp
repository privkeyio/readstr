#include "feedparser.h"

#include <QCryptographicHash>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSet>
#include <QTimeZone>
#include <QXmlStreamReader>
#include <QXmlStreamWriter>

#include <algorithm>
#include <iterator>

#include "keywordfilter.h"

namespace {
const QString atomNamespace = QStringLiteral("http://www.w3.org/2005/Atom");
// Atom 0.3, whose tagline, issued, and modified elements are still read.
const QString atom03Namespace = QStringLiteral("http://purl.org/atom/ns#");
const QString rdfNamespace = QStringLiteral("http://www.w3.org/1999/02/22-rdf-syntax-ns#");
const QString contentNamespace = QStringLiteral("http://purl.org/rss/1.0/modules/content/");
const QString dublinCoreNamespace = QStringLiteral("http://purl.org/dc/elements/1.1/");
const QString xmlNamespace = QStringLiteral("http://www.w3.org/XML/1998/namespace");

bool fail(QString *error, const QString &message) {
    if (error)
        *error = message;
    return false;
}

// xml:base on any element changes the base for links inside it (Atom uses it;
// a few RSS feeds do too).
QUrl baseOf(const QUrl &base, const QXmlStreamReader &xml) {
    const auto value = xml.attributes().value(xmlNamespace, QLatin1String("base"));
    return value.isEmpty() ? base : base.resolved(QUrl(KeywordFilter::wellFormed(value.toString()).trimmed()));
}

// Only web links survive, so a feed cannot hand the window a javascript: or
// file: URL to open.
QString webLink(const QUrl &base, const QString &text) {
    const QString trimmed = KeywordFilter::wellFormed(text).trimmed();
    if (trimmed.isEmpty())
        return {};
    const QUrl url = base.resolved(QUrl(trimmed));
    const QString scheme = url.scheme().toLower();
    if (!url.isValid() || (scheme != "http" && scheme != "https") || url.host().isEmpty())
        return {};
    return url.toString(QUrl::FullyEncoded);
}

using FeedParser::cleanText;
using FeedParser::summarize;

// Items need a stable key for de-duplication. Feeds without guid, id, or link
// are keyed by their title and content instead.
// A key built from text with a lone surrogate (the link, or the hash of the
// title and content) is built from the U+FFFD readText(), readInnerXml(), and
// jsonText() give for it, so an item keyed that way is added once more after
// an upgrade. That is accepted: its old key came from text the library never
// kept (the link had "%ED%A0%80" for it, and the hash was of the text without
// it).
void finishItem(ParsedItem &item) {
    if (item.guid.isEmpty())
        item.guid = item.url;
    if (item.guid.isEmpty())
        item.guid = FeedParser::fallbackGuid(item.title, item.content);
    if (item.title.isEmpty())
        item.title = QStringLiteral("Untitled");
}

QString escapeHtml(const QString &text) { return text.toHtmlEscaped(); }

// A UTF-16 or UTF-32 document can hold a surrogate that is not half of a
// pair, which QXmlStreamReader passes on as written (a character reference
// to one, or one encoded in UTF-8, is refused). Each is made U+FFFD here, as
// the library would store it, so the summary made from the item's HTML, and
// every pass over its text, reads what the reader shows. Links and xml:base
// are made so in webLink() and baseOf(), and xhtml content in readInnerXml().
QString readText(QXmlStreamReader &xml) {
    return KeywordFilter::wellFormed(xml.readElementText(QXmlStreamReader::IncludeChildElements));
}

// QXmlStreamWriter drops a lone surrogate from character data and attribute
// values, so those are written as U+FFFD here; one it passes on as written
// (in CDATA, a comment, or a processing instruction) is made U+FFFD in
// readInnerXml(). Other tokens, and start tags without one, are copied as
// before. A start tag in a namespace declared outside the content gets the
// declaration of the prefix the writer makes up for it, which a copied one
// lacks.
void writeToken(QXmlStreamWriter &writer, const QXmlStreamReader &xml) {
    using KeywordFilter::wellFormed;
    if (xml.isCharacters() && !xml.isCDATA()) {
        writer.writeCharacters(wellFormed(xml.text().toString()));
        return;
    }
    const auto attributes = xml.attributes();
    const auto lone = [](const QXmlStreamAttribute &attribute) {
        const QString value = attribute.value().toString();
        return wellFormed(value) != value;
    };
    if (!xml.isStartElement() || std::none_of(attributes.cbegin(), attributes.cend(), lone)) {
        writer.writeCurrentToken(xml);
        return;
    }
    // Ends the open start tag, so these declarations go on this element.
    writer.writeCharacters(QString());
    for (const auto &declaration : xml.namespaceDeclarations()) {
        if (declaration.prefix().isEmpty())
            writer.writeDefaultNamespace(declaration.namespaceUri().toString());
        else
            writer.writeNamespace(declaration.namespaceUri().toString(), declaration.prefix().toString());
    }
    writer.writeStartElement(xml.namespaceUri().toString(), xml.name().toString());
    for (const auto &attribute : attributes) {
        const QString value = wellFormed(attribute.value().toString());
        if (attribute.namespaceUri().isEmpty())
            writer.writeAttribute(attribute.qualifiedName().toString(), value);
        else
            writer.writeAttribute(attribute.namespaceUri().toString(), attribute.name().toString(), value);
    }
}

// Atom text constructs: type "xhtml" holds markup as child elements, so it is
// copied out as XML; "html" is escaped markup; "text" (the default) is plain.
QString readInnerXml(QXmlStreamReader &xml) {
    QString out;
    QXmlStreamWriter writer(&out);
    int depth = 0;
    while (!xml.atEnd()) {
        xml.readNext();
        if (xml.isEndElement() && depth == 0)
            break;
        if (xml.isStartElement())
            ++depth;
        else if (xml.isEndElement())
            --depth;
        writeToken(writer, xml);
    }
    return KeywordFilter::wellFormed(out);
}

struct AtomText {
    QString html;
    QString plain;
};

AtomText readAtomText(QXmlStreamReader &xml) {
    const QString type = xml.attributes().value("type").toString().toLower();
    if (type == "xhtml" || type.endsWith("xhtml+xml")) {
        const QString html = readInnerXml(xml);
        return {html, FeedParser::plainText(html)};
    }
    const QString text = readText(xml);
    if (type == "html" || type == "text/html")
        return {text, FeedParser::plainText(text)};
    return {escapeHtml(text), cleanText(text)};
}

bool isRssElement(const QXmlStreamReader &xml, const char *name) {
    // RSS 0.9x and 2.0 have no namespace; RSS 1.0 uses its own.
    return xml.name() == QLatin1String(name)
           && (xml.namespaceUri().isEmpty() || xml.namespaceUri() == QLatin1String("http://purl.org/rss/1.0/")
               || xml.namespaceUri() == QLatin1String("http://my.netscape.com/rdf/simple/0.9/"));
}

bool isAtomNamespace(QStringView uri) { return uri == atomNamespace || uri == atom03Namespace; }

// Elements from other namespaces (media:title, a foreign id or link) share
// Atom's local names, so they must not be read as Atom's own.
bool isAtom(const QXmlStreamReader &xml, const char *name) {
    return xml.name() == QLatin1String(name) && isAtomNamespace(xml.namespaceUri());
}

ParsedItem readRssItem(QXmlStreamReader &xml, QUrl base) {
    base = baseOf(base, xml);
    ParsedItem item;
    QString description, encoded, atomLink;
    bool guidIsLink = true;
    QUrl guidBase = base;
    QString date;
    while (xml.readNextStartElement()) {
        const QUrl elementBase = baseOf(base, xml);
        if (isRssElement(xml, "title")) {
            item.title = FeedParser::plainText(readText(xml));
        } else if (isRssElement(xml, "link")) {
            item.url = webLink(elementBase, readText(xml));
        } else if (isRssElement(xml, "description")) {
            description = readText(xml);
        } else if (xml.name() == QLatin1String("encoded") && xml.namespaceUri() == contentNamespace) {
            encoded = readText(xml);
        } else if (isRssElement(xml, "author")
                   || (xml.name() == QLatin1String("creator") && xml.namespaceUri() == dublinCoreNamespace)) {
            const QString author = FeedParser::plainText(readText(xml));
            if (item.author.isEmpty())
                item.author = author;
        } else if (isRssElement(xml, "pubDate")
                   || (xml.name() == QLatin1String("date") && xml.namespaceUri() == dublinCoreNamespace)) {
            date = readText(xml);
        } else if (isRssElement(xml, "guid")) {
            guidIsLink = xml.attributes().value("isPermaLink").compare(QLatin1String("false"), Qt::CaseInsensitive);
            guidBase = elementBase;
            item.guid = readText(xml).trimmed();
        } else if (isAtom(xml, "link")) {
            const auto rel = xml.attributes().value("rel");
            if (rel.isEmpty() || rel == QLatin1String("alternate"))
                atomLink = webLink(elementBase, xml.attributes().value("href").toString());
            xml.skipCurrentElement();
        } else {
            xml.skipCurrentElement();
        }
    }
    if (item.url.isEmpty())
        item.url = atomLink;
    if (item.url.isEmpty() && guidIsLink)
        item.url = webLink(guidBase, item.guid);
    item.content = encoded.isEmpty() ? description : encoded;
    item.summary = summarize(FeedParser::plainText(description.isEmpty() ? encoded : description));
    item.published = FeedParser::parseDate(date);
    finishItem(item);
    return item;
}

void readRssChannel(QXmlStreamReader &xml, QUrl base, ParsedFeed &feed) {
    base = baseOf(base, xml);
    while (xml.readNextStartElement()) {
        if (isRssElement(xml, "title")) {
            feed.title = FeedParser::plainText(readText(xml));
        } else if (isRssElement(xml, "link")) {
            feed.siteUrl = webLink(baseOf(base, xml), readText(xml));
        } else if (isRssElement(xml, "description")) {
            feed.description = summarize(FeedParser::plainText(readText(xml)));
        } else if (isRssElement(xml, "item")) {
            if (feed.items.size() < FeedParser::maxItems)
                feed.items << readRssItem(xml, base);
            else
                xml.skipCurrentElement();
        } else {
            xml.skipCurrentElement();
        }
    }
}

// RSS 2.0 nests items in the channel; RSS 1.0 puts them beside it. Returns
// whether there was a channel.
bool readRss(QXmlStreamReader &xml, const QUrl &base, ParsedFeed &feed) {
    const QUrl rootBase = baseOf(base, xml);
    bool sawChannel = false;
    while (xml.readNextStartElement()) {
        if (isRssElement(xml, "channel")) {
            sawChannel = true;
            readRssChannel(xml, rootBase, feed);
        } else if (isRssElement(xml, "item") && feed.items.size() < FeedParser::maxItems) {
            feed.items << readRssItem(xml, rootBase);
        } else {
            xml.skipCurrentElement();
        }
    }
    return sawChannel;
}

QString readAtomLink(QXmlStreamReader &xml, const QUrl &base) {
    const auto attributes = xml.attributes();
    const auto rel = attributes.value("rel");
    QString href;
    if (rel.isEmpty() || rel == QLatin1String("alternate"))
        href = webLink(baseOf(base, xml), attributes.value("href").toString());
    xml.skipCurrentElement();
    return href;
}

QString readAtomAuthor(QXmlStreamReader &xml) {
    QString name;
    while (xml.readNextStartElement()) {
        if (isAtom(xml, "name"))
            name = cleanText(readText(xml));
        else
            xml.skipCurrentElement();
    }
    return name;
}

ParsedItem readAtomEntry(QXmlStreamReader &xml, QUrl base) {
    base = baseOf(base, xml);
    ParsedItem item;
    AtomText content, summary;
    QString published, updated;
    while (xml.readNextStartElement()) {
        if (!isAtomNamespace(xml.namespaceUri())) {
            xml.skipCurrentElement();
            continue;
        }
        const auto name = xml.name();
        if (name == QLatin1String("title")) {
            item.title = readAtomText(xml).plain;
        } else if (name == QLatin1String("link")) {
            const QString href = readAtomLink(xml, base);
            if (item.url.isEmpty())
                item.url = href;
        } else if (name == QLatin1String("id")) {
            item.guid = readText(xml).trimmed();
        } else if (name == QLatin1String("content")) {
            // Out-of-line content (src=) is not fetched.
            if (xml.attributes().hasAttribute("src"))
                xml.skipCurrentElement();
            else
                content = readAtomText(xml);
        } else if (name == QLatin1String("summary")) {
            summary = readAtomText(xml);
        } else if (name == QLatin1String("author")) {
            const QString author = readAtomAuthor(xml);
            if (item.author.isEmpty())
                item.author = author;
        } else if (name == QLatin1String("published") || name == QLatin1String("issued")) {
            published = readText(xml);
        } else if (name == QLatin1String("updated") || name == QLatin1String("modified")) {
            updated = readText(xml);
        } else {
            xml.skipCurrentElement();
        }
    }
    item.content = content.html.isEmpty() ? summary.html : content.html;
    item.summary = summarize(summary.plain.isEmpty() ? content.plain : summary.plain);
    item.published = FeedParser::parseDate(published.isEmpty() ? updated : published);
    finishItem(item);
    return item;
}

void readAtom(QXmlStreamReader &xml, const QUrl &base, ParsedFeed &feed) {
    const QUrl feedBase = baseOf(base, xml);
    while (xml.readNextStartElement()) {
        if (!isAtomNamespace(xml.namespaceUri())) {
            xml.skipCurrentElement();
            continue;
        }
        const auto name = xml.name();
        if (name == QLatin1String("title")) {
            feed.title = readAtomText(xml).plain;
        } else if (name == QLatin1String("subtitle") || name == QLatin1String("tagline")) {
            feed.description = summarize(readAtomText(xml).plain);
        } else if (name == QLatin1String("link")) {
            const QString href = readAtomLink(xml, feedBase);
            if (feed.siteUrl.isEmpty())
                feed.siteUrl = href;
        } else if (name == QLatin1String("entry")) {
            if (feed.items.size() < FeedParser::maxItems)
                feed.items << readAtomEntry(xml, feedBase);
            else
                xml.skipCurrentElement();
        } else {
            xml.skipCurrentElement();
        }
    }
}

std::optional<ParsedFeed> parseXml(const QByteArray &data, const QUrl &base, QString *error) {
    QXmlStreamReader xml(data);
    while (!xml.atEnd() && !xml.isStartElement()) {
        xml.readNext();
        if (FeedParser::declaresEntities(xml)) {
            fail(error, QStringLiteral("feed declares XML entities, which are not allowed"));
            return std::nullopt;
        }
    }
    if (xml.hasError() || !xml.isStartElement()) {
        fail(error, QStringLiteral("not a feed: %1").arg(xml.hasError() ? xml.errorString() : "empty document"));
        return std::nullopt;
    }

    ParsedFeed feed;
    const QString root = xml.qualifiedName().toString();
    const auto name = xml.name();
    const auto uri = xml.namespaceUri();
    // An RDF document is only RSS 1.0 when it holds a channel, and <feed> is
    // only Atom in Atom's namespace.
    if (name == QLatin1String("rss")) {
        readRss(xml, base, feed);
    } else if (name == QLatin1String("RDF") && uri == rdfNamespace) {
        if (!readRss(xml, base, feed) && !xml.hasError()) {
            fail(error, QStringLiteral("not a feed: RDF without an RSS channel"));
            return std::nullopt;
        }
    } else if (name == QLatin1String("feed") && isAtomNamespace(uri)) {
        readAtom(xml, base, feed);
    } else {
        fail(error, QStringLiteral("not a feed: unexpected <%1> element").arg(root));
        return std::nullopt;
    }
    // Reads to the end, so a second root element is refused while trailing
    // comments and whitespace are not.
    while (!xml.atEnd() && !xml.hasError())
        xml.readNext();
    if (xml.hasError()) {
        fail(error, QStringLiteral("malformed feed: %1 (line %2)").arg(xml.errorString()).arg(xml.lineNumber()));
        return std::nullopt;
    }
    return feed;
}

// A JSON string as text: a "\ud800" escape gives a lone surrogate, which is
// made U+FFFD here, as the library would store it, so the summary made from
// the item's HTML, and every pass over its text, reads what the reader shows.
QString jsonText(const QJsonValue &value) { return KeywordFilter::wellFormed(value.toString()); }

QString jsonString(const QJsonValue &value) {
    if (value.isString())
        return jsonText(value);
    if (value.isDouble())
        return QString::number(value.toDouble(), 'g', 17);
    return {};
}

QString jsonAuthor(const QJsonObject &object) {
    const QJsonArray authors = object.value("authors").toArray();
    const QJsonObject author = authors.isEmpty() ? object.value("author").toObject() : authors.first().toObject();
    return cleanText(jsonText(author.value("name")));
}

std::optional<ParsedFeed> parseJson(const QByteArray &data, const QUrl &base, QString *error) {
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(data, &parseError);
    const QJsonObject object = document.object();
    if (parseError.error != QJsonParseError::NoError || !document.isObject()
        || !object.value("version").toString().startsWith(QLatin1String("https://jsonfeed.org/version/"))) {
        fail(error, QStringLiteral("not a feed: JSON without a JSON Feed version"));
        return std::nullopt;
    }

    ParsedFeed feed;
    // JSON Feed keeps markup to content_html; titles, summaries, and
    // content_text are plain text.
    feed.title = cleanText(jsonText(object.value("title")));
    feed.siteUrl = webLink(base, jsonText(object.value("home_page_url")));
    feed.description = summarize(cleanText(jsonText(object.value("description"))));
    for (const QJsonValue &value : object.value("items").toArray()) {
        if (feed.items.size() >= FeedParser::maxItems)
            break;
        // Anything but an object is no item, not an untitled one.
        if (!value.isObject())
            continue;
        const QJsonObject entry = value.toObject();
        ParsedItem item;
        item.guid = jsonString(entry.value("id")).trimmed();
        item.title = cleanText(jsonText(entry.value("title")));
        item.url = webLink(base, jsonText(entry.value("url")));
        if (item.url.isEmpty())
            item.url = webLink(base, jsonText(entry.value("external_url")));
        item.author = jsonAuthor(entry);
        if (item.author.isEmpty())
            item.author = jsonAuthor(object);
        const QString html = jsonText(entry.value("content_html"));
        const QString text = jsonText(entry.value("content_text"));
        item.content = html.isEmpty() ? escapeHtml(text) : html;
        const QString summary = jsonText(entry.value("summary"));
        QString plainSummary;
        if (!summary.isEmpty())
            plainSummary = cleanText(summary);
        else if (!html.isEmpty())
            plainSummary = FeedParser::plainText(html);
        else
            plainSummary = cleanText(text);
        item.summary = summarize(plainSummary);
        const QString published = jsonText(entry.value("date_published"));
        item.published =
            FeedParser::parseDate(published.isEmpty() ? jsonText(entry.value("date_modified")) : published);
        finishItem(item);
        feed.items << item;
    }
    return feed;
}

int monthNumber(const QString &name) {
    static const QStringList months{"jan", "feb", "mar", "apr", "may", "jun",
                                    "jul", "aug", "sep", "oct", "nov", "dec"};
    return months.indexOf(name.left(3).toLower()) + 1;
}

// RFC 822 zone names as offsets in hours. Unknown names read as UTC, which is
// what RFC 2822 says to do with them.
int zoneOffsetSeconds(const QString &zone, bool *ok) {
    *ok = true;
    static const QRegularExpression numeric(QStringLiteral("^([+-])(\\d{2}):?(\\d{2})$"));
    const auto match = numeric.match(zone);
    if (match.hasMatch()) {
        // QTimeZone holds offsets up to 16 hours; past that it would quietly
        // read as UTC.
        const int seconds = match.captured(2).toInt() * 3600 + match.captured(3).toInt() * 60;
        if (seconds > 16 * 3600)
            *ok = false;
        return match.captured(1) == "-" ? -seconds : seconds;
    }
    static const QHash<QString, int> names{{"EST", -5}, {"EDT", -4}, {"CST", -6}, {"CDT", -5},
                                           {"MST", -7}, {"MDT", -6}, {"PST", -8}, {"PDT", -7}};
    return names.value(zone.toUpper(), 0) * 3600;
}

QDateTime parseRfc822(const QString &text) {
    static const QRegularExpression pattern(QStringLiteral(
        "^(?:[A-Za-z]+,?\\s*)?(\\d{1,2})[\\s-]+([A-Za-z]{3,})[\\s-]+(\\d{2,4})\\s+(\\d{1,2}):(\\d{2})(?::(\\d{2}))?"
        "(?:\\.\\d+)?\\s*([A-Za-z]+|[+-]\\d{2}:?\\d{2})?\\b"));
    const auto match = pattern.match(text);
    if (!match.hasMatch())
        return {};
    int year = match.captured(3).toInt();
    if (match.captured(3).size() == 2)
        year += year < 50 ? 2000 : 1900;
    const QDate date(year, monthNumber(match.captured(2)), match.captured(1).toInt());
    const QTime time(match.captured(4).toInt(), match.captured(5).toInt(), match.captured(6).toInt());
    bool ok = false;
    const int offset = zoneOffsetSeconds(match.captured(7), &ok);
    if (!date.isValid() || !time.isValid() || !ok)
        return {};
    return QDateTime(date, time, QTimeZone::fromSecondsAheadOfUtc(offset)).toUTC();
}

QDateTime parseIso(QString text) {
    static const QRegularExpression isoStart(QStringLiteral("^\\d{4}-\\d{2}-\\d{2}"));
    if (!isoStart.match(text).hasMatch())
        return {};
    if (text.size() > 10 && text.at(10) == ' ')
        text[10] = 'T';
    // Qt reads at most milliseconds, so finer fractions are cut to three digits.
    static const QRegularExpression fraction(QStringLiteral("(\\.\\d{3})\\d+"));
    text.replace(fraction, QStringLiteral("\\1"));
    QDateTime parsed = QDateTime::fromString(text, Qt::ISODateWithMs);
    if (!parsed.isValid())
        return {};
    // A date without an offset is taken as UTC rather than this machine's zone,
    // so the same feed sorts the same everywhere.
    if (parsed.timeSpec() == Qt::LocalTime)
        parsed = QDateTime(parsed.date(), parsed.time(), QTimeZone::UTC);
    return parsed.toUTC();
}

bool isAsciiLetter(QChar character) {
    return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z');
}

// Whether a tag's text, what is between its '<' and '>', opens or closes an
// element that flows inside a line. Anything else, including a tag this does
// not know, parts the words around it, which at worst splits a word rather
// than gluing two together.
bool isInlineTag(QStringView tag) {
    static const QSet<QString> inlines{"a",    "abbr", "b",    "bdi",  "bdo",   "big",  "cite",   "code",
                                       "data", "del",  "dfn",  "em",   "font",  "i",    "ins",    "kbd",
                                       "mark", "q",    "s",    "samp", "small", "span", "strike", "strong",
                                       "sub",  "sup",  "time", "tt",   "u",     "var",  "wbr"};
    if (tag.startsWith('/'))
        tag = tag.mid(1);
    qsizetype length = 0;
    while (length < tag.size() && isAsciiLetter(tag.at(length)))
        ++length;
    // The name ends at whitespace, a '/', or the '>'; "b1" is not "b". No
    // inline name is longer than six letters, so a long one is not looked up.
    if (length == 0 || length > 6
        || (length < tag.size() && !tag.at(length).isSpace() && tag.at(length) != '/'))
        return false;
    return inlines.contains(tag.left(length).toString().toLower());
}

QString decodeEntity(const QString &name) {
    if (name.startsWith('#')) {
        bool ok = false;
        const uint code = name.at(1).toLower() == 'x' ? name.mid(2).toUInt(&ok, 16) : name.mid(1).toUInt(&ok, 10);
        if (!ok || code == 0 || code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF))
            return {};
        const char32_t character = code;
        return QString::fromUcs4(&character, 1);
    }
    // HTML 4's Latin-1 names, one for each character from U+00A0 to U+00FF
    // in order, so an article written with &eacute; or &Uuml; reads as the
    // accented word in the reader, the list, and the search index. Names are
    // case-sensitive, as in HTML: &Eacute; is É and &eacute; is é.
    static constexpr const char *latin1[] = {
        "nbsp",   "iexcl",  "cent",   "pound",  "curren", "yen",    "brvbar", "sect",   "uml",    "copy",
        "ordf",   "laquo",  "not",    "shy",    "reg",    "macr",   "deg",    "plusmn", "sup2",   "sup3",
        "acute",  "micro",  "para",   "middot", "cedil",  "sup1",   "ordm",   "raquo",  "frac14", "frac12",
        "frac34", "iquest", "Agrave", "Aacute", "Acirc",  "Atilde", "Auml",   "Aring",  "AElig",  "Ccedil",
        "Egrave", "Eacute", "Ecirc",  "Euml",   "Igrave", "Iacute", "Icirc",  "Iuml",   "ETH",    "Ntilde",
        "Ograve", "Oacute", "Ocirc",  "Otilde", "Ouml",   "times",  "Oslash", "Ugrave", "Uacute", "Ucirc",
        "Uuml",   "Yacute", "THORN",  "szlig",  "agrave", "aacute", "acirc",  "atilde", "auml",   "aring",
        "aelig",  "ccedil", "egrave", "eacute", "ecirc",  "euml",   "igrave", "iacute", "icirc",  "iuml",
        "eth",    "ntilde", "ograve", "oacute", "ocirc",  "otilde", "ouml",   "divide", "oslash", "ugrave",
        "uacute", "ucirc",  "uuml",   "yacute", "thorn",  "yuml"};
    static_assert(std::size(latin1) == 0x100 - 0xA0);
    static const QHash<QString, QString> named = [] {
        QHash<QString, QString> table{
            {"amp", "&"},         {"lt", "<"},          {"gt", ">"},          {"quot", "\""},
            {"apos", "'"},        {"ndash", "–"},  {"mdash", "—"},  {"hellip", "…"},
            {"lsquo", "‘"},  {"rsquo", "’"},  {"ldquo", "“"},  {"rdquo", "”"},
            {"bull", "•"},   {"trade", "™"},  {"euro", "€"}};
        for (int i = 0; i < int(std::size(latin1)); ++i)
            table.insert(QString::fromLatin1(latin1[i]), QString(QChar(0xA0 + i)));
        // A no-break space reads as an ordinary one, as it always has here, so
        // it collapses with the blanks around it and parts words for the
        // search like any other space.
        table.insert(QStringLiteral("nbsp"), QStringLiteral(" "));
        return table;
    }();
    return named.value(name, QString());
}

// Decodes each character reference whose name (or "#" and number) `decodes`
// accepts, leaving the others as written.
template <typename Predicate>
QString decodeEntitiesWhere(const QString &text, Predicate decodes) {
    // A name may hold digits after its first letter, as &sup2; and &frac14; do.
    static const QRegularExpression entity(QStringLiteral("&(#[0-9]{1,7}|#[xX][0-9A-Fa-f]{1,6}|[A-Za-z][A-Za-z0-9]{1,7});"));
    if (!text.contains('&'))
        return text;
    QString decoded;
    decoded.reserve(text.size());
    qsizetype last = 0;
    // QRegularExpression matches nothing in text holding a lone surrogate,
    // so it reads a well-formed copy, the same length with each reference
    // where the text has it; what lies between them is copied as written.
    auto matches = entity.globalMatch(KeywordFilter::wellFormed(text));
    while (matches.hasNext()) {
        const auto match = matches.next();
        const QString name = match.captured(1);
        const QString replacement = decodes(name) ? decodeEntity(name) : QString();
        decoded += QStringView(text).mid(last, match.capturedStart() - last);
        decoded += replacement.isNull() ? match.captured() : replacement;
        last = match.capturedEnd();
    }
    decoded += QStringView(text).mid(last);
    return decoded;
}
}

namespace FeedParser {
std::optional<ParsedFeed> parse(const QByteArray &data, const QUrl &base, QString *error) {
    if (data.size() > maxBytes) {
        fail(error, QStringLiteral("feed is larger than %1 MiB").arg(maxBytes / (1024 * 1024)));
        return std::nullopt;
    }
    qsizetype start = data.startsWith("\xEF\xBB\xBF") ? 3 : 0;
    while (start < data.size() && QChar::isSpace(uchar(data.at(start))))
        ++start;
    if (start == data.size()) {
        fail(error, QStringLiteral("empty feed"));
        return std::nullopt;
    }
    return data.at(start) == '{' ? parseJson(data, base, error) : parseXml(data, base, error);
}

QDateTime parseDate(const QString &text) {
    const QString trimmed = text.simplified();
    if (trimmed.isEmpty())
        return {};
    const QDateTime iso = parseIso(trimmed);
    return iso.isValid() ? iso : parseRfc822(trimmed);
}

QString plainText(const QString &html, InlineTags inlineTags) {
    // One pass, each closer searched for once, so hostile markup (thousands
    // of unclosed <script or <!-- openers) stays linear in the input.
    QString text;
    text.reserve(html.size());
    const qsizetype size = html.size();
    bool noMoreTagEnds = false;
    for (qsizetype i = 0; i < size;) {
        const QChar character = html.at(i);
        const QChar next = i + 1 < size ? html.at(i + 1) : QChar();
        if (character != '<' || noMoreTagEnds || !(isAsciiLetter(next) || next == '/' || next == '!' || next == '?')) {
            text += character;
            ++i;
            continue;
        }
        if (QStringView(html).mid(i, 4) == QLatin1String("<!--")) {
            const qsizetype end = html.indexOf(QLatin1String("-->"), i + 4);
            text += ' ';
            i = end < 0 ? size : end + 3;
            continue;
        }
        const qsizetype end = html.indexOf('>', i);
        if (end < 0) {
            // No '>' anywhere further on, so no later '<' starts a tag either.
            noMoreTagEnds = true;
            continue;
        }
        if (inlineTags == InlineTags::Separate || !isInlineTag(QStringView(html).mid(i + 1, end - i - 1)))
            text += ' ';
        const qsizetype tagStart = i;
        i = end + 1;
        // A script or style runs to its closing tag, or to the end when it
        // has none, and none of it is text.
        for (const QLatin1String name : {QLatin1String("script"), QLatin1String("style")}) {
            const qsizetype after = tagStart + 1 + name.size();
            if (QStringView(html).mid(tagStart + 1, name.size()).compare(name, Qt::CaseInsensitive) == 0
                && after < size && !html.at(after).isLetterOrNumber()) {
                const qsizetype closer = html.indexOf(QLatin1String("</") + name, i, Qt::CaseInsensitive);
                const qsizetype closerEnd = closer < 0 ? -1 : html.indexOf('>', closer);
                i = closerEnd < 0 ? size : closerEnd + 1;
            }
        }
    }

    return cleanText(decodeEntities(text));
}

QString decodeEntities(const QString &text) { return decodeEntitiesWhere(text, [](const QString &) { return true; }); }

QString decodeAddedLatin1Entities(const QString &text) {
    // The names decodeEntity() knew before it learned all of HTML 4's
    // Latin-1 ones. Every name it knows besides these is one of those it
    // learned then, so the table itself stays in one place.
    static const QSet<QString> earlier{"amp",   "lt",    "gt",    "quot",   "apos", "nbsp", "ndash", "mdash",
                                       "hellip", "lsquo", "rsquo", "ldquo", "rdquo", "copy", "reg",  "trade",
                                       "laquo", "raquo", "middot", "bull",   "euro", "pound", "deg",  "times"};
    return decodeEntitiesWhere(text,
                               [](const QString &name) { return !name.startsWith('#') && !earlier.contains(name); });
}

QString fallbackGuid(const QString &title, const QString &content) {
    return QString::fromLatin1(
        QCryptographicHash::hash((title + '\n' + content).toUtf8(), QCryptographicHash::Sha256).toHex());
}

bool declaresEntities(const QXmlStreamReader &xml) {
    // QXmlStreamReader expands entities declared in an internal DTD (billion
    // laughs), so a document declaring any is refused before they are used.
    return xml.isDTD()
           && (!xml.entityDeclarations().isEmpty()
               || xml.text().contains(QLatin1String("<!ENTITY"), Qt::CaseInsensitive));
}
}

namespace FeedParser {
bool isBidiFormat(QChar character) {
    const char16_t code = character.unicode();
    return code == 0x061C || code == 0x200E || code == 0x200F || (code >= 0x202A && code <= 0x202E)
           || (code >= 0x2066 && code <= 0x2069);
}

// U+FFFE is no character but a byte-order mark read in the wrong byte order,
// so it carries no text.
bool readsAsSpace(QChar character) {
    return character.category() == QChar::Other_Control || character == QChar::ByteOrderSwapped;
}

QString summarize(QString text) {
    if (text.size() <= maxSummaryLength)
        return text;
    text.truncate(maxSummaryLength);
    const qsizetype space = text.lastIndexOf(' ');
    if (space > maxSummaryLength / 2)
        text.truncate(space);
    return text + QChar(0x2026);
}

// Control characters would make exported OPML invalid XML and garble the
// terminal, and bidirectional formatting characters can make a title read
// reversed, so text fields lose them along with runs of whitespace.
QString cleanText(const QString &input) {
    QString text;
    text.reserve(input.size());
    for (const QChar character : input) {
        // As a space U+FFFE parts words, as it does for the search, rather
        // than joining them.
        if (readsAsSpace(character))
            text += ' ';
        else if (!isBidiFormat(character))
            text += character;
    }
    return text.simplified();
}
}

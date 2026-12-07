#include "sanitizer.h"

#include <QCoreApplication>
#include <QHash>
#include <QRegularExpression>
#include <QSet>
#include <algorithm>
#include <cmath>
#include <functional>
#include <utility>

#include "feedparser.h"
#include "keywordfilter.h"

namespace {
// The bidirectional formatting characters that act on a span of text, not the
// single-position marks (ALM, LRM, RLM).
bool isDirectionOverride(QChar character) {
    const char16_t code = character.unicode();
    return FeedParser::isBidiFormat(character) && code != 0x061C && code != 0x200E && code != 0x200F;
}

// Each of these is emitted as a bare tag (a keeps its checked href).
const QSet<QString> kept{"p", "h1", "h2", "h3", "h4", "h5", "h6", "ul", "ol", "li", "blockquote", "pre",
                         "code", "em", "i", "strong", "b", "s", "sup", "sub", "a", "table", "tr", "td", "th",
                         "dl", "dt", "dd"};
// Tags Qt does not know, spelled as the kept tag that shows them the way a
// browser does: struck through, or in the code font.
const QHash<QString, QString> aliases{
    {"del", "s"}, {"strike", "s"}, {"tt", "code"}, {"kbd", "code"}, {"samp", "code"}};
// HTML's void elements: they never have content or an end tag.
const QSet<QString> voids{"area", "base", "br",   "col",   "embed", "hr",     "img", "input",
                          "link", "meta", "param", "source", "track", "wbr", "keygen"};
// Raw text: nothing inside is markup, up to the matching end tag, and all of
// it goes. An iframe leaves a link to what it embeds.
const QSet<QString> rawDropped{"script", "style", "iframe", "noscript", "noembed", "noframes", "textarea", "title",
                               "xmp"};
// Ordinary markup whose content goes with it. A video's or audio's content
// is what a browser shows when it cannot play it, as the window cannot, so
// it stays. (A ruby's fallback parentheses, rp, go too, but the Writer drops
// them, as their end tag may be left out.)
const QSet<QString> droppedWithContent{"object", "form", "svg", "math", "template", "select", "button",
                                       "canvas", "map", "head", "applet", "frameset", "dialog"};
// Blocks Qt does not get: their text stays, on a line of its own.
const QSet<QString> separating{"div", "section", "article", "header", "footer", "figure", "main", "aside",
                               "nav", "address", "details", "center", "caption", "hgroup", "body", "html"};

// Kept, but only one level deep and within the caps below.
const QSet<QString> tableParts{"table", "tr", "td", "th"};
// Kept tags that do not start a block of their own.
const QSet<QString> inlines{"a", "code", "em", "i", "strong", "b", "s", "sup", "sub"};
// Kept tags Qt indents, at most Sanitizer::maxIndentDepth of them at once.
const QSet<QString> indenting{"blockquote", "ul", "ol", "dd"};

constexpr qsizetype maxAltLength = 200;
// Qt lays out a table inside a table in time exponential in the depth (21
// levels took minutes), and every cell and row costs layout time, so tables
// do not nest and stay this big; what does not fit becomes block text.
constexpr int maxTableRows = 1000;
constexpr int maxTableCells = 32;
// A link's address is not text, so the output cap only notices it after the
// fact; one this long is no link anyone follows.
constexpr qsizetype maxUrlLength = 8 * 1024;
// Qt's line layout slows down badly on long runs without a break opportunity
// (a 512K-character word took seconds), so text gets a zero-width space after
// this many characters without one. It shows as nothing.
constexpr int maxRunLength = 80;
// A run that long is one endless cluster (a letter under thousands of
// combining marks): it breaks anyway, inside the cluster.
constexpr int maxClusterRunLength = 2 * maxRunLength;

bool isSpace(QChar character) {
    return character == ' ' || character == '\t' || character == '\n' || character == '\r' || character == '\f';
}

// Spaces, and format characters the filter rules ignore as invisible, are no
// part of a word they read.
bool isWordless(uint point) {
    return QChar::isSpace(point) || (KeywordFilter::isInvisible(point) && QChar::category(point) == QChar::Other_Format);
}

// A break opportunity for Qt's line layout; a no-break space is none.
bool breaksLines(QChar character) {
    return isSpace(character) || (character.isSpace() && character != QChar::Nbsp);
}

// Qt draws a control character that it does not take for a space, and a
// byte-order mark read in the wrong byte order, as a box with its code in
// it, or as whatever glyph a font gives it, which can be nothing at all; so
// a feed could write "cry&#1;pto" for the reader to show "crypto" where the
// filter rules, the search, and saved views read "cry pto". Each is a space
// here, as FeedParser::cleanText() makes it there, so the reader shows the
// gap the rules read whatever the fonts. The sanitizer's text is also what
// the search index and the filter rules read, but their words stay as they
// were: cleanText() read these as spaces already. The tab, line breaks, and
// the others Qt takes for spaces it collapses into one outside a pre, so
// they are left to it here; inside one withPreformattedBreaks() sees to
// them. The interlinear annotation characters (U+FFF9 to U+FFFB) are no
// controls and stay too: with the fonts tried Qt drew a box or a glyph for
// each, though that is up to the font, and the rules read them as
// characters that are no letter, so neither shows a word the other misses.
QString withControlsAsSpaces(QString text) {
    for (QChar &character : text)
        if (FeedParser::readsAsSpace(character) && !character.isSpace())
            character = ' ';
    return text;
}

// Qt lays out U+FFFC, the object replacement character, as an inline object,
// and with no object behind it as nothing at all, so a feed could write
// "cry&#xFFFC;pto" for the reader to show "crypto" where the filter rules,
// the search, and saved views read two words, it being no letter. Each is
// U+FFFD here, as a NUL is, which Qt draws as a glyph, or as a box with no
// font to give one, so the reader shows a mark between the words the rules
// read apart. Both are symbols to the rules and separators to the search's
// tokenizer, so they read the same words as before. A title, and a summary
// in the list, are plain text, where Qt draws U+FFFC as a box already.
QString withObjectsReplaced(QString text) {
    return text.replace(QChar::ObjectReplacementCharacter, QChar::ReplacementCharacter);
}

// Inside a pre Qt drops a carriage return and draws a form feed with no
// width at all, so "cry&#13;pto" would show as "crypto" where the rules read
// two words; and how wide it draws a vertical tab or NEL is up to the font.
// A carriage return, alone or before a line feed, is a line feed, as HTML
// makes the line breaks it reads, and the others are spaces. The tab and
// the line feed Qt shows as they are.
QString withPreformattedBreaks(QString text) {
    text.replace(QLatin1String("\r\n"), QLatin1String("\n"));
    for (QChar &character : text)
        if (character == '\r')
            character = '\n';
        else if (character == '\f' || character == '\v' || character == QChar(0x85))
            character = ' ';
    return text;
}

// Whether text[at] belongs to the character before it: a combining mark
// (Thai, Lao, Khmer, and Burmese vowels and tones among them), a zero-width
// joiner, a variation selector, or the second half of a surrogate pair.
bool joinsPrevious(const QString &text, qsizetype at) {
    const QChar character = text.at(at);
    const char16_t code = character.unicode();
    if (character.isLowSurrogate() || code == 0x200D || (code >= 0xFE00 && code <= 0xFE0F))
        return true;
    if (character.isHighSurrogate() && at + 1 < text.size() && text.at(at + 1).isLowSurrogate()) {
        const char32_t point = QChar::surrogateToUcs4(character, text.at(at + 1));
        // Supplementary variation selectors, and the emoji skin tone
        // modifiers, which also join the emoji before them.
        return (point >= 0xE0100 && point <= 0xE01EF) || (point >= 0x1F3FB && point <= 0x1F3FF)
               || QChar::isMark(point);
    }
    return character.isMark();
}

bool isAsciiLetter(QChar character) {
    return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z');
}

struct Tag {
    QString name;
    bool end = false;
    bool selfClosing = false;
    QString href, src, dataSrc, srcset, dataSrcset, alt, style, title;
};

Tag named(const QString &name) {
    Tag tag;
    tag.name = name;
    return tag;
}

// What a style attribute from QTextDocument::toHtml() says that the window
// shows as a tag. Qt writes the whole style itself, so a plain split reads it.
struct QtStyle {
    bool italic = false, bold = false, monospace = false, struck = false;
    // A paragraph indented on both sides, as Qt lays out a Markdown quote.
    bool quote = false;
};

QtStyle readQtStyle(const QString &style) {
    QtStyle read;
    int left = 0, right = 0;
    for (const QStringView declaration : QStringView(style).split(';')) {
        const qsizetype colon = declaration.indexOf(':');
        if (colon < 0)
            continue;
        const QString name = declaration.left(colon).trimmed().toString().toLower();
        const QString value = declaration.mid(colon + 1).trimmed().toString().toLower();
        if (name == QLatin1String("font-style")) {
            read.italic = value == QLatin1String("italic");
        } else if (name == QLatin1String("font-weight")) {
            bool numeric = false;
            const int weight = value.toInt(&numeric);
            read.bold = numeric ? weight >= 600 : value == QLatin1String("bold");
        } else if (name == QLatin1String("font-family")) {
            read.monospace = value.contains(QLatin1String("monospace"));
        } else if (name == QLatin1String("text-decoration")) {
            read.struck = value.contains(QLatin1String("line-through"));
        } else if (name == QLatin1String("margin-left") || name == QLatin1String("margin-right")) {
            QString number = value;
            number.remove(QLatin1String("px"));
            (name == QLatin1String("margin-left") ? left : right) = number.toInt();
        }
    }
    // Qt indents a quote by 40 pixels a level on the left and 40 on the right.
    read.quote = left >= 40 && right >= 40;
    return read;
}

// An image's or embed's description as its label shows it: on one line,
// without direction overrides, and cut short past maxAltLength.
QString shortDescription(QString text) {
    text.replace(QChar(0), QChar(0xFFFD));
    text.removeIf(isDirectionOverride);
    text = withControlsAsSpaces(withObjectsReplaced(std::move(text))).simplified();
    if (text.size() > maxAltLength) {
        text.truncate(maxAltLength);
        // Never half of a surrogate pair.
        if (text.back().isHighSurrogate())
            text.chop(1);
        text += QChar(0x2026);
    }
    return text;
}

// The candidate of a srcset nearest Sanitizer::imageWidth: by width
// descriptors, the widest at most that wide, else the narrowest; by pixel
// densities (a bare URL is 1x), the densest at most 2x, else the least
// dense. Each candidate is first put through `check`, which gives the
// address to use or empty for one that cannot be used, so an unusable one
// never wins over a usable one. Empty when it names none that can be used.
// Only the first few candidates count.
QString pickCandidate(const QString &srcset, const std::function<QString(const QString &)> &check) {
    constexpr int maxCandidates = 32;
    struct Candidate {
        QString url;
        double width = 0;
        double density = 1;
    };
    QList<Candidate> candidates;
    const qsizetype size = srcset.size();
    qsizetype i = 0;
    while (i < size && candidates.size() < maxCandidates) {
        while (i < size && (isSpace(srcset.at(i)) || srcset.at(i) == ','))
            ++i;
        const qsizetype start = i;
        while (i < size && !isSpace(srcset.at(i)))
            ++i;
        QString url = srcset.mid(start, i - start);
        // A comma ending the URL ends the candidate too.
        bool ended = false;
        while (url.endsWith(',')) {
            url.chop(1);
            ended = true;
        }
        Candidate candidate{url, 0, 1};
        if (!ended) {
            const qsizetype comma = srcset.indexOf(',', i);
            const qsizetype end = comma < 0 ? size : comma;
            // Descriptors are split on any ASCII whitespace, as the URL was.
            const QStringView descriptors = QStringView(srcset).mid(i, end - i);
            bool dropped = false;
            for (qsizetype at = 0; at < descriptors.size() && !dropped;) {
                while (at < descriptors.size() && isSpace(descriptors.at(at)))
                    ++at;
                const qsizetype from = at;
                while (at < descriptors.size() && !isSpace(descriptors.at(at)))
                    ++at;
                const QStringView descriptor = descriptors.mid(from, at - from);
                if (descriptor.isEmpty())
                    continue;
                bool number = false;
                const double value = descriptor.chopped(1).toDouble(&number);
                // A browser drops a candidate whose descriptor is no finite
                // number (a NaN, an infinity, or one too large for a double),
                // and an infinite width would beat every real one.
                if (!number || !std::isfinite(value)) {
                    dropped = true;
                    continue;
                }
                if (value <= 0)
                    continue;
                if (descriptor.endsWith('w'))
                    candidate.width = value;
                else if (descriptor.endsWith('x'))
                    candidate.density = value;
            }
            if (dropped)
                candidate.url.clear();
            i = end;
        }
        if (!candidate.url.isEmpty())
            candidates << candidate;
    }
    for (Candidate &candidate : candidates)
        candidate.url = check(candidate.url);
    candidates.removeIf([](const Candidate &candidate) { return candidate.url.isEmpty(); });
    const bool byWidth = std::any_of(candidates.cbegin(), candidates.cend(),
                                     [](const Candidate &candidate) { return candidate.width > 0; });
    const double target = byWidth ? Sanitizer::imageWidth : 2;
    const Candidate *best = nullptr;
    for (const Candidate &candidate : std::as_const(candidates)) {
        const double measure = byWidth ? candidate.width : candidate.density;
        if (byWidth && measure <= 0)
            continue;
        if (!best) {
            best = &candidate;
            continue;
        }
        const double current = byWidth ? best->width : best->density;
        const bool fits = measure <= target, bestFits = current <= target;
        if ((fits && (!bestFits || measure > current)) || (!fits && !bestFits && measure < current))
            best = &candidate;
    }
    return best ? best->url : QString();
}

class Writer {
public:
    Writer(const QUrl &base, bool qtStyles, bool imageLabels, const Sanitizer::Images &images)
        : m_base(base), m_qtStyles(qtStyles), m_imageLabels(imageLabels), m_images(images) {}

    void text(QStringView raw) {
        if (raw.isEmpty() || m_inRp)
            return;
        QString decoded = FeedParser::decodeEntities(raw.toString());
        decoded.replace(QChar(0), QChar(0xFFFD));
        decoded = withControlsAsSpaces(withObjectsReplaced(std::move(decoded)));
        const bool code = shownOpen(QStringLiteral("pre"));
        if (code)
            decoded = withPreformattedBreaks(std::move(decoded));
        // Embeddings, overrides and isolates can make the article read
        // differently than it is. The direction marks stay: right-to-left
        // articles need them to place punctuation and numbers.
        decoded.removeIf(isDirectionOverride);
        const QList<uint> points = QStringView(decoded).toUcs4();
        const auto word = std::find_if_not(points.cbegin(), points.cend(), isWordless);
        // Invisible format characters alone leave the gap to what follows
        // them, so it does not end a link: `<a>cry<img alt=z>&#x200B;</a>pto`.
        // A space of the author's before the first word stands in for it.
        const bool spaced = std::any_of(points.cbegin(), word, [](uint point) { return QChar::isSpace(point); });
        if ((spaced || word != points.cend()) && takeImageGap() && !spaced)
            decoded.prepend(QLatin1Char(' '));
        for (const QChar character : decoded)
            if (!isSpace(character)) {
                partFromQtBlock();
                m_boundary = false;
                m_qtText = m_qtLine = true;
                break;
            }
        // Spaces, and format characters the filter rules ignore as
        // invisible, right after a table's or a row's start tag hold no word,
        // so they get no tag before them, and what follows them is still
        // loose. Any other character, a format character the rules read
        // (U+0600, U+FFFB) or a mark they ignore (U+034F), gets one.
        const bool loose = m_out.size() == m_looseAt;
        const bool shown = loose && word != points.cend();
        if (shown)
            keepLooseText();
        // The reader wraps a pre's text, blanks and all, and Qt's line
        // layout never finishes on 65,536 blanks in a row there, so a long
        // run of them breaks too. Elsewhere Qt collapses them.
        QString broken;
        broken.reserve(decoded.size());
        for (qsizetype k = 0; k < decoded.size(); ++k) {
            const QChar character = decoded.at(k);
            const bool blank = code && breaksLines(character) && character != '\n';
            if (blank && m_blankRun >= maxRunLength) {
                broken += QChar(0x200B);
                m_blankRun = 0;
            }
            m_blankRun = blank ? m_blankRun + 1 : 0;
            // Once the run is long enough the space goes before the next
            // character that starts a cluster of its own, never inside one
            // unless the run is far too long, and never inside a surrogate
            // pair.
            const QChar previous = k > 0 ? decoded.at(k - 1) : m_last;
            const bool startsCluster = !joinsPrevious(decoded, k) && previous != QChar(0x200D);
            if (!breaksLines(character)
                && ((m_run >= maxRunLength && startsCluster)
                    || (m_run >= maxClusterRunLength && !character.isLowSurrogate()))) {
                broken += QChar(0x200B);
                m_run = 0;
            }
            broken += character;
            m_run = breaksLines(character) ? 0 : m_run + 1;
        }
        if (!decoded.isEmpty())
            m_last = decoded.back();
        QString escaped = broken.toHtmlEscaped();
        const qsizetype room = Sanitizer::maxOutputLength - m_out.size();
        if (escaped.size() > room) {
            // Escaping makes a character at most six ("&quot;").
            broken.truncate(qMax<qsizetype>(0, room / 6));
            // Never half of a surrogate pair.
            if (!broken.isEmpty() && broken.back().isHighSurrogate())
                broken.chop(1);
            escaped = broken.toHtmlEscaped();
            m_full = true;
        }
        m_out += escaped;
        if (loose && !shown)
            m_looseAt = m_out.size();
    }

    bool full() const { return m_full || m_out.size() > Sanitizer::maxOutputLength; }

    void start(const Tag &tag) {
        const QString &name = tag.name;
        if (name == QLatin1String("br")) {
            endRuby();
            m_out += QLatin1String("<br>");
            boundary();
        } else if (name == QLatin1String("hr")) {
            endRuby();
            m_out += QLatin1String("<hr>");
            boundary();
        } else if (name == QLatin1String("img")) {
            image(tag);
        } else if (name == QLatin1String("iframe")) {
            embed(tag);
        } else if (name == QLatin1String("figcaption") || name == QLatin1String("summary")) {
            startCaption(name);
        } else if (name == QLatin1String("rt")) {
            endAnnotation();
            m_inRp = false;
            text(u"(");
            m_inRt = true;
        } else if (name == QLatin1String("rp")) {
            endAnnotation();
            m_inRp = true;
        } else if (m_qtStyles && name == QLatin1String("span")) {
            startSpan(tag);
        } else if (m_qtStyles && name == QLatin1String("p") && readQtStyle(tag.style).quote) {
            // Qt never nests paragraphs, so one flag is enough to close it.
            open(named(QStringLiteral("blockquote")));
            m_quoting = true;
        } else if (tableParts.contains(name)) {
            startTablePart(tag);
        } else if (separating.contains(name)) {
            separate();
        } else if (kept.contains(name)) {
            if (name == QLatin1String("dt") || name == QLatin1String("dd"))
                endDefinition();
            open(tag);
        }
    }

    void end(const QString &name) {
        if (name == QLatin1String("br")) {
            // Browsers read a stray </br> as <br>.
            endRuby();
            m_out += QLatin1String("<br>");
            boundary();
        } else if (!m_flatOpen.isEmpty() && tableParts.contains(name)) {
            const qsizetype at = m_flatOpen.lastIndexOf(name);
            if (at >= 0) {
                m_flatOpen.resize(at);
                separate();
            } else {
                // Not one of the flattened tables' own: it ends the open
                // table's cell, row, or the table itself, and the tables
                // left unclosed in there with it, as in a browser.
                m_flatOpen.clear();
                close(name);
            }
        } else if (name == QLatin1String("figcaption") || name == QLatin1String("summary")) {
            endCaption(name);
        } else if (name == QLatin1String("rt")) {
            endAnnotation();
        } else if (name == QLatin1String("rp")) {
            m_inRp = false;
        } else if (name == QLatin1String("ruby")) {
            endRuby();
        } else if (m_qtStyles && name == QLatin1String("span")) {
            endSpan();
        } else if (m_qtStyles && m_quoting && name == QLatin1String("p")) {
            m_quoting = false;
            closeKept(QStringLiteral("blockquote"));
        } else if (separating.contains(name)) {
            separate();
        } else if (kept.contains(name)) {
            closeKept(name);
        }
    }

    QString finish() {
        endAnnotation();
        while (!m_open.isEmpty())
            popOpen();
        return m_out;
    }

private:
    void boundary() {
        m_imageGap = false;
        m_boundary = true;
        m_qtText = m_qtLine = false;
        m_run = 0;
        m_blankRun = 0;
    }

    // Qt starts no block for a list, a table, or a row: what stands in one
    // outside its items or cells (words in bold, a link, an image's label)
    // goes on in the block before it. A table with no cell it drops
    // altogether, and as its end is no break, what follows goes on in the
    // last block Qt started, even one whose end was inside the table. Each
    // of these is a boundary in what the filter rules and the search read,
    // so `a<ul><b>b</b></ul>`, `a<table></table>b`, and
    // `<table><p>a</p></table>b` showed "ab" where they read "a b". Content
    // that would run on so in Qt's block is put on a line of its own, which
    // leaves what they read as it was, but where the output reaches
    // Sanitizer::maxOutputLength: the line break moves where that cuts it.
    void partFromQtBlock() {
        if (!m_boundary || !m_qtText)
            return;
        m_out += QLatin1String("<br>");
        boundary();
    }

    // Whether a shown image that parts the words beside it in what the
    // filter rules read is still to be followed by a space, which is then
    // written before what follows it in its block, unless that begins with a
    // space of its own. As it only ever goes before what follows, no link,
    // block, or line ends in it, which would add an underline or a line's
    // height, and no line of a pre starts with it.
    bool takeImageGap() {
        return std::exchange(m_imageGap, false);
    }

    // Qt drops the text right after a table's or a row's start tag, up to
    // the next tag, where the filter rules and the search read it:
    // `<table><tr>cry<td>pto</td></tr></table>` showed "pto" alone. An empty
    // inline tag before it, which parts no words in what they read, makes it
    // text Qt keeps, where it was written, so what they read stays as it
    // was, but where the output reaches Sanitizer::maxOutputLength. Tables
    // with no such text come out as they were.
    void keepLooseText() {
        if (m_out.size() == m_looseAt)
            m_out += QLatin1String("<b></b>");
    }

    static bool continuesQtBlock(const QString &name) {
        return name == QLatin1String("ul") || name == QLatin1String("ol") || name == QLatin1String("table")
               || name == QLatin1String("tr");
    }

    // A caption's or summary's paragraph, remembered by where it opened so
    // its end closes that and nothing of the author's around it.
    void startCaption(const QString &name) {
        const qsizetype at = m_open.size();
        // A caption reads as one, in italics, and a summary, which no click
        // opens here, as the heading of what it would show.
        open(named(QStringLiteral("p")));
        open(named(QLatin1String(name == QLatin1String("figcaption") ? "em" : "strong")));
        // Each recorded caption holds its own place in m_open, so there are
        // never more of them than maxDepth.
        if (m_open.size() > at)
            m_captions.append({name, at});
        else
            skip(name);
    }

    void endCaption(const QString &name) {
        qsizetype k = m_captions.size() - 1;
        while (k >= 0 && m_captions.at(k).name != name)
            --k;
        const qsizetype shown = k >= 0 ? m_captions.at(k).at : -1;
        const qsizetype skipped = takeSkipped(name, shown);
        if (skipped >= 0) {
            // A caption is a block, so its end ends a ruby inside it even
            // when nothing of it is open to close.
            endRuby();
            closeFrom(skipped);
        } else if (k >= 0) {
            m_captions.resize(k);
            closeFrom(shown);
        }
    }

    // A start that was not shown, an indenting block past maxIndentDepth or
    // maxDepth or a caption past maxDepth, remembered by where in m_open it
    // would be, so its end ends it and nothing of the author's around it,
    // and so it is forgotten once whatever held it closes.
    void skip(const QString &name) {
        const qsizetype at = m_open.size();
        // Repeats at one place are counted, which keeps the list no longer
        // than a few entries for each place in m_open.
        for (qsizetype k = m_skipped.size() - 1; k >= 0 && m_skipped.at(k).at == at; --k) {
            if (m_skipped.at(k).name == name) {
                ++m_skipped[k].count;
                return;
            }
        }
        m_skipped.append({name, at, 1});
    }

    // Where the innermost skipped `name` would be in m_open, using up one of
    // its ends, or -1 when there is none or the shown one at `shown` is
    // inside it.
    qsizetype takeSkipped(const QString &name, qsizetype shown) {
        for (qsizetype k = m_skipped.size() - 1; k >= 0; --k) {
            if (m_skipped.at(k).name != name)
                continue;
            const qsizetype at = m_skipped.at(k).at;
            if (at <= shown)
                return -1;
            if (--m_skipped[k].count == 0)
                m_skipped.removeAt(k);
            return at;
        }
        return -1;
    }

    // A dt's or dd's end tag may be left out: the next term or description
    // in the same list ends it, shown or skipped, as in a browser. As in a
    // browser, it ends nothing outside the innermost table part, list item,
    // quote or list in that list, and a term or description in no list
    // ends nothing.
    void endDefinition() {
        qsizetype scope = m_open.lastIndexOf(QLatin1String("dl"));
        if (scope < 0)
            return;
        for (qsizetype k = m_open.size() - 1; k > scope; --k) {
            const QString &name = m_open.at(k);
            if (name != QLatin1String("dd")
                && (tableParts.contains(name) || name == QLatin1String("li") || indenting.contains(name))) {
                scope = k;
                break;
            }
        }
        for (qsizetype k = scope + 1; k < m_open.size(); ++k) {
            if (m_open.at(k) == QLatin1String("dt") || m_open.at(k) == QLatin1String("dd")) {
                closeFrom(k);
                break;
            }
        }
        // What was shown inside a skipped description ends with it. The
        // list is in the order of m_open, so the first one is the lowest.
        const auto skippedDescription = [scope](const Skipped &skipped) {
            return skipped.at > scope && skipped.name == QLatin1String("dd");
        };
        const auto lowest = std::find_if(m_skipped.cbegin(), m_skipped.cend(), skippedDescription);
        if (lowest != m_skipped.cend() && lowest->at <= m_open.size())
            closeFrom(lowest->at);
        m_skipped.removeIf(skippedDescription);
    }

    // A ruby's annotation and fallback end with the block they are in, as
    // their end tags may be left out, so neither runs on into the next one.
    void endRuby() {
        endAnnotation();
        m_inRp = false;
    }

    // An rt's end tag may be left out: the next annotation, fallback, or
    // the ruby's end ends it, and a stray one is nothing.
    void endAnnotation() {
        if (!m_inRt)
            return;
        m_inRt = false;
        text(u")");
    }

    void separate() {
        endRuby();
        if (m_boundary)
            return;
        m_out += QLatin1String("<br>");
        boundary();
    }

    // A table inside an open table, a row or cell outside one, and rows and
    // cells past the caps become separators, so only one level of table
    // with bounded rows and cells ever reaches Qt.
    void startTablePart(const Tag &tag) {
        const QString &name = tag.name;
        const qsizetype table = m_open.lastIndexOf(QLatin1String("table"));
        if (!m_flatOpen.isEmpty() || (table >= 0 && name == QLatin1String("table"))) {
            if (m_flatOpen.size() < Sanitizer::maxDepth)
                m_flatOpen << name;
            separate();
            return;
        }
        if (name == QLatin1String("table")) {
            m_rows = 0;
            m_tableCell = false;
            open(tag);
            return;
        }
        if (table < 0) {
            separate();
            return;
        }
        if (name == QLatin1String("tr")) {
            // A new row ends the one still open, as in a browser.
            if (m_open.lastIndexOf(QLatin1String("tr")) > table)
                close(QStringLiteral("tr"));
            if (++m_rows > maxTableRows) {
                separate();
                return;
            }
            m_cells = 0;
            openTablePart(tag, table);
            return;
        }
        const qsizetype row = m_open.lastIndexOf(QLatin1String("tr"));
        if (row < table || ++m_cells > maxTableCells) {
            separate();
            return;
        }
        // So does a new cell the one still open.
        const qsizetype cell = qMax(m_open.lastIndexOf(QLatin1String("td")), m_open.lastIndexOf(QLatin1String("th")));
        if (cell > row)
            close(QString(m_open.at(cell)));
        const qsizetype before = m_open.size();
        openTablePart(tag, table);
        m_tableCell |= m_open.size() > before && !m_early.back();
    }

    // After Qt has closed the open table early, a row or cell would be a
    // new table of its own, so it is shown as a line break and held in
    // m_open as closed early from the start: it ends what it ended before,
    // and what is opened inside it ends with it, so what the filter rules
    // and the search read stays as it was, but where the output reaches
    // Sanitizer::maxOutputLength.
    void openTablePart(const Tag &tag, qsizetype table) {
        if (!m_early.at(table)) {
            open(tag);
            return;
        }
        if (m_open.size() >= Sanitizer::maxDepth)
            return;
        m_open << tag.name;
        m_early << true;
        ++m_earlyCount;
        separate();
    }

    void open(const Tag &tag) {
        QString opening = QLatin1Char('<') + tag.name + QLatin1Char('>');
        if (tag.name == QLatin1String("a")) {
            // Links do not nest; a new one ends the one still open, as in a
            // browser. One Qt closed early counts too: what the author
            // opened inside it ends with it, as it did before, which keeps
            // what the filter rules and the search read.
            if (m_open.contains(QLatin1String("a")))
                close(QStringLiteral("a"));
            const QString url = linkTarget(tag.href);
            if (url.isEmpty())
                return;
            opening = QLatin1String("<a href=\"") + url.toHtmlEscaped() + QLatin1String("\">");
        }
        if (!inlines.contains(tag.name))
            endRuby();
        if (m_open.size() >= Sanitizer::maxDepth) {
            // An indenting block's end goes through closeKept, which would
            // otherwise close a shown block of the same name further out.
            if (indenting.contains(tag.name))
                skip(tag.name);
            return;
        }
        if (indenting.contains(tag.name)
            && std::count_if(m_open.cbegin(), m_open.cend(),
                             [](const QString &open) { return indenting.contains(open); })
                   >= Sanitizer::maxIndentDepth) {
            skip(tag.name);
            return;
        }
        closeEarly(qtParent(tag.name));
        const bool qtText = m_qtText;
        m_open << tag.name;
        m_early << false;
        m_out += opening;
        if (tag.name == QLatin1String("table") || tag.name == QLatin1String("tr"))
            m_looseAt = m_out.size();
        if (!inlines.contains(tag.name)) {
            boundary();
            // After the end of a block, though, Qt starts one here.
            if (continuesQtBlock(tag.name))
                m_qtText = m_qtLine = qtText;
        }
    }

    // Qt's HTML parser does not nest every tag where it is written: a
    // paragraph whose nearest block is a paragraph, past inline tags and a
    // table or row outside its cells, becomes the next one, as does a list
    // item right inside a list item, and a term, description, row, or cell
    // goes up to the nearest tag that may hold it, or to the top. What it
    // passes over is closed there, so the end tags written for those later
    // match nothing and are dropped, and the text after them joins the block
    // of the text before: `<p><p></p>cry</p>pto` showed "crypto" where the
    // filter rules and the search read "cry pto". This is the index in
    // m_open of the tag Qt nests `name` in, or -1 for none, so that what it
    // would pass over is closed first.
    qsizetype qtParent(const QString &name) const {
        qsizetype parent = shownBelow(m_open.size());
        if (name == QLatin1String("p")) {
            qsizetype block = parent;
            while (block >= 0
                   && (inlines.contains(m_open.at(block)) || m_open.at(block) == QLatin1String("table")
                       || m_open.at(block) == QLatin1String("tr")))
                block = shownBelow(block);
            if (block >= 0 && m_open.at(block) == QLatin1String("p"))
                parent = shownBelow(block);
        } else if (name == QLatin1String("li") && parent >= 0 && m_open.at(parent) == QLatin1String("li")) {
            parent = shownBelow(parent);
        }
        const auto holds = [&name](const QString &open) {
            if (name == QLatin1String("dd") || name == QLatin1String("dt"))
                return open == QLatin1String("dl");
            if (name == QLatin1String("tr"))
                return open == QLatin1String("table");
            if (name == QLatin1String("td") || name == QLatin1String("th"))
                return open == QLatin1String("tr");
            return true;
        };
        while (parent >= 0 && !holds(m_open.at(parent)))
            parent = shownBelow(parent);
        return parent;
    }

    // The innermost tag below m_open[at] that is not closed early, or -1.
    qsizetype shownBelow(qsizetype at) const {
        do
            --at;
        while (at >= 0 && m_early.at(at));
        return at;
    }

    bool shownOpen(const QString &name) const {
        for (qsizetype k = 0; k < m_open.size(); ++k)
            if (m_open.at(k) == name && !m_early.at(k))
                return true;
        return false;
    }

    // Closes the tags above m_open[parent] the way Qt would, leaving them in
    // m_open, so the author's end tags still end what they ended before.
    void closeEarly(qsizetype parent) {
        bool block = false;
        for (qsizetype k = m_open.size() - 1; k > parent; --k) {
            if (m_early.at(k))
                continue;
            m_out += QLatin1String("</") + m_open.at(k) + '>';
            m_early[k] = true;
            ++m_earlyCount;
            block |= !inlines.contains(m_open.at(k));
        }
        if (block) {
            const bool qtLine = m_qtLine;
            boundary();
            m_qtLine = qtLine;
        }
    }

    // Ends the innermost open tag, writing its end tag unless it was closed
    // early; returns whether it was.
    bool popOpen() {
        const QString name = m_open.takeLast();
        if (m_early.takeLast()) {
            --m_earlyCount;
            return true;
        }
        m_out += QLatin1String("</") + name + '>';
        return false;
    }

    // A kept tag's end. When its start was one of the indenting blocks past
    // either limit, it ends only what was opened inside that block.
    void closeKept(const QString &name) {
        const qsizetype skipped = takeSkipped(name, m_open.lastIndexOf(name));
        if (skipped >= 0) {
            // Every skipped start is a block, so its end ends a ruby inside
            // it even when nothing of it is open to close.
            endRuby();
            closeFrom(skipped);
        } else
            close(name);
    }

    void close(const QString &name) {
        const qsizetype at = m_open.lastIndexOf(name);
        if (at >= 0)
            closeFrom(at);
    }

    void closeFrom(qsizetype at) {
        // Only the end of a block is a boundary: after "a<em>b</em>" a block
        // that Qt does not get still needs its separator.
        for (qsizetype k = at; k < m_open.size(); ++k) {
            if (!inlines.contains(m_open.at(k))) {
                endRuby();
                break;
            }
        }
        // Qt reads the ends in a row from the innermost out, and the
        // outermost block among them decides whether what follows starts a
        // block: the end of a table Qt dropped lets it run on.
        bool block = false, earlyBlock = false, runsOn = false;
        while (m_open.size() > at) {
            const bool closesBlock = !inlines.contains(m_open.back());
            const bool dropped = !m_tableCell && m_open.back() == QLatin1String("table");
            if (popOpen()) {
                earlyBlock |= closesBlock;
            } else if (closesBlock) {
                block = true;
                runsOn = dropped;
            }
        }
        // The end of a block closed early ends nothing in Qt's eyes any more,
        // but it parted the words around it in what the filter rules and the
        // search read, and still does, so the reader shows a line break
        // there.
        if (block) {
            const bool qtLine = m_qtLine;
            boundary();
            m_qtLine = qtLine;
            if (runsOn)
                m_qtText = qtLine;
        } else if (earlyBlock) {
            separate();
        }
        if (!m_open.contains(QLatin1String("table")))
            m_flatOpen.clear();
        forgetClosed();
    }

    void forgetClosed() {
        if (!m_captions.isEmpty())
            m_captions.removeIf([this](const Caption &caption) { return caption.at >= m_open.size(); });
        // The list is in the order of m_open, so what was skipped inside the
        // closed tags is at its end.
        while (!m_skipped.isEmpty() && m_skipped.back().at > m_open.size())
            m_skipped.removeLast();
    }

    // The tags a span's style stands for, opened in a fixed order and
    // closed with it. Each span remembers where its tags begin, so its end
    // closes them and whatever is still open inside them.
    void startSpan(const Tag &tag) {
        if (m_spans.size() >= Sanitizer::maxDepth) {
            ++m_spanOverflow;
            return;
        }
        m_spans << m_open.size();
        const QtStyle style = readQtStyle(tag.style);
        if (style.bold)
            open(named(QStringLiteral("strong")));
        if (style.italic)
            open(named(QStringLiteral("em")));
        if (style.struck)
            open(named(QStringLiteral("s")));
        if (style.monospace)
            open(named(QStringLiteral("code")));
    }

    void endSpan() {
        if (m_spanOverflow > 0) {
            --m_spanOverflow;
            return;
        }
        if (m_spans.isEmpty())
            return;
        const qsizetype start = m_spans.takeLast();
        while (m_open.size() > start)
            popOpen();
        forgetClosed();
    }

    // The checked, encoded address for a link or image, or empty.
    QString linkTarget(const QString &href) const {
        const QUrl url = Sanitizer::webUrl(href, m_base);
        const QString encoded = url.isEmpty() ? QString() : url.toString(QUrl::FullyEncoded);
        return encoded.size() > maxUrlLength ? QString() : encoded;
    }

    // The image's source: its srcset's candidate, its data-src, or its src.
    QString imageSource(const Tag &tag) const {
        for (const QString *candidates : {&tag.dataSrcset, &tag.srcset}) {
            const QString url = pickCandidate(*candidates, [this](const QString &href) { return linkTarget(href); });
            if (!url.isEmpty())
                return url;
        }
        const QString lazy = linkTarget(tag.dataSrc);
        return lazy.isEmpty() ? linkTarget(tag.src) : lazy;
    }

    void image(const Tag &tag) {
        const QString url = imageSource(tag);
        if (url.isEmpty())
            return;
        // A fragment names no other image, so the image is known without
        // it. In a fully encoded URL, a '#' can only start the fragment.
        const QString key = url.left(url.indexOf('#'));
        if (m_images.found && !m_found.contains(key)) {
            m_found.insert(key);
            *m_images.found << key;
        }
        const Sanitizer::LocalImage *local =
            m_images.local && m_images.local->contains(key) ? &*m_images.local->constFind(key) : nullptr;
        const QString alt = shortDescription(tag.alt);
        // QUrl takes file://host/path for a local file too, though it is
        // another machine's.
        if (local && local->file.isLocalFile() && local->file.host().isEmpty()) {
            // Qt adds an image outside any block to the block before it, on
            // that block's last line, where a browser gives it a line of its
            // own.
            const bool own = m_earlyCount == m_open.size();
            if (!own)
                partFromQtBlock();
            // Never wider than the text, and as tall as that makes it.
            m_out += QLatin1String(own ? "<p><img src=\"" : "<img src=\"")
                     + local->file.toString(QUrl::FullyEncoded).toHtmlEscaped() + QLatin1Char('"');
            if (local->width > 0)
                m_out += QStringLiteral(" width=\"%1\"").arg(local->width);
            m_out += QLatin1String(own ? " style=\"max-width: 100%\"></p>" : " style=\"max-width: 100%\">");
            if (own) {
                boundary();
            } else {
                m_boundary = false;
                m_qtText = m_qtLine = true;
                // The filter rules and the search read a described image as
                // its description between spaces (see labelledLink()), and a
                // Markdown article's read its label, described or not, so
                // the words beside it are two. Shown at its own width, an
                // image a pixel wide parted nothing a reader sees:
                // `cry<img alt=z>pto` read "cry z pto" and showed "crypto".
                // A space before what follows it in the block parts them in
                // the reader too (see takeImageGap()). An HTML image with no
                // description parts nothing in what they read, so it gets
                // none.
                m_imageGap = m_imageGap || m_qtStyles || !alt.isEmpty();
            }
            return;
        }
        QString label;
        if (!m_imageLabels)
            label = alt;
        else if (alt.isEmpty())
            label = QCoreApplication::translate("Sanitizer", "[image]");
        else
            label = QCoreApplication::translate("Sanitizer", "[image: %1]").arg(alt);
        labelledLink(url, label);
    }

    // An embedded page, a video player mostly, is not shown, but where it
    // goes is: a link to it, labelled with its title and its host. Its
    // source is a lazy loader's data-src, else its src.
    void embed(const Tag &tag) {
        const QString lazy = linkTarget(tag.dataSrc);
        const QString url = lazy.isEmpty() ? linkTarget(tag.src) : lazy;
        if (url.isEmpty())
            return;
        QString label = shortDescription(tag.title);
        if (m_imageLabels) {
            // The host is always there, as the address spells it, so
            // neither a title nor a lookalike in another script passes for
            // a familiar one; and the title has no brackets, so it cannot
            // fake a label of its own.
            const QString host = QUrl(url).host(QUrl::FullyEncoded);
            const QString title = shortDescription(QString(tag.title).remove('[').remove(']'));
            label = title.isEmpty() ? QCoreApplication::translate("Sanitizer", "[embed: %1]").arg(host)
                                    : QCoreApplication::translate("Sanitizer", "[embed: %1 (%2)]").arg(title, host);
        }
        labelledLink(url, label);
    }

    void labelledLink(const QString &url, const QString &label) {
        if (label.isEmpty())
            return;
        // The description alone has no brackets to part it from the words
        // around it, which a link holding the image or embed would run into
        // it.
        const QString padding = m_imageLabels ? QString() : QStringLiteral(" ");
        partFromQtBlock();
        const QString gap = takeImageGap() ? QStringLiteral(" ") : QString();
        // Inside a link the label is part of that link already.
        if (shownOpen(QStringLiteral("a"))) {
            keepLooseText();
            m_out += gap + padding + label.toHtmlEscaped() + padding;
        } else
            m_out += gap + padding + QLatin1String("<a href=\"") + url.toHtmlEscaped() + QLatin1String("\">")
                     + label.toHtmlEscaped() + QLatin1String("</a>") + padding;
        m_boundary = false;
        m_qtText = m_qtLine = true;
    }

    QUrl m_base;
    bool m_qtStyles = false;
    bool m_imageLabels = true;
    Sanitizer::Images m_images;
    QSet<QString> m_found;
    bool m_quoting = false;
    QList<qsizetype> m_spans;
    int m_spanOverflow = 0;
    // Open captions and summaries: where each one's paragraph is in m_open.
    struct Caption {
        QString name;
        qsizetype at = 0;
    };
    QList<Caption> m_captions;
    // Starts that were not shown and whose ends are still to come, by name
    // and where in m_open each would be, with how many there are of each.
    struct Skipped {
        QString name;
        qsizetype at = 0;
        int count = 0;
    };
    QList<Skipped> m_skipped;
    // Inside an rt, whose closing parenthesis is still to come, and inside
    // an rp, whose text goes.
    bool m_inRt = false;
    bool m_inRp = false;
    QString m_out;
    QStringList m_open;
    // Whether each tag in m_open was closed early by qtParent(), or opened
    // so by openTablePart(), and how many were.
    QList<bool> m_early;
    qsizetype m_earlyCount = 0;
    bool m_boundary = true;
    // Whether what is written next would go on in a block of Qt's that
    // holds something: a boundary() is a break there too, but for the
    // starts continuesQtBlock() names and the end of a table Qt dropped.
    // And whether the last block or line Qt started holds something, which
    // the end of a block leaves as it was.
    bool m_qtText = false;
    bool m_qtLine = false;
    bool m_full = false;
    // Characters since the last line break opportunity, and the last one.
    int m_run = 0;
    QChar m_last;
    // Blanks in a row inside a pre.
    int m_blankRun = 0;
    // The table parts opened inside the open table, which are shown flat;
    // rows of the open table, and cells of its open row.
    QStringList m_flatOpen;
    int m_rows = 0;
    int m_cells = 0;
    // Whether the open table has shown a cell; Qt drops one that has none.
    bool m_tableCell = false;
    // The end of the output when it last ended in a table's or a row's
    // start tag and blanks, whose text Qt drops (see keepLooseText()).
    qsizetype m_looseAt = -1;
    // See takeImageGap().
    bool m_imageGap = false;
};

// Reads the tag starting at html[i] == '<' (a start or end tag whose name
// begins with a letter). Returns the index just past its '>', or -1 when the
// text ends inside it. Quoted attribute values may hold '>'.
qsizetype readTag(const QString &html, qsizetype i, Tag &tag) {
    const qsizetype size = html.size();
    tag.end = html.at(i + 1) == '/';
    qsizetype j = tag.end ? i + 2 : i + 1;
    const qsizetype nameStart = j;
    while (j < size && !isSpace(html.at(j)) && html.at(j) != '/' && html.at(j) != '>')
        ++j;
    tag.name = html.mid(nameStart, j - nameStart).toLower();
    int seen = 0;
    while (j < size) {
        while (j < size && isSpace(html.at(j)))
            ++j;
        if (j >= size)
            return -1;
        if (html.at(j) == '>')
            return j + 1;
        if (html.at(j) == '/') {
            ++j;
            if (j < size && html.at(j) == '>') {
                tag.selfClosing = true;
                return j + 1;
            }
            continue;
        }
        const qsizetype attributeStart = j;
        while (j < size && !isSpace(html.at(j)) && html.at(j) != '=' && html.at(j) != '>' && html.at(j) != '/')
            ++j;
        if (j == attributeStart)
            ++j;
        const QString name = html.mid(attributeStart, j - attributeStart).toLower();
        while (j < size && isSpace(html.at(j)))
            ++j;
        QString value;
        if (j < size && html.at(j) == '=') {
            ++j;
            while (j < size && isSpace(html.at(j)))
                ++j;
            if (j < size && (html.at(j) == '"' || html.at(j) == '\'')) {
                const qsizetype close = html.indexOf(html.at(j), j + 1);
                if (close < 0)
                    return -1;
                value = html.mid(j + 1, close - j - 1);
                j = close + 1;
            } else {
                const qsizetype valueStart = j;
                while (j < size && !isSpace(html.at(j)) && html.at(j) != '>')
                    ++j;
                value = html.mid(valueStart, j - valueStart);
            }
        }
        // The first of a repeated attribute wins, as in a browser.
        const int which = name == QLatin1String("href")          ? 1
                          : name == QLatin1String("src")         ? 2
                          : name == QLatin1String("data-src")    ? 4
                          : name == QLatin1String("alt")         ? 8
                          : name == QLatin1String("style")       ? 16
                          : name == QLatin1String("srcset")      ? 32
                          : name == QLatin1String("data-srcset") ? 64
                          : name == QLatin1String("title")       ? 128
                                                                 : 0;
        if (which && !(seen & which)) {
            seen |= which;
            const QString decoded = FeedParser::decodeEntities(value);
            (which == 1    ? tag.href
             : which == 2  ? tag.src
             : which == 4  ? tag.dataSrc
             : which == 8  ? tag.alt
             : which == 16 ? tag.style
             : which == 32 ? tag.srcset
             : which == 64 ? tag.dataSrcset
                           : tag.title) = decoded;
        }
    }
    return -1;
}

// Where the raw text of `name` (script, style, ...) ends: the index of its
// "</name" closer, or the end of the text when it has none.
qsizetype rawTextEnd(const QString &html, qsizetype from, const QString &name) {
    const QString closer = QLatin1String("</") + name;
    qsizetype at = from;
    while ((at = html.indexOf(closer, at, Qt::CaseInsensitive)) >= 0) {
        const qsizetype after = at + closer.size();
        if (after >= html.size() || isSpace(html.at(after)) || html.at(after) == '>' || html.at(after) == '/')
            return at;
        at = after;
    }
    return html.size();
}
}

namespace Sanitizer {
QUrl webUrl(const QString &href, const QUrl &base) {
    // Browsers drop tabs and newlines anywhere in a URL and trim controls and
    // spaces from its ends, so "java\tscript:" is javascript: to them; this
    // reads it the same way before checking the scheme.
    QString cleaned;
    cleaned.reserve(href.size());
    for (const QChar character : href)
        if (character != '\t' && character != '\n' && character != '\r')
            cleaned += character;
    qsizetype first = 0, last = cleaned.size();
    while (first < last && cleaned.at(first).unicode() <= 0x20)
        ++first;
    while (last > first && cleaned.at(last - 1).unicode() <= 0x20)
        --last;
    cleaned = cleaned.mid(first, last - first);
    if (cleaned.isEmpty())
        return {};
    const QUrl relative(cleaned);
    QUrl url = base.isValid() && !base.isRelative() ? base.resolved(relative) : relative;
    const QString scheme = url.scheme().toLower();
    if (!url.isValid() || (scheme != QLatin1String("http") && scheme != QLatin1String("https"))
        || url.host().isEmpty())
        return {};
    // Credentials in a link only serve to disguise where it goes.
    return url.adjusted(QUrl::RemoveUserInfo);
}

QString plainToRichText(const QString &text) {
    // A summary stored before FeedParser::cleanText() made U+FFFE a space
    // may still hold one, and any may hold U+FFFC. Well-formed first, as
    // linesToRichText() is, so dropping an override between two lone halves
    // pairs no two.
    QString clean =
        withControlsAsSpaces(withObjectsReplaced(KeywordFilter::wellFormed(text.left(maxInputLength))));
    clean.removeIf(isDirectionOverride);
    if (clean.isEmpty())
        return {};
    return QLatin1String("<p>") + clean.toHtmlEscaped() + QLatin1String("</p>");
}

QString linesToRichText(const QString &text) {
    // Well-formed first: QRegularExpression parts no paragraph of text holding
    // a lone surrogate, and dropping an override between two would pair them.
    QString clean = KeywordFilter::wellFormed(text.left(maxInputLength));
    clean.removeIf(isDirectionOverride);
    clean.replace(QLatin1String("\r\n"), QLatin1String("\n"));
    QString out;
    static const QRegularExpression blank(QStringLiteral("\\n[ \\t]*\\n\\s*"));
    for (const QString &paragraph : clean.split(blank, Qt::SkipEmptyParts)) {
        const QString trimmed = paragraph.trimmed();
        if (!trimmed.isEmpty())
            out += QLatin1String("<p>") + trimmed.toHtmlEscaped().replace('\n', QLatin1String("<br>"))
                + QLatin1String("</p>");
    }
    return out;
}

QString toRichText(const QString &input, const QUrl &base, const Options &options) {
    // Lone surrogates as U+FFFD, as the library stores them: dropping a tag,
    // an override, or an invisible character between two would pair them.
    const QString html = KeywordFilter::wellFormed(input.left(options.maxInputLength));
    const qsizetype size = html.size();
    Writer writer(base, options.qtStyles, options.imageLabels, options.images);
    // Inside an element dropped with its content: its name and how deeply it
    // nests in itself.
    QString skipping;
    int skipDepth = 0;

    qsizetype i = 0, textStart = 0;
    auto flush = [&](qsizetype end) {
        if (skipping.isEmpty() && end > textStart)
            writer.text(QStringView(html).mid(textStart, end - textStart));
    };
    bool cut = input.size() > options.maxInputLength;
    while (i < size) {
        // Every link and image carries a whole URL, so a few bytes of input
        // can become many of output; past the cap the rest goes.
        if (writer.full()) {
            cut = true;
            textStart = size;
            break;
        }
        i = html.indexOf('<', i);
        if (i < 0)
            break;
        const QChar next = i + 1 < size ? html.at(i + 1) : QChar();
        const QChar afterSlash = i + 2 < size ? html.at(i + 2) : QChar();
        if (QStringView(html).mid(i, 4) == QLatin1String("<!--")) {
            flush(i);
            const qsizetype end = html.indexOf(QLatin1String("-->"), i + 4);
            i = textStart = end < 0 ? size : end + 3;
            continue;
        }
        if (next == '!' || next == '?' || (next == '/' && !isAsciiLetter(afterSlash) && afterSlash != QChar())) {
            // Doctypes, processing instructions, CDATA, and "</ x>" are bogus
            // comments up to the next '>'.
            flush(i);
            const qsizetype end = html.indexOf('>', i + 1);
            i = textStart = end < 0 ? size : end + 1;
            continue;
        }
        if (!isAsciiLetter(next) && !(next == '/' && isAsciiLetter(afterSlash))) {
            // A '<' that starts no tag is text.
            ++i;
            continue;
        }
        flush(i);
        Tag tag;
        const qsizetype after = readTag(html, i, tag);
        if (after < 0) {
            // A tag still open at the end swallows the rest of the text.
            i = textStart = size;
            break;
        }
        i = textStart = after;

        if (!skipping.isEmpty()) {
            if (tag.name == skipping && !tag.selfClosing)
                skipDepth += tag.end ? -1 : 1;
            if (skipDepth == 0)
                skipping.clear();
            else if (!tag.end && rawDropped.contains(tag.name))
                i = textStart = rawTextEnd(html, i, tag.name);
            continue;
        }
        tag.name = aliases.value(tag.name, tag.name);
        if (tag.end) {
            writer.end(tag.name);
            continue;
        }
        if (rawDropped.contains(tag.name)) {
            // An iframe's link stays, though what it holds goes.
            if (tag.name == QLatin1String("iframe"))
                writer.start(tag);
            i = textStart = rawTextEnd(html, i, tag.name);
            continue;
        }
        if (droppedWithContent.contains(tag.name)) {
            if (!tag.selfClosing && !voids.contains(tag.name)) {
                skipping = tag.name;
                skipDepth = 1;
            }
            continue;
        }
        writer.start(tag);
    }
    flush(size);
    cut |= writer.full();
    QString out = writer.finish();
    if (cut)
        out += QLatin1String("<p>") + QChar(0x2026) + QLatin1String("</p>");
    return out;
}
}

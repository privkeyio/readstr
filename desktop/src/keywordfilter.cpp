#include "keywordfilter.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRandomGenerator>

#include <QHash>
#include <QSet>
#include <QStringList>

#include <re2/re2.h>

#include <algorithm>
#include <string>
#include <string_view>

namespace KeywordFilter {
namespace {
// One rule's expression. RE2 reads the text as UTF-8, finds whether the
// pattern matches anywhere in it without ever backtracking, and folds case
// by Unicode's simple folding when asked to. Nothing captures, which keeps
// it on the fastest matcher; errors are reported here, never logged.
std::shared_ptr<const re2::RE2> compile(const std::string &pattern, bool caseSensitive) {
    re2::RE2::Options options;
    options.set_encoding(re2::RE2::Options::EncodingUTF8);
    options.set_case_sensitive(caseSensitive);
    options.set_never_capture(true);
    options.set_max_mem(regexMaxMemory);
    options.set_log_errors(false);
    return std::make_shared<const re2::RE2>(pattern, options);
}

std::string utf8(const QString &text) {
    const QByteArray bytes = wellFormed(text).toUtf8();
    return std::string(bytes.constData(), size_t(bytes.size()));
}

// Unicode's idea of a word character: a letter, digit, mark, or underscore.
bool isWordCharacter(char32_t c) {
    return c == U'_' || QChar::isLetterOrNumber(c) || QChar::isMark(c);
}

// Whether the code point that ends just before `index` is a word character.
bool wordBefore(const QString &text, qsizetype index) {
    if (index <= 0)
        return false;
    const QChar low = text.at(index - 1);
    if (low.isLowSurrogate() && index >= 2 && text.at(index - 2).isHighSurrogate())
        return isWordCharacter(QChar::surrogateToUcs4(text.at(index - 2), low));
    return isWordCharacter(low.unicode());
}

// Whether the code point that starts at `index` is a word character.
bool wordAt(const QString &text, qsizetype index) {
    if (index >= text.size())
        return false;
    const QChar high = text.at(index);
    if (high.isHighSurrogate() && index + 1 < text.size() && text.at(index + 1).isLowSurrogate())
        return isWordCharacter(QChar::surrogateToUcs4(high, text.at(index + 1)));
    return isWordCharacter(high.unicode());
}

// `word` as a whole word: found where no word character touches it on
// either side, which also finds "C++" or ".NET", where \b around them would
// not. Not with RE2: its \b knows only ASCII word characters, it has no
// lookbehind, and the Unicode classes that would stand in for both make it
// fall back to its slowest matcher, hundreds of times slower than this.
bool containsWord(const QString &text, const QString &word, Qt::CaseSensitivity sensitivity) {
    for (qsizetype from = 0; (from = text.indexOf(word, from, sensitivity)) >= 0; ++from)
        if (!wordBefore(text, from) && !wordAt(text, from + word.size()))
            return true;
    return false;
}

// A pattern RE2 refuses for what it never supports, rather than for a
// mistake: a lookahead or lookbehind, or a reference back to a group.
bool unsupported(const re2::RE2 &expression) {
    const std::string &arg = expression.error_arg();
    const auto startsWith = [&arg](std::string_view prefix) { return arg.compare(0, prefix.size(), prefix) == 0; };
    switch (expression.error_code()) {
    case re2::RE2::ErrorBadPerlOp:
        return startsWith("(?=") || startsWith("(?!") || startsWith("(?<=") || startsWith("(?<!");
    case re2::RE2::ErrorBadEscape:
        return arg.size() >= 2 && ((arg[1] >= '1' && arg[1] <= '9') || arg[1] == 'k' || arg[1] == 'g');
    default: return false;
    }
}

template <typename Enum>
std::optional<Enum> fromName(const QString &name, std::initializer_list<std::pair<const char *, Enum>> names) {
    for (const auto &[text, value] : names)
        if (name == QLatin1String(text))
            return value;
    return std::nullopt;
}

// One field of an article, made, normalized, and encoded only when a rule
// first reads it, and then once for all the rules. It is read in its
// matchingForm(), as the search and saved views read it, so a rule finds
// "cryp&shy;to" and "cry&#8203;pto" where the reader shows "crypto", and
// "proﬁt", or "cafe" and a combining acute, where it shows "profit" or
// "café"; a regular expression too. matchingForm() replaces lone surrogates
// first, so dropping a character between two of them cannot join them into
// one.
class Subject {
public:
    explicit Subject(std::function<QString()> make) : m_make(std::move(make)) {}

    const QString &text() {
        if (!m_made) {
            m_text = matchingForm(m_make());
            m_made = true;
        }
        return m_text;
    }
    // The first maxRegexSubject bytes of the text, for a regular
    // expression, never ending inside a character. Only as many UTF-16
    // units are encoded as could fill them, each being one byte at least,
    // so a long text is never encoded whole to be cut. A pair parted there
    // loses its high half, as the cut below would drop the character
    // anyway: the text is well formed, so what is encoded is the start of
    // its UTF-8, and is cut where the whole would be.
    std::string_view bytes() {
        if (!m_encoded) {
            QStringView prefix = QStringView(text()).left(maxRegexSubject);
            if (!prefix.isEmpty() && prefix.back().isHighSurrogate())
                prefix.chop(1);
            const QByteArray encoded = prefix.toUtf8();
            m_utf8.assign(encoded.constData(), size_t(encoded.size()));
            m_encoded = true;
        }
        size_t size = m_utf8.size();
        if (size > size_t(maxRegexSubject)) {
            size = size_t(maxRegexSubject);
            while (size > 0 && (static_cast<unsigned char>(m_utf8[size]) & 0xC0) == 0x80)
                --size;
        }
        return std::string_view(m_utf8.data(), size);
    }

private:
    std::function<QString()> m_make;
    bool m_made = false;
    bool m_encoded = false;
    QString m_text;
    std::string m_utf8;
};
}

bool isInvisible(char32_t point) {
    if (point < 0x00AD)
        return false;
    return point == 0x00AD || point == 0x034F || point == 0x061C || point == 0x17B4 || point == 0x17B5
           || (point >= 0x180B && point <= 0x180F) || (point >= 0x200B && point <= 0x200F)
           || (point >= 0x202A && point <= 0x202E) || (point >= 0x2060 && point <= 0x206F)
           || (point >= 0xFE00 && point <= 0xFE0F) || point == 0xFEFF || (point >= 0xFFF0 && point <= 0xFFF8)
           || (point >= 0x1BCA0 && point <= 0x1BCA3) || (point >= 0x1D173 && point <= 0x1D17A)
           || (point >= 0xE0000 && point <= 0xE0FFF);
}

QString withoutInvisibles(QString text) {
    // Joiners, non-joiners, and variation selectors also choose how emoji
    // and Persian or Indic letters are drawn, but they go from the text and
    // from what is looked for in it alike (a rule's word, a search, a view's
    // word), and never from what is shown or stored. That is a trade-off,
    // made on purpose: the zero-width non-joiner inside a Persian word, and
    // the zero-width space that Thai, Lao, Khmer, and Burmese text uses
    // between words, go too, so the two halves read as one word to the
    // search and to a Word rule, while a Contains rule and a saved view's
    // words, which look for a substring, still find either half. Persian
    // written without the non-joiner then matches Persian written with it.
    // Reading a zero-width space as a break instead would let a feed write
    // "cry&#8203;pto" to keep an article from a rule for "crypto", the
    // evasion this closes; and the search's tokenizer (unicode61) does not
    // part Thai into words anyway, and the search already joined the words
    // of an article's text at each U+200B before this (searchBody() in
    // store.cpp). Text without any is returned as it came, still sharing
    // its data.
    //
    // Lone surrogates are made U+FFFD first (wellFormed()), as SQLite stores
    // them: dropping a character between a lone high and a lone low half
    // would otherwise join them into a character no one wrote, which can
    // itself be one of these (U+DB40, U+200B, U+DC41 would become the tag
    // U+E0041), so the result would not be free of them.
    text = wellFormed(text);
    const qsizetype size = text.size();
    const QChar *read = text.constData();
    QChar *write = nullptr;
    qsizetype kept = 0;
    for (qsizetype i = 0; i < size;) {
        const bool pair = read[i].isHighSurrogate() && i + 1 < size && read[i + 1].isLowSurrogate();
        const char32_t point = pair ? QChar::surrogateToUcs4(read[i], read[i + 1]) : read[i].unicode();
        const qsizetype width = pair ? 2 : 1;
        if (isInvisible(point)) {
            if (!write) {
                write = text.data();
                read = write;
                kept = i;
            }
        } else if (write) {
            for (qsizetype unit = 0; unit < width; ++unit)
                write[kept++] = read[i + unit];
        }
        i += width;
    }
    if (write)
        text.truncate(kept);
    return text;
}

namespace {
// About as many UTF-16 units of NFKD as one QString::normalized() call is
// given. Qt's normalization inserts each decomposition, and removes each
// character it composes, in place, so its time grows with the square of
// what it changes in one call: 40,000 U+FDFA, each 18 letters and spaces
// in NFKC, took 6 seconds whole. Bounded calls keep the whole linear.
constexpr qsizetype normalizeBatch = 256;
// A piece is given to Qt only while it stays within this. Unicode has no
// piece that grows past it without a supplementary character, which goes
// to compose() anyway; one that did would go there too, rather than make a
// call without a bound.
constexpr qsizetype maxQtPiece = 4 * normalizeBatch;

quint64 pairKey(char32_t first, char32_t second) {
    return (quint64(first) << 32) | second;
}

char32_t pointAt(const QString &text, qsizetype i, qsizetype *width) {
    const QChar high = text.at(i);
    if (high.isHighSurrogate() && i + 1 < text.size() && text.at(i + 1).isLowSurrogate()) {
        *width = 2;
        return QChar::surrogateToUcs4(high, text.at(i + 1));
    }
    *width = 1;
    return high.unicode();
}

// What one code point is to matchingForm(), in its NFKD.
struct Form {
    // The text it is matched as, when that is not its NFKC: see
    // matchingForm() for the symbols that have one. Null for the others.
    QString replacement;
    // Its own NFKD and NFD, for compose().
    QString decomposed, canonical;
    char32_t first = 0, last = 0;
    // The non-starters it starts and ends with, and whether it is nothing
    // else.
    int leading = 0, trailing = 0;
    bool nonStartersOnly = false;
    // Whether it holds a character of a supplementary composition.
    bool supplementary = false;
    qsizetype weight = 0;
    // Whether it is a symbol kept apart from a word beside it by a space
    // (matchingForm()), and whether what it is read as starts or ends with
    // a word character.
    bool padded = false, startsWord = false, endsWord = false;
};

// What matchingForm() knows of Unicode, built once from Qt's own tables.
struct Tables {
    // Every code point with a decomposition.
    QHash<char32_t, Form> forms;
    // The primary composites, by their two parts; Hangul is worked out.
    QHash<quint64, char32_t> composites;
    // The starters that are the second part of a composite, and each of
    // them paired with the code point the first part's NFD ends with.
    QSet<char32_t> joiningStarters;
    QSet<quint64> joins;
    // The code points of the compositions Qt gets wrong (matchingForm()):
    // the first one of each first part's NFD, and each supplementary second
    // part. None is below the lowest.
    QSet<char32_t> supplementary;
    char32_t lowestSupplementary = QChar::LastValidCodePoint + 1;
};

bool isHangulLeading(char32_t c) { return c >= 0x1100 && c <= 0x1112; }
bool isHangulVowel(char32_t c) { return c >= 0x1161 && c <= 0x1175; }
bool isHangulTrailing(char32_t c) { return c >= 0x11A8 && c <= 0x11C2; }
bool isHangulSyllable(char32_t c) { return c >= 0xAC00 && c <= 0xD7A3; }

// `emitted`, which a code point is read as, measured in its NFKD.
Form describe(const QString &emitted, const QSet<char32_t> &supplementary) {
    Form form;
    const QString decomposed = emitted.normalized(QString::NormalizationForm_KD);
    const QList<uint> points = decomposed.toUcs4();
    form.weight = decomposed.size();
    if (points.isEmpty())
        return form;
    form.first = points.first();
    form.last = points.last();
    while (form.leading < points.size() && QChar::combiningClass(points.at(form.leading)) != 0)
        ++form.leading;
    form.nonStartersOnly = form.leading == points.size();
    while (form.trailing < points.size() && QChar::combiningClass(points.at(points.size() - 1 - form.trailing)) != 0)
        ++form.trailing;
    form.supplementary = std::any_of(points.begin(), points.end(),
                                     [&](uint point) { return supplementary.contains(point); });
    return form;
}

const Tables &normalizationTables() {
    static const Tables built = [] {
        Tables tables;
        const auto single = [](char32_t point) { return QString::fromUcs4(&point, 1); };
        struct Pair {
            char32_t composite, first, second;
        };
        QList<Pair> pairs;
        QList<char32_t> decomposable;
        for (char32_t point = 0; point <= QChar::LastValidCodePoint; ++point) {
            const QChar::Decomposition tag = QChar::decompositionTag(point);
            if (tag == QChar::NoDecomposition)
                continue;
            decomposable << point;
            if (tag != QChar::Canonical || isHangulSyllable(point))
                continue;
            const QList<uint> parts = QChar::decomposition(point).toUcs4();
            if (parts.size() == 2)
                pairs << Pair{point, parts.at(0), parts.at(1)};
        }
        // Which pairs compose: not those whose first part is a non-starter,
        // nor those Unicode excludes, which Qt's NFC takes apart where it
        // keeps a composite that composes as it is. Qt's slip after a
        // supplementary composition (see matchingForm()) makes it take
        // apart U+16126, whose first part U+16121 is itself composed, and
        // keep apart U+105D2 U+0307 given alone; so a supplementary
        // composite with a composed first part composes when that part
        // does, as no composite Unicode excludes is made of a supplementary
        // one that composes.
        QHash<char32_t, bool> composes;
        for (const Pair &pair : std::as_const(pairs)) {
            const QString composite = single(pair.composite);
            if (QChar::combiningClass(composite.normalized(QString::NormalizationForm_D).toUcs4().first()) != 0)
                composes.insert(pair.composite, false);
            else if (pair.composite <= 0xFFFF || QChar::decompositionTag(pair.first) == QChar::NoDecomposition)
                composes.insert(pair.composite, composite.normalized(QString::NormalizationForm_C) == composite);
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (const Pair &pair : std::as_const(pairs))
                if (!composes.contains(pair.composite) && composes.contains(pair.first)) {
                    composes.insert(pair.composite, composes.value(pair.first));
                    changed = true;
                }
        }
        for (const Pair &pair : std::as_const(pairs)) {
            if (composes.value(pair.composite))
                tables.composites.insert(pairKey(pair.first, pair.second), pair.composite);
            // Every pair, composing or not, so a split is never made where
            // one might join.
            const QList<uint> firstPoints = single(pair.first).normalized(QString::NormalizationForm_D).toUcs4();
            if (QChar::combiningClass(pair.second) == 0) {
                tables.joiningStarters.insert(pair.second);
                tables.joins.insert(pairKey(firstPoints.last(), pair.second));
            }
            if (pair.composite > 0xFFFF || pair.first > 0xFFFF || pair.second > 0xFFFF) {
                tables.supplementary.insert(firstPoints.first());
                if (pair.second > 0xFFFF)
                    tables.supplementary.insert(pair.second);
            }
        }
        for (const char32_t point : std::as_const(tables.supplementary))
            tables.lowestSupplementary = std::min(tables.lowestSupplementary, point);
        for (char32_t leading = 0x1100; leading <= 0x1112; ++leading)
            for (char32_t vowel = 0x1161; vowel <= 0x1175; ++vowel)
                tables.joins.insert(pairKey(leading, vowel));
        for (char32_t vowel = 0x1161; vowel <= 0x1175; ++vowel) {
            tables.joiningStarters.insert(vowel);
            for (char32_t trailing = 0x11A8; trailing <= 0x11C2; ++trailing)
                tables.joins.insert(pairKey(vowel, trailing));
        }
        for (char32_t trailing = 0x11A8; trailing <= 0x11C2; ++trailing)
            tables.joiningStarters.insert(trailing);
        for (const char32_t point : std::as_const(decomposable)) {
            const QString text = single(point);
            QString emitted = text;
            bool word = false;
            if (!isWordCharacter(point)) {
                const QString compatible = text.normalized(QString::NormalizationForm_KC);
                bool mark = false;
                QString kept;
                for (const uint part : compatible.toUcs4()) {
                    if (QChar::isMark(part)) {
                        mark = true;
                        continue;
                    }
                    word = word || isWordCharacter(part);
                    kept += single(part);
                }
                if (word || mark)
                    emitted = kept;
            }
            Form form = describe(emitted, tables.supplementary);
            form.decomposed = text.normalized(QString::NormalizationForm_KD);
            form.canonical = text.normalized(QString::NormalizationForm_D);
            if (emitted != text)
                form.replacement = emitted;
            form.padded = word;
            const QList<uint> points = emitted.toUcs4();
            form.startsWord = !points.isEmpty() && isWordCharacter(points.first());
            form.endsWord = !points.isEmpty() && isWordCharacter(points.last());
            tables.forms.insert(point, form);
        }
        return tables;
    }();
    return built;
}

char32_t composite(const Tables &tables, char32_t first, char32_t second) {
    if (isHangulLeading(first) && isHangulVowel(second))
        return 0xAC00 + ((first - 0x1100) * 21 + (second - 0x1161)) * 28;
    if (isHangulSyllable(first) && (first - 0xAC00) % 28 == 0 && isHangulTrailing(second))
        return first + (second - 0x11A7);
    return tables.composites.value(pairKey(first, second), 0);
}

// NFKC of a piece, or NFC when not `compatible`, worked out here rather
// than by Qt: its NFKD (or NFD) from the tables, each run of non-starters
// put in canonical order, and Unicode's canonical composition. Linear when
// no run is longer than maxNonStarters, as in matchingForm(); a longer run
// is sorted, which takes a little more.
QString compose(const Tables &tables, const QString &piece, bool compatible = true) {
    QList<char32_t> points;
    points.reserve(piece.size());
    for (qsizetype i = 0, width = 0; i < piece.size(); i += width) {
        const char32_t point = pointAt(piece, i, &width);
        const auto form = tables.forms.constFind(point);
        if (form == tables.forms.cend()) {
            points << point;
            continue;
        }
        // The piece holds a replacement already, in place of what it
        // replaces, so each code point here is decomposed as itself.
        for (const uint part : (compatible ? form->decomposed : form->canonical).toUcs4())
            points << part;
    }
    const auto byClass = [](char32_t a, char32_t b) { return QChar::combiningClass(a) < QChar::combiningClass(b); };
    for (qsizetype i = 0; i < points.size();) {
        if (QChar::combiningClass(points.at(i)) == 0) {
            ++i;
            continue;
        }
        qsizetype end = i;
        while (end < points.size() && QChar::combiningClass(points.at(end)) != 0)
            ++end;
        std::stable_sort(points.begin() + i, points.begin() + end, byClass);
        i = end;
    }
    QList<char32_t> composed;
    composed.reserve(points.size());
    qsizetype starter = -1;
    int lastClass = 0;
    for (const char32_t point : std::as_const(points)) {
        const int pointClass = QChar::combiningClass(point);
        // Blocked by anything between it and the starter but a non-starter
        // of a lower class.
        if (starter >= 0 && (composed.size() - 1 == starter || (lastClass != 0 && lastClass < pointClass))) {
            if (const char32_t joined = composite(tables, composed.at(starter), point)) {
                composed[starter] = joined;
                continue;
            }
        }
        if (pointClass == 0)
            starter = composed.size();
        lastClass = pointClass;
        composed << point;
    }
    return QString::fromUcs4(composed.constData(), composed.size());
}
}

QString matchingForm(QString text) {
    // NFKC rather than NFC, so a ligature, a full-width letter, or a
    // no-break space, which read as the plain letters and space, match them
    // too; a feed could otherwise write "proﬁt" to keep an article from a
    // rule for "profit". Case is left as it is: each comparison folds it, or
    // not, on its own.
    text = withoutInvisibles(std::move(text));
    // Nothing below U+00A0 has a decomposition or a combining class, or
    // joins a character before it.
    if (std::all_of(text.cbegin(), text.cend(), [](QChar c) { return c.unicode() < 0xA0; }))
        return text;
    const Tables &tables = normalizationTables();
    // Qt's QString::normalized() takes time that grows with the square of
    // what it changes (normalizeBatch), so the text is normalized in pieces,
    // each starting where NFKC of the whole is NFKC of the text before it
    // followed by NFKC of the text after: before a code point whose NFKD
    // starts with a starter that cannot compose with the code point before.
    // Decomposition is of one code point at a time. Canonical reordering
    // moves only non-starters, and never past a starter. And a starter
    // composes only with the starter right before it, as anything between
    // them blocks it (the Unicode Standard's D115), or with the composite
    // that starter ends, whose NFD ends with it; so one that is no
    // composite's second part, or none whose first part's NFD ends with the
    // code point before (Tables::joins), joins nothing before it, and
    // nothing after it can reach past it, as it stays a starter between
    // them. That is most starters: only a Hangul vowel or final after the
    // jamo before it, and the second part of a few composites (vowel signs
    // of Indic scripts, Tibetan subjoined letters, and the supplementary
    // ones), are kept with what comes before. Consecutive pieces are then
    // given to Qt together, up to normalizeBatch units of NFKD at a time.
    //
    // Qt 6's NFC skips a UTF-16 unit after each composition with a
    // supplementary character in it (U+11131 U+11127 to U+1112E), so the
    // character after it is left apart ("é" stays "e" and U+0301, and
    // Contains "été" is no longer found), composes no further (U+16D6A), or
    // is even doubled; and normalizing again does not always mend it. A
    // piece holding any character of such a composition is composed here
    // instead (compose()), with the canonical composition Unicode gives.
    //
    // Two more changes make this a form for matching only, not Unicode's
    // NFKC:
    //
    // - Past maxNonStarters non-starters in a row, which no language writes
    //   and only an attempt to stack marks without end does, the rest are
    //   dropped: a reader sees no word in them, and Qt's canonical
    //   reordering of a run takes time that grows with its square. UAX #15's
    //   Stream-Safe Text Format would part the run with U+034F there, an
    //   invisible character this drops. They are counted in NFKD, which
    //   the result has too, so reading it again drops nothing.
    // - A symbol, punctuation, or space whose NFKC holds a letter, a digit,
    //   an underscore, or a combining mark (isWordCharacter()) would glue
    //   them to the word beside it: "Acme™" would read "AcmeTM", "5㎏"
    //   "5kg", "crypto＿" "crypto_", and "´crypto" a space and a combining
    //   acute, which counts as a letter, before "crypto", so a Word rule for
    //   "acme", "5", or "crypto", or a search for "acme", would no longer
    //   find a word it did before. Such a character is read as its NFKC
    //   without the combining marks: "´crypto" as " crypto". When a letter,
    //   digit, or underscore is left, a space parts it from a word
    //   character right before or after it, a combining mark after it
    //   included, which would otherwise join its last letter, and nowhere
    //   else: "Acme™" as "Acme TM", "Acme ™ x" as "Acme TM x", "™" as "TM",
    //   "™™" as "TM TM". So a Word rule for "™" finds "Acme™", and a phrase
    //   written with the symbol or with its letters finds either. A pattern
    //   is read the same way, so Contains "Acme™" still finds "Acme™". The
    //   space is added only beside what this adds, which reading the result
    //   again never does, so the result is still its own form. A space
    //   separator is not changed by this: a no-break space is one plain
    //   space, as in NFKC, so "foo bar" still finds it.
    //
    // What is left alone shares its data.
    QString result, batch;
    qsizetype batchWeight = 0, pieceStart = 0, pieceWeight = 0;
    bool pieceSupplementary = false;
    const auto flush = [&] {
        if (!batch.isEmpty())
            result += batch.normalized(QString::NormalizationForm_KC);
        batch.truncate(0);
        batchWeight = 0;
    };
    const auto endPiece = [&] {
        if (pieceSupplementary || pieceWeight > maxQtPiece) {
            const QString piece = batch.sliced(pieceStart);
            batch.truncate(pieceStart);
            flush();
            result += compose(tables, piece);
        } else {
            batchWeight += pieceWeight;
            if (batchWeight >= normalizeBatch)
                flush();
        }
        pieceStart = batch.size();
        pieceWeight = 0;
        pieceSupplementary = false;
    };
    result.reserve(text.size());
    char32_t last = 0;
    bool started = false;
    int nonStarters = 0;
    // Whether what was last added ends with a word character, and whether
    // it is a symbol that a word character after it would join.
    bool wordBefore = false, symbolBefore = false;
    for (qsizetype i = 0, width = 0; i < text.size(); i += width) {
        const char32_t point = pointAt(text, i, &width);
        Form plain;
        const Form *form = &plain;
        if (const auto found = tables.forms.constFind(point); found != tables.forms.cend()) {
            form = &found.value();
        } else {
            const bool nonStarter = QChar::combiningClass(point) != 0;
            plain.first = plain.last = point;
            plain.leading = plain.trailing = nonStarter ? 1 : 0;
            plain.nonStartersOnly = nonStarter;
            plain.supplementary = point >= tables.lowestSupplementary && tables.supplementary.contains(point);
            plain.weight = width;
            plain.startsWord = plain.endsWord = isWordCharacter(point);
        }
        if (form->weight == 0)
            continue;
        // A space parts a symbol from a word character on either side of it,
        // a combining mark after it included, and starts a new run of
        // non-starters. It is a starter that joins nothing, so a piece can
        // end before it.
        const bool space = (symbolBefore && form->startsWord) || (form->padded && wordBefore);
        if (form->leading > 0 && (space ? 0 : nonStarters) + form->leading > maxNonStarters)
            continue;
        if (space) {
            endPiece();
            batch += QLatin1Char(' ');
            ++pieceWeight;
            last = U' ';
            nonStarters = 0;
        }
        nonStarters = form->nonStartersOnly ? nonStarters + form->leading : form->trailing;
        if (started && form->leading == 0
            && !(tables.joiningStarters.contains(form->first) && tables.joins.contains(pairKey(last, form->first))))
            endPiece();
        if (form->replacement.isNull())
            batch.append(text.constData() + i, width);
        else
            batch += form->replacement;
        pieceWeight += form->weight;
        pieceSupplementary = pieceSupplementary || form->supplementary;
        last = form->last;
        started = true;
        wordBefore = form->endsWord;
        symbolBefore = form->padded;
    }
    endPiece();
    flush();
    if (result == text)
        return text;
    return result;
}

QString canonicalComposition(const QString &text) {
    // Nothing below U+00A0 has a decomposition or joins a character before
    // it.
    if (std::all_of(text.cbegin(), text.cend(), [](QChar c) { return c.unicode() < 0xA0; }))
        return text;
    const QString composed = compose(normalizationTables(), text, false);
    return composed == text ? text : composed;
}

QString matchingPattern(const QString &pattern) {
    const auto blank = [](const QString &text) {
        return std::all_of(text.cbegin(), text.cend(), [](QChar c) { return c.isSpace(); });
    };
    const QString form = matchingForm(pattern);
    if (blank(form) && !blank(withoutInvisibles(pattern)))
        return {};
    return form;
}

QString wellFormed(const QString &text) {
    QString result;
    const qsizetype size = text.size();
    for (qsizetype i = 0; i < size; ++i) {
        const QChar c = text.at(i);
        if (c.isHighSurrogate() && i + 1 < size && text.at(i + 1).isLowSurrogate()) {
            ++i;
            continue;
        }
        if (!c.isSurrogate())
            continue;
        // Copied only for the rare text that needs it.
        if (result.isNull())
            result = text;
        result[i] = QChar(QChar::ReplacementCharacter);
    }
    return result.isNull() ? text : result;
}

namespace {
// The first character of `text` that matchingForm() writes otherwise, for
// the user to find: a character it changes alone, or one it composes or
// reorders with those before it, shown from the starter before it. It
// is shown as written, with its code points, as some are hard to tell from
// others ("ﬁ" and "fi", a full-width letter, "µ" and "μ") or invisible
// apart (a combining accent); a space, of which there are many widths, by
// its code points alone. `instead` gets what to type in its place, its
// matchingForm() without the spaces around it, as it is, or by its code
// points alone when it is a space.
QString firstChanged(const QString &text, QString *instead) {
    const auto show = [](const QString &shown, bool codesToo) {
        QStringList codes;
        bool spaces = true;
        for (const uint part : shown.toUcs4()) {
            const QString hex = QString::number(part, 16).toUpper();
            codes << QStringLiteral("U+") + hex.rightJustified(4, QLatin1Char('0'));
            spaces = spaces && QChar::isSpace(part);
        }
        const QString code = codes.join(QLatin1Char(' '));
        if (spaces)
            return code;
        return codesToo ? QStringLiteral("%1 (%2)").arg(shown, code) : shown;
    };
    qsizetype starter = 0;
    for (qsizetype i = 0, width = 0; i < text.size(); i += width) {
        const char32_t point = pointAt(text, i, &width);
        const qsizetype before = starter;
        if (QChar::combiningClass(point) == 0)
            starter = i;
        const QString prefix = text.left(i + width);
        if (matchingForm(prefix) == prefix)
            continue;
        const QString alone = text.mid(i, width);
        const QString shown = matchingForm(alone) != alone ? alone : text.mid(before, i + width - before);
        if (instead) {
            const QString form = matchingForm(shown), trimmed = form.trimmed();
            *instead = show(trimmed.isEmpty() ? form : trimmed, false);
        }
        return show(shown, true);
    }
    return {};
}
}

Problem check(Type type, const QString &pattern, QString *detail, QString *instead) {
    // A rule of invisible characters only would be skipped (Rules), and a
    // regular expression with one, matched against text without any, would
    // miss what it was written for, so neither is written; saved ones stay
    // as they are (checkSaved()). An invisible character anywhere in a
    // regular expression is refused, even one made optional: the text never
    // holds one, so at best it is a character the pattern does without. Only
    // a character written as itself is refused. One written as an escape
    // (\x{200B}, or a range such as [\x{2060}-\x{206F}]) is accepted, though
    // the invisible characters it names can never match either: whether an
    // escape asks for an invisible character, or only allows one among
    // others the user meant, cannot be told without evaluating the pattern.
    //
    // The text is matched in NFKC too (matchingForm()), so a regular
    // expression with a character NFKC changes (a ligature, a superscript, a
    // full-width letter, a letter and a combining accent NFKC joins) can
    // never match that character as written, and is refused after any
    // invisible one, which is the likelier mistake. The pattern is not
    // normalized for the user instead, as NFKC changes its syntax too (a
    // full-width "（" becomes a group's "("). Only what NFKC changes in the
    // pattern as a whole is refused: an escape (\x{FB01}), or a combining
    // accent the pattern parts from its letter ("[e]" and then U+0301), is
    // accepted for the same reason as an escaped invisible character.
    const Problem saved = checkSaved(type, pattern, detail);
    if (saved != Problem::None)
        return saved;
    if (type != Type::Regex)
        return matchingPattern(pattern).isEmpty() ? Problem::Empty : Problem::None;
    // Lengths are compared only here, before NFKC, which can change them:
    // withoutInvisibles() keeps the length of a pattern without any, a lone
    // surrogate it makes U+FFFD included.
    const QString visible = withoutInvisibles(pattern);
    if (visible.size() != pattern.size())
        return Problem::Invisible;
    if (matchingForm(visible) == visible)
        return Problem::None;
    const QString shown = firstChanged(visible, instead);
    if (detail)
        *detail = shown;
    return Problem::NotNormalized;
}

Problem checkSaved(Type type, const QString &pattern, QString *detail) {
    if (pattern.isEmpty())
        return Problem::Empty;
    if (pattern.size() > maxPatternLength)
        return Problem::TooLong;
    if (type != Type::Regex)
        return Problem::None;
    // Folding case makes a larger program, so a pattern is checked both
    // ways: one that compiles only minding case would never match without.
    // The web app's heuristic against nested repeats is not applied: RE2
    // matches those in linear time too, and the rules never leave this
    // machine, so it would only refuse patterns that work.
    const std::string source = utf8(pattern);
    for (const bool caseSensitive : {true, false}) {
        const auto expression = compile(source, caseSensitive);
        if (expression->ok())
            continue;
        if (unsupported(*expression))
            return Problem::Unsupported;
        if (detail)
            *detail = expression->error_code() == re2::RE2::ErrorPatternTooLarge
                          ? QStringLiteral("it is too large to match quickly")
                          : QString::fromStdString(expression->error());
        return Problem::Invalid;
    }
    return Problem::None;
}

QString targetName(Target target) {
    switch (target) {
    case Target::Title: return QStringLiteral("title");
    case Target::Content: return QStringLiteral("content");
    case Target::Author: return QStringLiteral("author");
    case Target::Any: break;
    }
    return QStringLiteral("any");
}

QString typeName(Type type) {
    switch (type) {
    case Type::Word: return QStringLiteral("word");
    case Type::Regex: return QStringLiteral("regex");
    case Type::Contains: break;
    }
    return QStringLiteral("contains");
}

QString actionName(Action action) {
    switch (action) {
    case Action::Highlight: return QStringLiteral("highlight");
    case Action::MarkRead: return QStringLiteral("mark-read");
    case Action::Hide: break;
    }
    return QStringLiteral("hide");
}

std::optional<Target> targetFrom(const QString &name) {
    return fromName<Target>(name, {{"title", Target::Title},
                                   {"content", Target::Content},
                                   {"author", Target::Author},
                                   {"any", Target::Any}});
}

std::optional<Type> typeFrom(const QString &name) {
    return fromName<Type>(name, {{"contains", Type::Contains}, {"word", Type::Word}, {"regex", Type::Regex}});
}

std::optional<Action> actionFrom(const QString &name) {
    return fromName<Action>(name,
                            {{"hide", Action::Hide}, {"highlight", Action::Highlight}, {"mark-read", Action::MarkRead}});
}

QJsonObject toJson(const Rule &rule, int order) {
    return {{"id", rule.id},
            {"enabled", rule.enabled},
            {"order", order},
            {"target", targetName(rule.target)},
            {"type", typeName(rule.type)},
            {"pattern", rule.pattern},
            {"caseSensitive", rule.caseSensitive},
            {"action", actionName(rule.action)}};
}

std::optional<Rule> fromJson(const QJsonObject &object, QString *problem) {
    const auto refuse = [problem](const QString &why) {
        if (problem)
            *problem = why;
        return std::nullopt;
    };
    Rule rule;
    rule.pattern = object.value("pattern").toString();
    const auto target = targetFrom(object.value("target").toString());
    const auto type = typeFrom(object.value("type").toString());
    const auto action = actionFrom(object.value("action").toString());
    if (!target)
        return refuse(QStringLiteral("unknown target"));
    if (!type)
        return refuse(QStringLiteral("unknown match type"));
    if (!action)
        return refuse(QStringLiteral("unknown action"));
    // A pattern saved before check() refused invisible characters, or
    // characters NFKC changes, in it is loaded as it was written, rather
    // than dropped (checkSaved()); a new one is held to check() where the
    // user writes it.
    switch (checkSaved(*type, rule.pattern)) {
    case Problem::None: break;
    case Problem::Empty: return refuse(QStringLiteral("no pattern"));
    case Problem::TooLong: return refuse(QStringLiteral("a pattern longer than %1 characters").arg(maxPatternLength));
    case Problem::Invalid:
    case Problem::Unsupported:
    case Problem::Invisible:
    case Problem::NotNormalized: return refuse(QStringLiteral("a regular expression that cannot be used"));
    }
    // Absent, each has its default; anything but true or false could be
    // read as a broader rule than the one written.
    const QJsonValue enabled = object.value("enabled"), caseSensitive = object.value("caseSensitive");
    if (!enabled.isUndefined() && !enabled.isBool())
        return refuse(QStringLiteral("\"enabled\" is not true or false"));
    if (!caseSensitive.isUndefined() && !caseSensitive.isBool())
        return refuse(QStringLiteral("\"caseSensitive\" is not true or false"));
    rule.id = object.value("id").toString();
    if (rule.id.isEmpty() || rule.id.size() > 64)
        rule.id = newId();
    rule.enabled = enabled.toBool(true);
    rule.target = *target;
    rule.type = *type;
    rule.caseSensitive = caseSensitive.toBool(false);
    rule.action = *action;
    return rule;
}

QString newId() {
    return QStringLiteral("%1-%2")
        .arg(QDateTime::currentMSecsSinceEpoch())
        .arg(QRandomGenerator::global()->generate64(), 0, 36);
}

QString flagsKey(const QList<Rule> &rules) {
    QJsonArray key;
    for (const Rule &rule : rules)
        if (rule.enabled)
            key << QJsonObject{{"target", targetName(rule.target)},
                               {"type", typeName(rule.type)},
                               {"pattern", rule.pattern},
                               {"caseSensitive", rule.caseSensitive},
                               {"action", actionName(rule.action)}};
    return QString::fromUtf8(QJsonDocument(key).toJson(QJsonDocument::Compact));
}

Rules::Rules(const QList<Rule> &rules) {
    for (const Rule &rule : rules) {
        if (!rule.enabled || checkSaved(rule.type, rule.pattern) != Problem::None)
            continue;
        Compiled compiled{rule, {}};
        // The pattern reads as the text does, with any lone surrogate in it
        // replaced, so that it can still match what it was written for.
        compiled.rule.pattern = wellFormed(rule.pattern);
        // A word or phrase is read in its matchingForm() as the text is, so
        // one written "cryp&shy;to" matches "crypto", and one written "ﬁ"
        // matches "fi". One of invisible characters only, or of symbols read
        // as spaces only, is no text to look for (matchingPattern()), and
        // would otherwise match every article, or every one with a space. A
        // regular expression is left as written: dropping a character from
        // it, or normalizing it, can change what the rest means (the "+"
        // after it, a class or an escape it is in, a full-width bracket made
        // a plain one), so it is matched as the user wrote it, against text
        // in matchingForm().
        if (rule.type != Type::Regex) {
            compiled.rule.pattern = matchingPattern(compiled.rule.pattern);
            if (compiled.rule.pattern.isEmpty())
                continue;
        }
        if (rule.type == Type::Regex)
            compiled.expression = compile(utf8(compiled.rule.pattern), rule.caseSensitive);
        if (compiled.expression && !compiled.expression->ok())
            continue;
        m_needsContent = m_needsContent || rule.target == Target::Content || rule.target == Target::Any;
        m_rules << compiled;
    }
}

Outcome Rules::evaluate(const QString &title, const QString &content, const QString &author) const {
    return evaluateLazily(title, [&content] { return content; }, author);
}

Outcome Rules::evaluateLazily(const QString &title, const std::function<QString()> &content,
                              const QString &author) const {
    Outcome outcome;
    Subject titleSubject([&title] { return title; });
    Subject contentSubject(content);
    Subject authorSubject([&author] { return author; });
    const auto matches = [](const Compiled &compiled, Subject &subject) {
        const Rule &rule = compiled.rule;
        const Qt::CaseSensitivity sensitivity = rule.caseSensitive ? Qt::CaseSensitive : Qt::CaseInsensitive;
        switch (rule.type) {
        case Type::Contains: return subject.text().contains(rule.pattern, sensitivity);
        case Type::Word: return containsWord(subject.text(), rule.pattern, sensitivity);
        case Type::Regex: return re2::RE2::PartialMatch(subject.bytes(), *compiled.expression);
        }
        return false;
    };
    for (const Compiled &compiled : m_rules) {
        bool matched = false;
        switch (compiled.rule.target) {
        case Target::Title: matched = matches(compiled, titleSubject); break;
        case Target::Content: matched = matches(compiled, contentSubject); break;
        case Target::Author: matched = matches(compiled, authorSubject); break;
        // Each field on its own, as the web app reads them joined by spaces:
        // the same but for a match that would span two fields, and for ^ and
        // $, which here hold at the start and end of each one.
        case Target::Any:
            matched = matches(compiled, titleSubject) || matches(compiled, authorSubject)
                      || matches(compiled, contentSubject);
            break;
        }
        if (!matched)
            continue;
        switch (compiled.rule.action) {
        case Action::Hide: return Outcome{true, false, false};
        case Action::MarkRead: outcome.markRead = true; break;
        case Action::Highlight: outcome.highlight = true; break;
        }
    }
    return outcome;
}
}

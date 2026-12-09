#include "store.h"

#include <QDeadlineTimer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSet>
#include <QSqlDriver>
#include <QSqlError>
#include <QSqlQuery>
#include <QSqlRecord>
#include <QThread>
#include <QTimeZone>
#include <QUrl>
#include <QUrlQuery>
#include <QVariant>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <tuple>
#include <utility>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "feedparser.h"
#include "markdown.h"
#include "nostrevent.h"
#include "opml.h"
#include "paths.h"
#include "sanitizer.h"
#include "sync.h"

// Qt binds a QString with sqlite3_bind_text16, and SQLite takes a U+FEFF or
// U+FFFE at the start of such text for a byte-order mark: it drops a U+FEFF,
// and reads everything after a U+FFFE byte-swapped, stored as gibberish no
// search finds. Text starting with either is bound behind one more U+FEFF in
// this machine's byte order, which SQLite drops, so it is stored exactly as
// it came from a feed, a relay, a file or the user. SQLite's UTF-16 reader
// also joins a lone surrogate with the code unit after it, swallowing a
// letter and making "\uD800x" and "\uDC00x" the same guid, so each one is
// bound as U+FFFD, as KeywordFilter::wellFormed() gives it to the rules;
// that comes first, so the mark is looked for in the text as bound. Every
// query of the store is a StoreQuery, so no bind can miss either.
class StoreQuery : public QSqlQuery {
public:
    using QSqlQuery::QSqlQuery;

    void addBindValue(const QVariant &value, QSql::ParamType type = QSql::In) {
        QSqlQuery::addBindValue(bindable(value), type);
    }
    void bindValue(int position, const QVariant &value, QSql::ParamType type = QSql::In) {
        QSqlQuery::bindValue(position, bindable(value), type);
    }
    void bindValue(const QString &placeholder, const QVariant &value, QSql::ParamType type = QSql::In) {
        QSqlQuery::bindValue(placeholder, bindable(value), type);
    }

private:
    static QVariant bindable(const QVariant &value) {
        if (value.typeId() != QMetaType::QString)
            return value;
        const QString original = value.toString();
        // Shares the original's data unless a surrogate was replaced; if
        // none was, the value goes on as it came, so a NULL stays NULL.
        const QString text = KeywordFilter::wellFormed(original);
        const bool startsWithMark =
            !text.isEmpty() && (text.front() == QChar::ByteOrderMark || text.front() == QChar::ByteOrderSwapped);
        if (startsWithMark)
            return QString(QChar::ByteOrderMark) + text;
        return text.constData() == original.constData() ? value : QVariant(text);
    }
};

namespace {
// Each entry moves the schema up one version (PRAGMA user_version), inside a
// transaction. Append new ones; never edit a shipped one. Feed and item ids
// are AUTOINCREMENT so a deleted row's id never comes back: the headless
// commands act on ids a user read from an earlier listing.
const QList<QStringList> migrations = {
    {
        "CREATE TABLE categories ("
        " id INTEGER PRIMARY KEY,"
        " name TEXT NOT NULL UNIQUE)",
        "CREATE TABLE feeds ("
        " id INTEGER PRIMARY KEY AUTOINCREMENT,"
        " url TEXT NOT NULL,"
        " url_key TEXT NOT NULL UNIQUE,"
        " title TEXT NOT NULL DEFAULT '',"
        " site_url TEXT,"
        " description TEXT,"
        " category_id INTEGER REFERENCES categories(id) ON DELETE SET NULL,"
        " etag TEXT,"
        " last_modified TEXT,"
        " last_fetched_at INTEGER,"
        " last_error TEXT,"
        " created_at INTEGER NOT NULL)",
        "CREATE TABLE items ("
        " id INTEGER PRIMARY KEY AUTOINCREMENT,"
        " feed_id INTEGER NOT NULL REFERENCES feeds(id) ON DELETE CASCADE,"
        " guid TEXT NOT NULL,"
        " title TEXT NOT NULL DEFAULT '',"
        " url TEXT,"
        " author TEXT,"
        " summary TEXT,"
        " content TEXT,"
        " published_at INTEGER,"
        " created_at INTEGER NOT NULL,"
        " is_read INTEGER NOT NULL DEFAULT 0,"
        " is_starred INTEGER NOT NULL DEFAULT 0,"
        " UNIQUE(feed_id, guid))",
        "CREATE INDEX items_by_date ON items(COALESCE(published_at, created_at) DESC, id DESC)",
        "CREATE INDEX items_by_feed_unread ON items(feed_id, is_read)",
        "CREATE INDEX items_starred ON items(is_starred) WHERE is_starred = 1",
        "CREATE INDEX feeds_by_category ON feeds(category_id)",
    },
    {
        // Nostr long-form articles are replaceable: one address, many
        // versions, of which the latest (by revision) is kept.
        "ALTER TABLE items ADD COLUMN address TEXT",
        "ALTER TABLE items ADD COLUMN revision INTEGER",
        "CREATE INDEX items_by_address ON items(feed_id, address) WHERE address IS NOT NULL",
        // A Nostr author's relay hints (a JSON array), the created_at and id
        // of the profile the feed's details came from (the id breaks a tie
        // between two from the same second), the title that profile gave the
        // feed (which a newer profile may replace, where a title from OPML
        // stays), and when every relay last answered a refresh.
        "ALTER TABLE feeds ADD COLUMN relay_hints TEXT",
        "ALTER TABLE feeds ADD COLUMN profile_revision INTEGER",
        "ALTER TABLE feeds ADD COLUMN profile_event_id TEXT",
        "ALTER TABLE feeds ADD COLUMN profile_title TEXT",
        "ALTER TABLE feeds ADD COLUMN complete_at INTEGER",
    },
    {
        // A Nostr video's (NIP-71) media and thumbnail URLs, and its length
        // in seconds.
        "ALTER TABLE items ADD COLUMN media_url TEXT",
        "ALTER TABLE items ADD COLUMN thumbnail_url TEXT",
        "ALTER TABLE items ADD COLUMN duration REAL",
        // Nostr feeds were asked only for long-form articles before, so the
        // first refresh after this one asks for everything again, or the
        // videos older than the last complete refresh would never come.
        "UPDATE feeds SET complete_at = NULL WHERE url LIKE 'npub1%'",
    },
    {
        // Whether a Nostr author's last saved refresh missed something, so
        // the window can say so. complete_at cannot tell: it keeps the time
        // of the last complete refresh, however many incomplete ones came
        // after it.
        "ALTER TABLE feeds ADD COLUMN incomplete INTEGER NOT NULL DEFAULT 0",
    },
    {
        // The npub whose sync events are pulled (a public key only, as
        // Readstr never signs), its nprofile's relay hints, and when a pull
        // last succeeded. One row at most.
        "CREATE TABLE sync_account ("
        " id INTEGER PRIMARY KEY CHECK (id = 1),"
        " npub TEXT NOT NULL,"
        " pubkey TEXT NOT NULL,"
        " relay_hints TEXT,"
        " synced_at INTEGER)",
        // The created_at and id of the last event applied per d tag, so an
        // older or repeated one is never applied again, as the web app keeps
        // it. The id breaks a tie in created_at the way NIP-01 does.
        "CREATE TABLE sync_applied ("
        " d_tag TEXT PRIMARY KEY,"
        " created_at INTEGER NOT NULL,"
        " event_id TEXT NOT NULL)",
        // The read GUIDs of the last kind 30405 event applied (when the web
        // app publishes one; it does not yet), so articles that arrive later
        // are marked read too.
        "CREATE TABLE sync_read (guid TEXT PRIMARY KEY) WITHOUT ROWID",
        // Read GUIDs are matched across feeds, as the web app keys them.
        "CREATE INDEX items_by_guid ON items(guid)",
        // Saved views from kind 30406, in order: the view as the web app
        // publishes it (without keywords.exclude) as JSON, and the mute words
        // (a JSON array), which are local only and never come from a relay.
        "CREATE TABLE saved_views ("
        " id TEXT PRIMARY KEY,"
        " position INTEGER NOT NULL,"
        " view TEXT NOT NULL,"
        " exclude TEXT)",
    },
    {
        // When an article was last marked read here, so the read status
        // published lists the newest reads first, as the web app does.
        "ALTER TABLE items ADD COLUMN read_at INTEGER",
        // Whether this machine publishes its read articles (kind 30405),
        // which is public; off until asked for, as on the web.
        "ALTER TABLE sync_account ADD COLUMN publish_reads INTEGER NOT NULL DEFAULT 0",
        // The content of the newest event per d tag the relays are known to
        // hold, pulled and applied or published here, which a publish builds
        // on so it keeps what only another device knows, and when it was
        // stored here, so a feed subscribed here after a list marking it
        // deleted came can be told from one that list deleted.
        "CREATE TABLE sync_remote ("
        " d_tag TEXT PRIMARY KEY,"
        " event_id TEXT NOT NULL,"
        " content TEXT NOT NULL,"
        " stored_at INTEGER NOT NULL DEFAULT 0)",
        // Whether "Publish now" confirmed the account, which automatic
        // publishing waits for, and the kinds (a bit mask) changed here and
        // not published yet, so they survive a restart. A new account starts
        // with neither, as clearSyncState() deletes the row; one from before
        // publishing starts unconfirmed too.
        "ALTER TABLE sync_account ADD COLUMN publish_confirmed INTEGER NOT NULL DEFAULT 0",
        "ALTER TABLE sync_account ADD COLUMN publish_pending INTEGER NOT NULL DEFAULT 0",
    },
    {
        // Full-text search over each item's title, author, and body: its
        // summary and the plain text of its content, as the reader shows it
        // (searchBody()), so no tag, attribute, or link address it hides
        // matches. SQL cannot strip HTML, so an external-content table,
        // which triggers keep from the item's own columns, would index the
        // markup; and a stored plain-text column would hold every article's
        // text twice.
        // So the index is contentless (it keeps only the index, rowid being
        // the item's id) and saveItems() writes it, in the same transaction
        // as the item, whenever the text changes. A deleted item leaves it
        // by this trigger, which a feed's cascade fires as well, whatever
        // deletes it. Contentless deletes need SQLite 3.43; Store::open()
        // checks first. The tokenizer folds case and diacritics (creme
        // finds crème). The last word of a search is a prefix, and each
        // keystroke searches, so prefixes of two and three characters have
        // an index of their own; it is set here because a contentless table
        // cannot be rebuilt with one later. migrate() fills it from the
        // existing items.
        "CREATE VIRTUAL TABLE items_fts USING fts5(title, author, body, content='', contentless_delete=1,"
        " prefix='2 3', tokenize='unicode61 remove_diacritics 2')",
        "CREATE TRIGGER items_fts_delete AFTER DELETE ON items BEGIN"
        " DELETE FROM items_fts WHERE rowid = old.id; END",
    },
    {
        // Keyword filter rules, in order, each as the JSON object the web
        // app keeps in localStorage (KeywordFilter::toJson()), so a rule is
        // checked as it is read, as there. They stay in this file: no sync
        // event carries them. Here rather than in settings.json, whose 64 KiB
        // cap 200 rules of 200 characters can pass, and so that the headless
        // refresh applies them too.
        "CREATE TABLE filter_rules (position INTEGER PRIMARY KEY, rule TEXT NOT NULL)",
        // What the rules make of each item (KeywordFilter::Outcome::flags()),
        // worked out as it is saved and again for every item when the rules
        // change, so lists and unread counts leave hidden items out in SQL
        // rather than running every rule over the library on each reload.
        "ALTER TABLE items ADD COLUMN filter_flags INTEGER NOT NULL DEFAULT 0",
        // The rules every item's flags were last worked out for
        // (KeywordFilter::flagsKey()), or NULL while a pass over the library
        // is under way, so a change that alters no flag is not applied
        // again, and a pass cut short is finished later. No rules hide
        // anything at first.
        "CREATE TABLE filter_state (id INTEGER PRIMARY KEY CHECK (id = 1), applied TEXT)",
        "INSERT INTO filter_state (id, applied) VALUES (1, '[]')",
    },
    {
        // How many times the rules were saved, so a pass over the library
        // that another save came after writes nothing more, even when that
        // save put back the very rules the pass started with.
        "ALTER TABLE filter_state ADD COLUMN saves INTEGER NOT NULL DEFAULT 0",
    },
    {
        // What the last subscription list applied (kind 30404) says of each
        // feed's tags, a JSON array or NULL for none, and of each category's
        // color and icon, checked before they are written. A column of the
        // feed rather than a table of its own, so a feed unsubscribed and
        // put back by undo (removeFeed()'s snapshot) keeps its tags.
        "ALTER TABLE feeds ADD COLUMN tags TEXT",
        "ALTER TABLE categories ADD COLUMN color TEXT",
        "ALTER TABLE categories ADD COLUMN icon TEXT",
    },
    {
        // The pubkey of the account the saved views were pulled or edited
        // under, kept when syncing stops, so a later account never takes
        // them over unasked (setSyncAccount()). A library with an account
        // set already has its views from that one. With it, how many times
        // the saved views were edited here (SyncAccount::viewsEdits), so a
        // publish built before the last edit never marks that edit as
        // published. It is kept here rather than with the account, whose
        // row stopping syncing deletes, so the count never starts again at
        // 0 and a publish built in an earlier session never matches an edit
        // of a later one.
        "CREATE TABLE saved_views_owner (id INTEGER PRIMARY KEY CHECK (id = 1), pubkey TEXT NOT NULL,"
        " views_edits INTEGER NOT NULL DEFAULT 0)",
        "INSERT INTO saved_views_owner (id, pubkey) SELECT 1, pubkey FROM sync_account WHERE id = 1",
    },
    {
        // The pubkey of the account the feeds' tags and the categories'
        // colors and icons were pulled or changed under, empty for none
        // yet, kept when syncing stops as saved_views_owner is, so that
        // signing in again with that account keeps them and another one
        // starts afresh (setSyncAccount()). A library with no account set
        // has its tags from the last one, which saved_views_owner names when
        // it has a row; with none, the owner is not known, and the next
        // account starts without them. With it, how many times the
        // categories or tags were changed here (SyncAccount::
        // subscriptionsEdits), counted for the library, so the number never
        // repeats when syncing stops and starts again. Each change marks the
        // feeds and categories it changed with its number, which a publish
        // that carried them clears (PendingEdits): tags_edit for a feed's
        // tags, category_edit for the category it is in, each apart so a
        // pull still brings the other, and style_edit for a category's
        // color, icon, and being.
        "CREATE TABLE subscriptions_owner (id INTEGER PRIMARY KEY CHECK (id = 1), pubkey TEXT NOT NULL,"
        " edits INTEGER NOT NULL DEFAULT 0)",
        "INSERT INTO subscriptions_owner (id, pubkey) VALUES (1, COALESCE((SELECT pubkey FROM sync_account"
        " WHERE id = 1), (SELECT pubkey FROM saved_views_owner WHERE id = 1), ''))",
        "ALTER TABLE feeds ADD COLUMN tags_edit INTEGER",
        "ALTER TABLE feeds ADD COLUMN category_edit INTEGER",
        "ALTER TABLE categories ADD COLUMN style_edit INTEGER",
    },
    {
        // How many times another account took the tags and styles over
        // (setSyncAccount()), so that an undo kept from before can tell an
        // owner that signed in again after another one from one that never
        // stopped owning them: the other's sign-in wiped and took them, so
        // what the undo kept is no longer what the library holds.
        "ALTER TABLE subscriptions_owner ADD COLUMN generation INTEGER NOT NULL DEFAULT 0",
    },
    {
        // No change to the schema: migrate() indexes every article again
        // (reindexesSearch()), so one indexed before soft hyphens and
        // Latin-1 entities were read as the reader shows them is found.
    },
    {
        // No change to the schema: migrate() decodes the Latin-1 entities
        // stored titles, summaries, and authors kept as written
        // (decodeStoredLatin1Entities()), then indexes every article again.
    },
    {
        // No change to the schema. migrate() once worked out again here the
        // filter flags of the articles whose matching ignoring soft hyphens
        // can change; the next migration does that for every article now.
    },
    {
        // No change to the schema: migrate() indexes every article again, so
        // a word parted by an invisible character is found whole. It once
        // worked out again here the filter flags of the articles whose
        // matching ignoring every invisible character, not only soft
        // hyphens, can change; the next migration does that now.
    },
    {
        // No change to the schema: migrate() works out again the filter
        // flags of every article, now that the rules read text in NFKC
        // (KeywordFilter::matchingForm()) as well as without its invisible
        // characters (refilterEveryItem()), and indexes every article again.
    },
    {
        // migrate() makes again the summaries made from content whose
        // references from &#128; to &#159; now read as Windows-1252
        // (redecodeWindows1252Summaries()), works out again the filter flags
        // of every article, and indexes every article again. The highest
        // article id here now is kept, so saveItems() gives a key read now
        // only to an article an older readstr keyed (windows1252LegacyKeys()),
        // never to one this readstr added under a key that happens to be
        // such a guess. A library made at this version keeps 0. Each row
        // given a key so is listed in windows1252_rekeyed, and not given
        // another: a guess made from a later article's text can be the key
        // it now has ("Bulletin—" read as "Bulletin"), and that article
        // would take its place. An id stays listed when its row is deleted:
        // no other row is given it (AUTOINCREMENT), and restoreFeed() puts
        // the same row back under it. The tables are made only if missing
        // and the row replaced, so a library whose version was set back
        // runs this again without failing.
        "CREATE TABLE IF NOT EXISTS windows1252_rekey (id INTEGER PRIMARY KEY CHECK (id = 1),"
        " last_item INTEGER NOT NULL)",
        "INSERT OR REPLACE INTO windows1252_rekey (id, last_item) SELECT 1, COALESCE(MAX(id), 0) FROM items",
        "CREATE TABLE IF NOT EXISTS windows1252_rekeyed (id INTEGER PRIMARY KEY)",
    },
};

// Whether any feed or category is marked as changed here and not published
// (PendingEdits).
#define ANY_PENDING_EDIT                                                                                        \
    "(EXISTS (SELECT 1 FROM feeds WHERE tags_edit IS NOT NULL OR category_edit IS NOT NULL)"                    \
    " OR EXISTS (SELECT 1 FROM categories WHERE style_edit IS NOT NULL))"

// The condition that leaves out an item a filter rule hides.
#define NOT_HIDDEN(alias) "(" alias "filter_flags & 1) = 0"
static_assert(KeywordFilter::Outcome::Hidden == 1, "NOT_HIDDEN tests the Hidden bit");

// The migration that creates items_fts, after which migrate() indexes the
// items already there.
constexpr int searchIndexVersion = 7;

// The migration after which migrate() indexes every article again, as an
// article indexed earlier holds words the reader does not show: soft hyphens
// parted a word ("co" "operate" for co&shy;operate), and HTML 4's Latin-1
// entities in its content stayed as their names ("caf" "eacute") rather than
// the letter. Only the content is decoded again here; the title, summary, and
// author are decoded by the next migration.
constexpr int searchSoftHyphenReindexVersion = 14;

// The migration after which migrate() decodes the Latin-1 entities that
// titles, summaries, and authors stored earlier kept as written
// (Store::decodeStoredLatin1Entities()), and indexes every article again, so
// the words it decoded are found.
constexpr int latin1EntityRedecodeVersion = 15;

// The migration after which migrate() worked out again the filter flags
// that were worked out while the rules still read soft hyphens. Migration
// 18 does it now, for them and everything else the rules read differently.
constexpr int filterSoftHyphenVersion = 16;

// The migration after which migrate() indexes every article again, as one
// indexed earlier was parted at each invisible character ("cry" "pto" for
// cry&#8203;pto). It also worked out again the filter flags that were worked
// out while the rules still read invisible characters, soft hyphens among
// them; migration 18 does that now.
constexpr int filterInvisibleVersion = 17;

// The migration after which migrate() works out again the filter flags of
// every article, which were worked out while the rules read text as a feed
// wrote it, rather than in NFKC and without its invisible characters
// (Store::refilterEveryItem()), and indexes every article again, as one
// indexed earlier holds "proﬁt" and "ｃｒｙｐｔｏ" as written, where a query,
// read in NFKC now, looks for "profit" and "crypto".
constexpr int filterNormalizedVersion = 18;

// The migration after which migrate() makes again each summary an older
// readstr made from an article's content while it read the references from
// &#128; to &#159; as control characters, and so as spaces ("don t" for
// "don&#146;t"), where they now read as Windows-1252 ("don’t")
// (Store::redecodeWindows1252Summaries()). It also works out again the
// filter flags of every article, and indexes every article again, as the
// rules and the index read its content as the reader now shows it.
constexpr int windows1252ReferenceVersion = 19;

// Whether migrate() indexes every article after the migration to `version`.
// The index is filled with INSERT OR REPLACE, so filling it again over what
// it holds leaves one row per article.
bool reindexesSearch(int version) {
    return version == searchIndexVersion || version == searchSoftHyphenReindexVersion
           || version == latin1EntityRedecodeVersion || version == filterInvisibleVersion
           || version == filterNormalizedVersion || version == windows1252ReferenceVersion;
}

// Whether migrate() works out again the filter flags of every article after
// the migration to `version` (Store::refilterEveryItem()).
bool refiltersEveryItem(int version) {
    return version == filterNormalizedVersion || version == windows1252ReferenceVersion;
}

// The control character from &#128; to &#159; whose reference HTML reads as
// `character`, or 0 when none reads as it.
char16_t windows1252Control(QChar character) {
    static const QHash<char16_t, char16_t> controls = [] {
        QHash<char16_t, char16_t> controls;
        for (char32_t code = 0x80; code < 0xA0; ++code)
            if (const char32_t read = FeedParser::windows1252Reference(code); read != code)
                controls.insert(char16_t(read), char16_t(code));
        return controls;
    }();
    // The lowest of the characters the references read as is U+0152.
    return character.unicode() < 0x152 ? 0 : controls.value(character.unicode());
}

bool holdsWindows1252Character(const QString &text) {
    return std::any_of(text.cbegin(), text.cend(), [](QChar character) { return windows1252Control(character); });
}

// The keys a readstr older than migration 19 may have given `item`, as it
// read references from &#128; to &#159; in the feed's XML as the control
// characters they name, which also made a reference escaped in the title a
// space. Only an item keyed by its title and content
// (FeedParser::fallbackGuid()) has one: a guid, id, or link is still read
// as an older readstr read it (withWindows1252References() leaves those
// elements as written). Nothing tells which characters came from such a
// reference, so each guess takes every character those references now read
// as for one, and the older readstr read them in the title, as spaces, in
// the content, as the control characters themselves, or in both. An item
// that also holds one written as itself is missed, and added again beside
// its old row.
QStringList windows1252LegacyKeys(const ParsedItem &item) {
    // A key made of the title and content is a SHA-256 in hex, and an item
    // holding none of the characters has no older one, which spares hashing
    // the text of every new item keyed by its guid.
    if (item.guid.size() != 64
        || (!holdsWindows1252Character(item.title) && !holdsWindows1252Character(item.content)))
        return {};
    // An item with no title was keyed with none (finishItem()) before it
    // was shown as "Untitled".
    QString title = item.title;
    if (item.guid != FeedParser::fallbackGuid(title, item.content)) {
        if (title != QLatin1String("Untitled") || item.guid != FeedParser::fallbackGuid(QString(), item.content))
            return {};
        title.clear();
    }
    QString olderTitle = title, olderContent = item.content;
    for (QChar &character : olderTitle)
        if (windows1252Control(character))
            character = QLatin1Char(' ');
    for (QChar &character : olderContent)
        if (const char16_t code = windows1252Control(character))
            character = QChar(code);
    olderTitle = FeedParser::cleanText(olderTitle);
    QStringList keys;
    for (const auto &[older, olderText] : {std::pair{olderTitle, item.content}, std::pair{olderTitle, olderContent},
                                           std::pair{title, olderContent}}) {
        if (older == title && olderText == item.content)
            continue;
        const QString key = FeedParser::fallbackGuid(older, olderText);
        if (!keys.contains(key))
            keys << key;
    }
    return keys;
}

// The search, saved views' words, and the filter rules all read text in the
// one form KeywordFilter has for it: in NFKC and without its invisible
// characters.
using KeywordFilter::matchingForm;

// Title, author, and body, as bm25() weighs a match in each.
const char searchScore[] = "bm25(items_fts, 10.0, 5.0, 1.0)";

// The text of a Markdown article without its link and image addresses,
// "[text](address)" keeping only the text: one pass, and a "](" that is not
// closed on its line is kept as written, so hostile input stays linear.
QString withoutLinkTargets(const QString &markdown) {
    QString text;
    text.reserve(markdown.size());
    const qsizetype size = markdown.size();
    for (qsizetype i = 0; i < size;) {
        if (markdown.at(i) != ']' || i + 1 >= size || markdown.at(i + 1) != '(') {
            text += markdown.at(i++);
            continue;
        }
        qsizetype end = i + 2;
        while (end < size && markdown.at(end) != ')' && markdown.at(end) != '\n')
            ++end;
        if (end < size && markdown.at(end) == ')') {
            text += QLatin1String("] ");
            i = end + 1;
        } else {
            text += QStringView(markdown).mid(i, end - i);
            i = end;
        }
    }
    // Reference definitions, "[label]: address", show nothing.
    static const QRegularExpression definition(QStringLiteral("^ {0,3}\\[[^\\]\\n]{1,999}\\]:[^\\n]*$"),
                                               QRegularExpression::MultilineOption);
    text.remove(definition);
    return text;
}

// What the search index holds as an item's body: its summary, which is
// plain text already, and the words of its content as the reader shows
// them. HTML goes through the sanitizer first, so what it drops (scripts,
// styles, forms, every attribute) is not indexed either, and then loses its
// tags. Markdown (a Nostr long-form article's) loses only its link
// addresses: the reader renders it without HTML, showing any tag, comment,
// or autolink as the text it is, so stripping tags would drop words the
// reader shows (all of an article after an unclosed <style>, an <https://…>
// autolink, the text of `a<b && c>d`). Its entities are decoded, as the
// reader shows them, and its Markdown punctuation the tokenizer skips. Both
// are cut where the reader cuts them.
QString searchBody(const QString &summary, const QString &content, const QString &address, const QString &url) {
    QString text;
    if (!content.isEmpty()) {
        if (!address.isEmpty()) {
            QString markdown = content.left(Markdown::maxInputLength);
            if (content.size() > Markdown::maxInputLength && markdown.back().isHighSurrogate())
                markdown.chop(1);
            text = FeedParser::cleanText(FeedParser::decodeEntities(withoutLinkTargets(markdown)));
        } else {
            Sanitizer::Options options;
            options.imageLabels = false;
            // The sanitizer keeps only Qt's tags, and of those an inline
            // one (a, b, em, code, ...) is no break in the reader's text,
            // so it is none in the index; its blocks and <br> still part
            // words, as do the spaces it puts around an image's description.
            text = FeedParser::plainText(Sanitizer::toRichText(content, QUrl(url), options),
                                         FeedParser::InlineTags::Join);
        }
        // The sanitizer's breaks in long words, which would split them.
        text.remove(QChar(0x200B));
    }
    if (summary.isEmpty())
        return text;
    return text.isEmpty() ? summary : summary + QLatin1Char('\n') + text;
}

// What the filter rules read as an item's text: searchBody(), but with a
// Markdown article's content as the reader renders it, so that a pattern
// meets the text shown rather than the Markdown's punctuation, which only
// the search's tokenizer skips.
QString filterBody(const QString &summary, const QString &content, const QString &address, const QString &url) {
    if (address.isEmpty() || content.isEmpty())
        return searchBody(summary, content, address, url);
    const QString text = Markdown::plainText(content);
    // An article with no summary of its own that was stored before
    // NostrSource::longForm() took its summary from the rendered text holds
    // the start of its Markdown as written, link addresses and all; it reads
    // as the summary it would get now.
    QString shown = summary;
    if (!summary.isEmpty() && summary == FeedParser::summarize(FeedParser::cleanText(content.left(4000))))
        shown = FeedParser::summarize(FeedParser::cleanText(text));
    if (shown.isEmpty())
        return text;
    return text.isEmpty() ? shown : shown + QLatin1Char('\n') + text;
}

// Whether the index's tokenizer, unicode61, keeps a code point in a word.
// It classifies by Unicode 6.1, in which letters, digits, private-use
// characters and unassigned code points are word characters, and Qt by a
// newer version. Of what Qt calls a letter or digit, only these differ:
// Unicode 6.1 called them spacing marks, which the tokenizer reads as
// separators, and later versions letters (the New Tai Lue vowel signs and
// two Vedic signs). Everything assigned since 6.1 was unassigned then, so
// the tokenizer keeps it in words whatever it is now: an emoji such as
// U+1F980, a currency sign such as U+20BF, a mark such as U+1AB0. The two
// Mongolian marks 6.1 called letters (U+1885, U+1886) are word characters
// as well. Symbols 6.1 had, such as U+00A9, part words. Private-use
// characters are word characters too; fonts draw icons and unencoded scripts
// with them. A term of only these dropped as punctuation would turn the
// search into no search at all, or leave out a term the reader asked for.
// Qt dates the noncharacters (U+FDD0, U+1FFFF) to the version that reserved
// them, but they are unassigned, and words to the tokenizer, all but U+FFFE
// and U+FFFF. The test searchTermsFollowTheTokenizer checks every code point
// against SQLite's own tokenizer, so a newer SQLite or Qt that classifies one
// differently fails there.
bool isWordCharacter(uint point) {
    if ((point >= 0x19B0 && point <= 0x19C0) || point == 0x19C8 || point == 0x19C9 || point == 0x1CF2 ||
        point == 0x1CF3 || point == 0xFFFE || point == 0xFFFF)
        return false;
    const QChar::Category category = QChar::category(point);
    return QChar::isLetterOrNumber(point) || category == QChar::Other_PrivateUse ||
           category == QChar::Other_NotAssigned || QChar::unicodeVersion(point) > QChar::Unicode_6_1 ||
           point == 0x1885 || point == 0x1886;
}

// Whether unicode61 keeps a combining mark inside the word around it rather
// than parting the word there, though it is no part of the word it indexes:
// the diacritics remove_diacritics folds. The marks it indexes, those 6.1
// did not have or called letters, are word characters (isWordCharacter()).
// searchTermsFollowTheTokenizer checks every mark against the tokenizer.
bool isWordMark(uint point) {
    return (point >= 0x0300 && point <= 0x0304) || (point >= 0x0306 && point <= 0x030C) || point == 0x030F ||
           point == 0x0311 || point == 0x031B || (point >= 0x0323 && point <= 0x0328) || point == 0x032D ||
           point == 0x032E || point == 0x0330 || point == 0x0331;
}

// The rules `source` (filter_rules' entries, in order) holds, as
// Store::filterRules() describes.
QList<KeywordFilter::Rule> parseFilterRules(const QStringList &source, QStringList *dropped) {
    QList<KeywordFilter::Rule> rules;
    QSet<QString> ids;
    int entry = 0;
    const auto drop = [dropped, &entry](const QString &why) {
        if (dropped)
            *dropped << QStringLiteral("rule %1: %2").arg(entry).arg(why);
    };
    for (const QString &text : source) {
        ++entry;
        if (rules.size() == KeywordFilter::maxRules) {
            drop(QStringLiteral("more than %1 rules").arg(KeywordFilter::maxRules));
            continue;
        }
        const QJsonDocument document = QJsonDocument::fromJson(text.toUtf8());
        if (!document.isObject()) {
            drop(QStringLiteral("not a JSON object"));
            continue;
        }
        QString problem;
        auto rule = KeywordFilter::fromJson(document.object(), &problem);
        if (!rule) {
            drop(problem);
            continue;
        }
        if (ids.contains(rule->id))
            rule->id = KeywordFilter::newId();
        ids.insert(rule->id);
        rules << *rule;
    }
    return rules;
}

std::atomic<int> connectionCounter{0};

const char feedColumns[] =
    "SELECT f.id, f.url, f.title, f.site_url, f.description, c.name, f.etag, f.last_modified, f.last_error,"
    " f.last_fetched_at, f.relay_hints, f.complete_at,"
    " (SELECT COUNT(*) FROM items i WHERE i.feed_id = f.id AND i.is_read = 0 AND " NOT_HIDDEN("i.") "),"
    " (SELECT COUNT(*) FROM items i WHERE i.feed_id = f.id AND " NOT_HIDDEN("i.") "), f.incomplete, f.created_at,"
    " f.tags, c.color, c.icon, f.category_id, f.tags_edit, f.category_edit, c.style_edit"
    " FROM feeds f LEFT JOIN categories c ON c.id = f.category_id";

Feed feedFrom(const StoreQuery &query) {
    Feed feed;
    feed.id = query.value(0).toLongLong();
    feed.url = query.value(1).toString();
    feed.title = query.value(2).toString();
    feed.siteUrl = query.value(3).toString();
    feed.description = query.value(4).toString();
    feed.category = query.value(5).toString();
    feed.etag = query.value(6).toString();
    feed.lastModified = query.value(7).toString();
    feed.lastError = query.value(8).toString();
    if (!query.value(9).isNull())
        feed.lastFetchedAt = QDateTime::fromSecsSinceEpoch(query.value(9).toLongLong(), QTimeZone::UTC);
    feed.relayHints = QJsonDocument::fromJson(query.value(10).toString().toUtf8()).toVariant().toStringList();
    if (!query.value(11).isNull())
        feed.completeAt = QDateTime::fromSecsSinceEpoch(query.value(11).toLongLong(), QTimeZone::UTC);
    feed.unread = query.value(12).toInt();
    feed.total = query.value(13).toInt();
    feed.incomplete = query.value(14).toBool();
    feed.createdAt = QDateTime::fromSecsSinceEpoch(query.value(15).toLongLong(), QTimeZone::UTC);
    feed.tags = QJsonDocument::fromJson(query.value(16).toString().toUtf8()).toVariant().toStringList();
    feed.categoryColor = query.value(17).toString();
    feed.categoryIcon = query.value(18).toString();
    feed.categoryId = query.value(19).toLongLong();
    feed.tagsEdit = query.value(20).toLongLong();
    feed.placementEdit = query.value(21).toLongLong();
    feed.styleEdit = query.value(22).toLongLong();
    return feed;
}

QVariant timestamp(const QDateTime &time) {
    return time.isValid() ? QVariant(time.toSecsSinceEpoch()) : QVariant(QMetaType::fromType<qint64>());
}

QByteArray sqliteVersion(const QSqlDatabase &db) {
    StoreQuery query(db);
    return query.exec(QStringLiteral("SELECT sqlite_version()")) && query.next() ? query.value(0).toByteArray()
                                                                              : QByteArrayLiteral("unknown version");
}

// NULL for none.
QVariant text(const QString &value) {
    return value.isEmpty() ? QVariant(QMetaType::fromType<QString>()) : QVariant(value);
}

// `document` as the store keeps it. Qt's JSON reader drops a raw U+FEFF at
// the start of a string, so a tag, a rule's pattern or a view's name would
// lose it when read back; written as an escape, it stays. Outside a string
// JSON has no such bytes, so every one is a string's.
QString jsonText(const QJsonDocument &document) {
    QByteArray json = document.toJson(QJsonDocument::Compact);
    json.replace("\xEF\xBB\xBF", "\\ufeff");
    return QString::fromUtf8(json);
}

// NULL for none, otherwise a JSON array.
QVariant jsonList(const QStringList &values) {
    if (values.isEmpty())
        return QVariant(QMetaType::fromType<QString>());
    return jsonText(QJsonDocument(QJsonArray::fromStringList(values)));
}
}

Store::Store() : m_connection(QStringLiteral("readstr-store-%1").arg(connectionCounter++)) {}

Store::~Store() {
    if (m_db.isValid()) {
        m_db.close();
        m_db = QSqlDatabase();
        QSqlDatabase::removeDatabase(m_connection);
    }
}

bool Store::fail(const QString &message) {
    m_error = message;
    return false;
}

bool Store::open() {
    const QString path = Paths::databaseFile();
    if (path.isEmpty())
        return fail(QStringLiteral("no data directory: READSTR_HOME must be an absolute path, or unset it and set "
                                   "XDG_DATA_HOME"));
    return open(path);
}

bool Store::open(const QString &path) {
    // The library lists what the user reads, so only they may read it: the
    // directory is 0700 and the database 0600 (SQLite gives its -wal and -shm
    // files the database's mode). Neither may be a symlink or belong to
    // someone else, so nobody can point the library, or the chmod, elsewhere.
    const QString directory = QFileInfo(path).absolutePath();
    if (!QDir().mkpath(directory))
        return fail(QStringLiteral("cannot create %1").arg(directory));
    const auto failErrno = [this](const QString &what, const QString &where) {
        return fail(QStringLiteral("%1 %2: %3").arg(what, where, QString::fromLocal8Bit(std::strerror(errno))));
    };
    const int directoryFd =
        ::open(QFile::encodeName(directory).constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (directoryFd < 0)
        return failErrno(QStringLiteral("cannot open"), directory);
    struct stat info;
    if (::fstat(directoryFd, &info) != 0 || info.st_uid != ::getuid()) {
        ::close(directoryFd);
        return fail(QStringLiteral("%1 is not a directory owned by this user").arg(directory));
    }
    if (::fchmod(directoryFd, 0700) != 0) {
        ::close(directoryFd);
        return fail(QStringLiteral("cannot restrict %1").arg(directory));
    }
    // SQLite opens the file again by path below, so these checks hold only
    // while nobody else can swap the path's directories: true under the
    // default XDG location, which the user owns all the way down, and the
    // reason a READSTR_HOME should not sit in a directory others can write.
    // O_NOFOLLOW refuses a symlink even where O_CREAT would create the file,
    // which is what O_EXCL would guard against, while an existing library
    // still opens.
    const int fd = ::openat(directoryFd, QFile::encodeName(QFileInfo(path).fileName()).constData(),
                            O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    const int openErrno = errno;
    ::close(directoryFd);
    if (fd < 0) {
        errno = openErrno;
        return failErrno(QStringLiteral("cannot open"), path);
    }
    const bool fileOk = ::fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_uid == ::getuid();
    const bool restricted = fileOk && ::fchmod(fd, 0600) == 0;
    ::close(fd);
    if (!fileOk)
        return fail(QStringLiteral("%1 is not a regular file owned by this user").arg(path));
    if (!restricted)
        return fail(QStringLiteral("cannot restrict %1").arg(path));

    if (!connect(path, false))
        return false;
    StoreQuery query(m_db);
    // Switching a fresh file to WAL needs it to itself, and SQLite answers
    // with the old mode rather than waiting when another connection is
    // opening it too, so the switch is retried for as long as a busy write.
    // Any other error (a read-only file, a disk error) fails at once.
    const QDeadlineTimer walDeadline(5000);
    for (;;) {
        QString problem;
        if (!query.exec(QStringLiteral("PRAGMA journal_mode = WAL"))) {
            problem = query.lastError().text();
            if (query.lastError().nativeErrorCode() != QLatin1String("5"))
                return fail(QStringLiteral("cannot switch %1 to WAL mode: %2").arg(path, problem));
        } else if (query.next() && query.value(0).toString() == QLatin1String("wal")) {
            break;
        } else {
            problem = QStringLiteral("SQLite kept the %1 journal mode").arg(query.value(0).toString());
        }
        query.finish();
        if (walDeadline.hasExpired())
            return fail(QStringLiteral("cannot switch %1 to WAL mode: %2").arg(path, problem));
        QThread::msleep(20);
    }
    query.finish();
    for (const char *pragma : {"PRAGMA foreign_keys = ON", "PRAGMA synchronous = NORMAL"})
        if (!query.exec(QString::fromLatin1(pragma)))
            return fail(query.lastError().text());
    // Search needs FTS5 with contentless deletes in the SQLite Qt's driver
    // loaded, which a distribution may build without; asked of a throwaway
    // table in the connection's own temporary schema, so the library is
    // neither locked nor touched, and refused with the reason rather than
    // with a migration or a search failing on it later.
    if (!query.exec(QStringLiteral("CREATE VIRTUAL TABLE temp.readstr_fts_check USING fts5(text, content='',"
                                   " contentless_delete=1, tokenize='unicode61 remove_diacritics 2')")))
        return fail(QStringLiteral("this SQLite (%1) cannot search: Readstr needs SQLite 3.43 or later with FTS5 (%2)")
                        .arg(QString::fromLatin1(sqliteVersion(m_db)), query.lastError().text()));
    if (!query.exec(QStringLiteral("DROP TABLE temp.readstr_fts_check")))
        return fail(query.lastError().text());
    return migrate();
}

bool Store::connect(const QString &path, bool readOnly) {
    if (!QSqlDatabase::isDriverAvailable(QStringLiteral("QSQLITE")))
        return fail(QStringLiteral("Qt's SQLite driver is not installed"));
    if (!m_db.isValid())
        m_db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connection);
    m_db.close();
    m_db.setDatabaseName(path);
    // Read-only also keeps SQLite from creating the file, and NOFOLLOW from
    // opening a symlink put in its place, or in its directories', since
    // openReadOnly() checked them.
    m_db.setConnectOptions(readOnly ? QStringLiteral("QSQLITE_OPEN_READONLY;QSQLITE_OPEN_NOFOLLOW") : QString());
    if (!m_db.open())
        return fail(QStringLiteral("cannot open %1: %2").arg(path, m_db.lastError().text()));

    StoreQuery query(m_db);
    // The window and the headless commands may use the database at the same
    // time; WAL lets one read while the other writes, and the busy timeout
    // waits out a short write instead of failing.
    if (!query.exec(QStringLiteral("PRAGMA busy_timeout = 5000")))
        return fail(query.lastError().text());
    return true;
}

Store::ReadOnly Store::openReadOnly() {
    const QString path = Paths::databaseFile();
    if (path.isEmpty()) {
        fail(QStringLiteral("no data directory: READSTR_HOME must be an absolute path, or unset it and set "
                            "XDG_DATA_HOME"));
        return ReadOnly::Failed;
    }
    return openReadOnly(path);
}

Store::ReadOnly Store::openReadOnly(const QString &path) {
    m_error.clear();
    const auto failed = [this](const QString &message) {
        fail(message);
        return ReadOnly::Failed;
    };
    const auto failedToOpen = [&failed](const QString &where, int error) {
        return failed(QStringLiteral("cannot open %1: %2").arg(where, QString::fromLocal8Bit(std::strerror(error))));
    };
    // The same checks open() makes before it touches anything, less what
    // would change the library: neither the directory nor the file may be a
    // symlink or belong to someone else, so nobody can point this read at
    // another file, and neither is created or chmodded. O_NONBLOCK keeps a
    // FIFO in the library's place from holding the open, and so the bar's
    // count, until something writes to it; the fstat below refuses it.
    const QString directory = QFileInfo(path).absolutePath();
    const int directoryFd =
        ::open(QFile::encodeName(directory).constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (directoryFd < 0) {
        const int directoryErrno = errno;
        return directoryErrno == ENOENT ? ReadOnly::Missing : failedToOpen(directory, directoryErrno);
    }
    struct stat info;
    if (::fstat(directoryFd, &info) != 0 || info.st_uid != ::getuid()) {
        ::close(directoryFd);
        return failed(QStringLiteral("%1 is not a directory owned by this user").arg(directory));
    }
    // SQLite's NOFOLLOW refuses a symlink anywhere in the path, not only at
    // the file, so SQLite is given the directory's real path: a library
    // under a symlinked home still opens, as it does in the window. The real
    // path must name the directory just checked, or the read could go to
    // one that was not; renaming a real directory in between remains the
    // same gap open() describes, and needs a directory others can write.
    const QString realDirectory = QFileInfo(directory).canonicalFilePath();
    struct stat realInfo;
    if (realDirectory.isEmpty() || ::stat(QFile::encodeName(realDirectory).constData(), &realInfo) != 0
        || realInfo.st_dev != info.st_dev || realInfo.st_ino != info.st_ino) {
        ::close(directoryFd);
        return failed(QStringLiteral("%1 changed while it was being opened").arg(directory));
    }
    const QString fileName = QFileInfo(path).fileName();
    const int fd = ::openat(directoryFd, QFile::encodeName(fileName).constData(),
                            O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    const int openErrno = errno;
    ::close(directoryFd);
    if (fd < 0)
        return openErrno == ENOENT ? ReadOnly::Missing : failedToOpen(path, openErrno);
    const bool fileOk = ::fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_uid == ::getuid();
    ::close(fd);
    if (!fileOk)
        return failed(QStringLiteral("%1 is not a regular file owned by this user").arg(path));

    // A read-only connection still reads a WAL library while the window
    // writes it: SQLite opens the -shm, and makes the -wal and -shm when the
    // window has none, as the same user may in the library's directory.
    if (!connect(QDir(realDirectory).filePath(fileName), true))
        return ReadOnly::Failed;
    // A library of another schema is left for the window to migrate: a
    // query of this readstr's could fail on it, or read columns that mean
    // something else.
    const int version = schemaVersion();
    if (version < 0)
        return failed(QStringLiteral("cannot read the schema version of %1").arg(path));
    if (version > migrations.size())
        return failed(QStringLiteral("the library was written by a newer readstr (schema %1, this one knows %2)")
                          .arg(version)
                          .arg(migrations.size()));
    if (version < migrations.size())
        return failed(QStringLiteral("the library has schema %1, older than the %2 this readstr knows; open Readstr "
                                     "once to update it")
                          .arg(version)
                          .arg(migrations.size()));
    return ReadOnly::Opened;
}

int Store::schemaVersion() {
    StoreQuery query(m_db);
    return query.exec(QStringLiteral("PRAGMA user_version")) && query.next() ? query.value(0).toInt() : -1;
}

bool Store::begin() {
    // IMMEDIATE takes the write lock up front, so what a transaction reads
    // cannot go stale before it writes (SQLITE_BUSY_SNAPSHOT under WAL); a
    // writer in another process is waited out by the busy timeout.
    StoreQuery query(m_db);
    return query.exec(QStringLiteral("BEGIN IMMEDIATE")) || fail(query.lastError().text());
}

bool Store::commit() {
    StoreQuery query(m_db);
    if (query.exec(QStringLiteral("COMMIT")))
        return true;
    const QString message = query.lastError().text();
    rollback();
    return fail(message);
}

void Store::rollback() { StoreQuery(m_db).exec(QStringLiteral("ROLLBACK")); }

bool Store::transaction(const std::function<bool()> &work) {
    if (!begin())
        return false;
    bool ok = false;
    try {
        ok = work();
    } catch (...) {
        // Otherwise the open transaction holds the write lock until this
        // connection closes, and the next begin() on it fails.
        rollback();
        throw;
    }
    if (ok)
        return commit();
    rollback();
    return false;
}

bool Store::migrate() {
    // The common case, an up-to-date library, takes no write lock.
    int current = schemaVersion();
    if (current == migrations.size())
        return true;
    // Another process may be migrating the same file, so the version that
    // decides what to run is read again under the write lock.
    if (!begin())
        return false;
    current = schemaVersion();
    if (current < 0) {
        rollback();
        return fail(QStringLiteral("cannot read the schema version"));
    }
    if (current > migrations.size()) {
        rollback();
        return fail(QStringLiteral("the library was written by a newer readstr (schema %1, this one knows %2)")
                        .arg(current)
                        .arg(migrations.size()));
    }
    StoreQuery query(m_db);
    // A fill indexes with this readstr's code, so one already done here
    // leaves a later re-index nothing to change: a library from before
    // search is indexed once. It is done once every migration has run, so
    // it indexes the text as the last of them left it.
    int indexed = 0;
    // Likewise the filter flags are worked out once, after every migration
    // has changed the text they read, with this readstr's rules.
    int refiltered = 0;
    for (int version = current; version < migrations.size(); ++version) {
        for (const QString &statement : migrations.at(version)) {
            if (!query.exec(statement)) {
                const QString message = query.lastError().text();
                rollback();
                return fail(QStringLiteral("migration %1 failed: %2").arg(version + 1).arg(message));
            }
        }
        if (version + 1 == latin1EntityRedecodeVersion && !decodeStoredLatin1Entities()) {
            const QString message = m_error;
            rollback();
            return fail(QStringLiteral("migration %1 failed: %2").arg(version + 1).arg(message));
        }
        if (version + 1 == windows1252ReferenceVersion && !redecodeWindows1252Summaries()) {
            const QString message = m_error;
            rollback();
            return fail(QStringLiteral("migration %1 failed: %2").arg(version + 1).arg(message));
        }
        // Migrations 16 and 17 worked out again the flags of the articles
        // that read differently once the rules ignored soft hyphens, and
        // then every invisible character. Neither does now: migration 18,
        // which always follows both in this transaction, before user_version
        // is written, reads every article with the rules as they match now,
        // invisible characters and all, whenever 16 or 17 would have read
        // any, so a library that ran them all would read its articles two or
        // three times for the flags of one pass.
        static_assert(filterSoftHyphenVersion < filterNormalizedVersion
                          && filterInvisibleVersion < filterNormalizedVersion,
                      "migration 18 refilters what migrations 16 and 17 did");
        if (!refiltered && refiltersEveryItem(version + 1))
            refiltered = version + 1;
        if (!indexed && reindexesSearch(version + 1))
            indexed = version + 1;
    }
    if (refiltered && !refilterEveryItem()) {
        const QString message = m_error;
        rollback();
        return fail(QStringLiteral("migration %1 failed: %2").arg(refiltered).arg(message));
    }
    if (indexed && !backfillSearchIndex()) {
        const QString message = m_error;
        rollback();
        return fail(QStringLiteral("migration %1 failed: %2").arg(indexed).arg(message));
    }
    if (!query.exec(QStringLiteral("PRAGMA user_version = %1").arg(migrations.size()))) {
        rollback();
        return fail(QStringLiteral("cannot record the schema version: %1").arg(query.lastError().text()));
    }
    query.finish();
    return commit();
}

bool Store::prepareIndex(StoreQuery &insert) {
    return insert.prepare(QStringLiteral("INSERT OR REPLACE INTO items_fts (rowid, title, author, body)"
                                         " VALUES (?, ?, ?, ?)"))
           || fail(insert.lastError().text());
}

bool Store::indexItem(StoreQuery &insert, qint64 id, const QString &title, const QString &author,
                      const QString &body) {
    // U+FFFE parts words here as FeedParser::cleanText() parts them in every
    // search, for text that never went through it (an article's content, or
    // a row stored before cleanText() did so). The tokenizer parts them there
    // as well, as SQLite's UTF-8 reader turns U+FFFE into U+FFFD, a separator
    // (isWordCharacter()), but the index does not rest on that reading.
    // Every column is indexed in its matchingForm(), as matchExpression()
    // reads the query, so invisible characters go and "proﬁt" is "profit".
    const auto words = [](const QString &text) {
        return matchingForm(text).replace(QChar::ByteOrderSwapped, QLatin1Char(' '));
    };
    insert.addBindValue(id);
    insert.addBindValue(words(title));
    insert.addBindValue(words(author));
    insert.addBindValue(words(body));
    return insert.exec() || fail(insert.lastError().text());
}

bool Store::backfillSearchIndex() {
    StoreQuery items(m_db), insert(m_db);
    items.setForwardOnly(true);
    if (!prepareIndex(insert))
        return false;
    if (!items.exec(QStringLiteral("SELECT id, title, author, summary, content, address, url FROM items")))
        return fail(items.lastError().text());
    while (items.next())
        if (!indexItem(insert, items.value(0).toLongLong(), items.value(1).toString(), items.value(2).toString(),
                       searchBody(items.value(3).toString(), items.value(4).toString(), items.value(5).toString(),
                                  items.value(6).toString())))
            return false;
    return !items.lastError().isValid() || fail(items.lastError().text());
}

bool Store::decodeStoredLatin1Entities() {
    // A readstr older than migration 14 decoded only a few named entities in a
    // title, summary, or author as it read the feed, and stored the rest as
    // written: "Caf&eacute;" rather than "Café". Only the names it did not
    // know are decoded here, as it always left those as written, so finding
    // one means it most likely skipped it. Decoding the stored text again in
    // full would be wrong: a literal "&amp;" in it came from "&amp;amp;" and
    // is meant to show as written.
    //
    // So, rarely, is a "&eacute;" that came from "&amp;eacute;", or from a
    // field read as plain text: a JSON Feed title, an Atom title or summary
    // of type "text" (Atom's default, which readAtomText() only cleans), or
    // an Atom author's name. It is decoded too. The feed's next fetch writes
    // the literal text back to an article it still lists, as changed text,
    // so its words are indexed and its filter flags worked out again. Only
    // an article keyed by its title, as below, is then added again beside
    // it; in Atom that is an entry with neither id nor link, which Atom does
    // not allow.
    //
    // None of the new characters is one FeedParser::cleanText() drops or
    // makes a space, so the text needs no cleaning again, and each is
    // shorter than its name, so a summary still fits. Nostr articles and
    // authors' feeds are left out: their text is never decoded, so an
    // entity there is what the author wrote.
    //
    // One pass over the articles, reading only those with an '&' in one of
    // the three columns, and the feeds likewise, in the migration's
    // transaction. migrate() then indexes every article again, which costs
    // what migration 14's re-index did.
    const KeywordFilter::Rules *rules = compiledFilterRules();
    if (!rules)
        return false;
    StoreQuery read(m_db);
    read.setForwardOnly(true);
    if (!read.exec(QStringLiteral("SELECT i.id, i.feed_id, i.guid, i.title, i.summary, i.author, i.content,"
                                  " i.address, i.url FROM items i"
                                  " JOIN feeds f ON f.id = i.feed_id WHERE f.url NOT GLOB 'npub1*'"
                                  " AND (instr(i.title, '&') OR instr(i.summary, '&') OR instr(i.author, '&'))")))
        return fail(read.lastError().text());
    struct Change {
        qint64 id = 0;
        qint64 feed = 0;
        QString guid;
        // The guid the item would have now, when it is keyed by its title.
        QString rekeyed;
        QVariant title, summary, author;
        int flags = 0;
    };
    QList<Change> changes;
    while (read.next()) {
        const auto decoded = [&read](int column) {
            const QVariant value = read.value(column);
            const QString text = value.toString();
            const QString after = FeedParser::decodeAddedLatin1Entities(text);
            return after == text ? value : QVariant(after);
        };
        Change change{read.value(0).toLongLong(), read.value(1).toLongLong(), read.value(2).toString(), {},
                      decoded(3), decoded(4), decoded(5)};
        const QString storedTitle = read.value(3).toString();
        const QString decodedTitle = change.title.toString();
        if (decodedTitle == storedTitle && change.summary == read.value(4) && change.author == read.value(5))
            continue;
        // An item with no guid, id, or link is keyed by a hash of the title
        // and content it was read with (FeedParser::fallbackGuid()), which
        // saveItems() stores as they were hashed. Once its title is decoded,
        // the next fetch hashes the decoded one, so the row takes that key
        // too, or the fetch would add the article again beside it.
        const QString content = read.value(6).toString();
        if (decodedTitle != storedTitle && change.guid == FeedParser::fallbackGuid(storedTitle, content))
            change.rekeyed = FeedParser::fallbackGuid(decodedTitle, content);
        // The flags the rules give the decoded text, worked out as
        // applyFilterRules() does from what the library holds, so a library
        // migrated by a headless refresh lists what the window would after
        // its pass. Like that pass, this writes only the flags and never the
        // read state: a mark-read rule marks an article read only as it
        // arrives.
        if (rules->isEmpty()) {
            change.flags = 0;
        } else {
            const QString summary = change.summary.toString(), address = read.value(7).toString(),
                          url = read.value(8).toString();
            change.flags =
                rules
                    ->evaluateLazily(decodedTitle,
                                     [&] { return filterBody(summary, content, address, url); },
                                     change.author.toString())
                    .flags();
        }
        changes << change;
    }
    if (read.lastError().isValid())
        return fail(read.lastError().text());
    read.finish();

    StoreQuery taken(m_db), update(m_db), markRead(m_db), remember(m_db);
    taken.prepare(QStringLiteral("SELECT 1 FROM items WHERE feed_id = ? AND guid = ?"));
    update.prepare(QStringLiteral(
        "UPDATE items SET title = ?, summary = ?, author = ?, guid = ?, filter_flags = ? WHERE id = ?"));
    // Read on another device that keys it by its decoded title already, as
    // applyReadGuids() would have marked it had the row had that key then.
    // Only from unread to read, with no read time of this machine's.
    markRead.prepare(QStringLiteral("UPDATE items SET is_read = 1 WHERE id = ? AND is_read = 0"
                                    " AND EXISTS (SELECT 1 FROM sync_read WHERE guid = ?)"));
    // Read in the list last pulled under its old key: the list names it
    // under the new one too, so a list published from it (when no copy of
    // the relays' own is kept) carries the read to the devices that key the
    // article as this one now does.
    remember.prepare(QStringLiteral("INSERT INTO sync_read (guid) SELECT ? WHERE EXISTS"
                                    " (SELECT 1 FROM sync_read WHERE guid = ?) ON CONFLICT DO NOTHING"));
    // The keys sync_read learns, as (new, old), added only after every row
    // is written: the same article in two feeds takes the same new key, and
    // a key this migration adds for the first must not mark the second read
    // as though another device had read it under that key.
    QList<std::pair<QString, QString>> learned;
    for (const Change &change : std::as_const(changes)) {
        QString guid = change.guid;
        if (!change.rekeyed.isEmpty()) {
            // A fetch since readstr decoded these names already added the
            // article under its new key, so this row keeps its own: a feed
            // has one row per guid. Its text is still decoded, as that is
            // what the feed meant.
            taken.addBindValue(change.feed);
            taken.addBindValue(change.rekeyed);
            if (!taken.exec())
                return fail(taken.lastError().text());
            if (!taken.next())
                guid = change.rekeyed;
            taken.finish();
        }
        update.addBindValue(change.title);
        update.addBindValue(change.summary);
        update.addBindValue(change.author);
        update.addBindValue(guid);
        update.addBindValue(change.flags);
        update.addBindValue(change.id);
        if (!update.exec())
            return fail(update.lastError().text());
        if (guid == change.guid)
            continue;
        // The old key stays in sync_read, so `readstr sync` may count it as
        // waiting for an article while a device on an older readstr still
        // publishes it, and a read made there under the old key does not
        // reach this row. Only an article keyed by its title (no guid, id,
        // or link) whose title held a newly decoded entity is affected.
        markRead.addBindValue(change.id);
        markRead.addBindValue(guid);
        if (!markRead.exec())
            return fail(markRead.lastError().text());
        learned.append({guid, change.guid});
    }
    for (const auto &[guid, old] : std::as_const(learned)) {
        remember.addBindValue(guid);
        remember.addBindValue(old);
        if (!remember.exec())
            return fail(remember.lastError().text());
    }

    // A feed's own title is kept from when it was subscribed to, so it
    // would never be read again; its description is, but is decoded here
    // too, so it reads right before the next fetch. A title that is the
    // feed's URL is a placeholder (updateFeedDetails()) and stays as it is.
    StoreQuery feeds(m_db);
    feeds.setForwardOnly(true);
    if (!feeds.exec(QStringLiteral("SELECT id, title, description FROM feeds WHERE url NOT GLOB 'npub1*'"
                                   " AND ((instr(title, '&') AND title <> url) OR instr(description, '&'))")))
        return fail(feeds.lastError().text());
    QList<std::tuple<qint64, QString, QVariant>> feedChanges;
    while (feeds.next()) {
        const QString title = feeds.value(1).toString();
        const QString description = feeds.value(2).toString();
        const QString decodedDescription = FeedParser::decodeAddedLatin1Entities(description);
        feedChanges.append({feeds.value(0).toLongLong(), FeedParser::decodeAddedLatin1Entities(title),
                            decodedDescription == description ? feeds.value(2) : QVariant(decodedDescription)});
    }
    if (feeds.lastError().isValid())
        return fail(feeds.lastError().text());
    feeds.finish();
    update.prepare(QStringLiteral("UPDATE feeds SET title = CASE WHEN title = url THEN title ELSE ? END,"
                                  " description = ? WHERE id = ?"));
    for (const auto &[id, title, description] : std::as_const(feedChanges)) {
        update.addBindValue(title);
        update.addBindValue(description);
        update.addBindValue(id);
        if (!update.exec())
            return fail(update.lastError().text());
    }
    // filter_state.applied is left as it is. No rule reads a feed's title or
    // description, only an article's title, text, and author, so the flags
    // of the articles whose text changed, worked out above, are the only
    // ones the decoding moves; a pass still owed for rules saved earlier
    // runs when it would have.
    return true;
}

bool Store::redecodeWindows1252Summaries() {
    // A readstr older than migration 19 read "&#146;" as U+0092, a control
    // character, and so as a space, where it now reads as Windows-1252 does,
    // "’". What it stored from that reading is mostly lost: a title, an
    // author, or a feed's own title or description holds the space it made,
    // with nothing left to tell it from a space the feed wrote, and keeps it
    // until the feed's next fetch writes the text read now to an article it
    // still lists. An article's content is stored as the feed wrote it, so
    // the reader, the rules, and the index read it anew; the summary made
    // from it is made again here. A summary is taken for one made from the
    // content when it is what the older readstr would have made from it,
    // which reads each of those references as its control character; one
    // made from another field (an RSS description beside the content, or an
    // Atom summary) is then not, and stays as stored. A literal U+0092 in
    // the content, which an older readstr also stored for "&#146;" in a
    // feed's XML, stays: the stored text cannot tell the two apart, and
    // HTML shows a literal one as the control character it is.
    //
    // Nostr articles are left out, as in decodeStoredLatin1Entities(): their
    // summaries are their own, or made by Qt's Markdown reader, which read
    // these references as Windows-1252 already. The filter flags and the
    // index are worked out again after this, for every article, by
    // migrate().
    StoreQuery read(m_db);
    read.setForwardOnly(true);
    if (!read.exec(QStringLiteral("SELECT i.id, i.summary, i.content FROM items i JOIN feeds f ON f.id = i.feed_id"
                                  " WHERE f.url NOT GLOB 'npub1*' AND instr(i.content, '&#')")))
        return fail(read.lastError().text());
    QList<std::pair<qint64, QString>> changes;
    while (read.next()) {
        const QString summary = read.value(1).toString();
        const QString content = read.value(2).toString();
        const QString older = FeedParser::decodeC1References(content);
        if (older == content || summary != FeedParser::summarize(FeedParser::plainText(older)))
            continue;
        const QString made = FeedParser::summarize(FeedParser::plainText(content));
        if (made != summary)
            changes.append({read.value(0).toLongLong(), made});
    }
    if (read.lastError().isValid())
        return fail(read.lastError().text());
    read.finish();
    StoreQuery update(m_db);
    if (!update.prepare(QStringLiteral("UPDATE items SET summary = ? WHERE id = ?")))
        return fail(update.lastError().text());
    for (const auto &[id, summary] : std::as_const(changes)) {
        update.addBindValue(summary);
        update.addBindValue(id);
        if (!update.exec())
            return fail(update.lastError().text());
    }
    return true;
}

bool Store::refilterEveryItem() {
    // A readstr older than migration 18 matched the filter rules against
    // text as the feed wrote it, so a rule hiding "crypto" let "cryp&shy;to",
    // "cry&#8203;pto", and "ｃｒｙｐｔｏ" through, and one hiding "profit" let
    // "proﬁt" through; one older than 17 or 16 read the invisible characters
    // or soft hyphens too. Its stored flags say so. They are worked out
    // again here, in the migration's transaction, so a library migrated by a
    // headless refresh lists what the window would with no window started.
    // filter_state.applied is left as it is: the rules are the same, and the
    // flags this writes are the ones a pass for them would. Changing
    // KeywordFilter::flagsKey() instead would make the window go over every
    // article once, and a headless command never.
    //
    // Every article is read, rather than only those that hold a character
    // the rules now read differently: there are far more of those, and more
    // ways for content to write each as an entity, than a test in SQL keeps
    // right, and this runs once. The filterBody() of each, which runs it
    // through the sanitizer when a rule reads the text, is what a pass costs
    // per article. Like that pass, this writes only the flags and never the
    // read state: a mark-read rule marks an article read only as it arrives.
    const auto rules = filterRules();
    if (!rules)
        return false;
    const KeywordFilter::Rules compiled(*rules);
    // With no rule to apply now, an older readstr applied none either, and
    // the flags are as a pass leaves them, unless a rule it did apply is now
    // skipped: a word or phrase of invisible characters only, or of symbols
    // read as spaces only, which is no text to look for now
    // (KeywordFilter::matchingPattern()). matchingForm() changes each of
    // those, so any word or phrase it changes is taken for one here, which
    // at worst reads every article once for no change. Every article is
    // then read below, and the flags that rule set are cleared, as no rule
    // matches. A regular expression is compiled as written, now as before,
    // so one an older readstr applied is among `compiled` still.
    const bool changedRule = std::any_of(rules->begin(), rules->end(), [](const KeywordFilter::Rule &rule) {
        return rule.enabled && rule.type != KeywordFilter::Type::Regex && matchingForm(rule.pattern) != rule.pattern;
    });
    if (compiled.isEmpty() && !changedRule)
        return true;
    StoreQuery read(m_db);
    read.setForwardOnly(true);
    if (!read.exec(QStringLiteral("SELECT id, filter_flags, title, author, summary, content, address, url FROM items")))
        return fail(read.lastError().text());
    QList<std::pair<qint64, int>> changes;
    while (read.next()) {
        const int flags = compiled
                              .evaluateLazily(read.value(2).toString(),
                                              [&read] {
                                                  return filterBody(read.value(4).toString(),
                                                                    read.value(5).toString(),
                                                                    read.value(6).toString(),
                                                                    read.value(7).toString());
                                              },
                                              read.value(3).toString())
                              .flags();
        if (flags != read.value(1).toInt())
            changes.append({read.value(0).toLongLong(), flags});
    }
    if (read.lastError().isValid())
        return fail(read.lastError().text());
    read.finish();
    StoreQuery update(m_db);
    update.prepare(QStringLiteral("UPDATE items SET filter_flags = ? WHERE id = ?"));
    for (const auto &[id, flags] : std::as_const(changes)) {
        update.addBindValue(flags);
        update.addBindValue(id);
        if (!update.exec())
            return fail(update.lastError().text());
    }
    return true;
}

QString Store::matchExpression(const QString &query) {
    // In its matchingForm(), as indexItem() stores the text, so a query
    // pasted with an invisible character, or typed with a ligature or in
    // full-width letters, still finds the word. That is done before the cut,
    // so a query that starts with many invisible characters still keeps its
    // words, and the cut counts the characters NFKC leaves, which can be
    // more or fewer than were typed. Only the start of what is left without
    // the invisible characters is normalized, though, four times what the
    // cut keeps, which is more than NFKC takes to make it of any text but
    // runs of marks or jamo written to be long: a query pasted whole from a
    // long text is cut early rather than normalized whole. Never half of a
    // surrogate pair at the end, which a text field's own limit, or that
    // first cut, can leave there before, and the cut after; matchingForm()
    // makes any other lone half U+FFFD.
    const auto withoutHalf = [](QString &text) {
        if (!text.isEmpty() && text.back().isHighSurrogate())
            text.chop(1);
    };
    QString typed = query;
    withoutHalf(typed);
    typed = KeywordFilter::withoutInvisibles(std::move(typed));
    typed.truncate(4 * maxQueryLength);
    withoutHalf(typed);
    QString limited = matchingForm(typed).left(maxQueryLength);
    withoutHalf(limited);
    // Control characters become spaces and bidirectional formatting goes,
    // as in every text field, so none reaches FTS5's parser.
    const QStringList chunks = FeedParser::cleanText(limited).split(QLatin1Char(' '), Qt::SkipEmptyParts);
    QStringList terms;
    bool lastIsOneLetter = false;
    for (const QString &chunk : chunks) {
        // A term of only punctuation, or of other characters the tokenizer
        // reads as separators, would be an empty phrase, which alone matches
        // nothing; the tokenizer splits words where the term has them.
        const QList<uint> points = chunk.toUcs4();
        const auto letters = std::count_if(points.begin(), points.end(), isWordCharacter);
        if (letters == 0)
            continue;
        // The term is rebuilt from its code points, in which toUcs4() made
        // every unpaired surrogate U+FFFD: Qt binds the text as UTF-16, and
        // SQLite reads a lone high surrogate together with the unit after
        // it, which would swallow the closing quote.
        QString quoted;
        quoted.reserve(chunk.size() + 2);
        quoted += QLatin1Char('"');
        for (const uint point : points)
            if (point == '"')
                quoted += QLatin1String("\"\"");
            else
                quoted += QStringView(QChar::fromUcs4(char32_t(point)));
        quoted += QLatin1Char('"');
        terms << quoted;
        // The prefix applies to the last word the tokenizer finds in the
        // term (the "b" of "foo-b"), so that is the word measured: its run of
        // word characters, through the marks the tokenizer keeps inside a
        // word but not past any other mark, which parts it. A lone letter of
        // a script written without spaces (Chinese, Japanese, Thai) still
        // matches as a prefix, as the tokenizer keeps a whole run of such
        // text as one word and a single one would find nothing.
        auto end = points.rbegin();
        while (!isWordCharacter(*end))
            ++end;
        qsizetype lastWord = 0;
        uint lastLetter = 0;
        for (auto it = end; it != points.rend() && (isWordCharacter(*it) || isWordMark(*it)); ++it)
            if (isWordCharacter(*it)) {
                ++lastWord;
                lastLetter = *it;
            }
        const bool lastIsLetterOrDigit =
            (QChar::isLetter(lastLetter) && QChar::category(lastLetter) != QChar::Letter_Other) ||
            QChar::isNumber(lastLetter);
        lastIsOneLetter = lastWord == 1 && lastIsLetterOrDigit;
        if (terms.size() == maxQueryTerms)
            break;
    }
    if (terms.isEmpty())
        return {};
    // A last word of a single letter or digit is matched whole: as a prefix it
    // would merge every word it starts, which no prefix index covers, on
    // each keystroke. A single emoji, symbol, mark, private-use or unassigned
    // character is still a prefix, so that one finds the words it starts
    // ("🦀rust", "🦀🦀"): few words start with any one of them, so its prefix
    // scans little.
    if (!lastIsOneLetter)
        terms.last() += QLatin1Char('*');
    return terms.join(QLatin1Char(' '));
}

QString Store::urlKey(const QString &url) {
    const QUrl parsed(url.trimmed());
    if (!parsed.isValid() || parsed.host().isEmpty()) {
        QString key = url.trimmed().toLower();
        while (key.endsWith('/'))
            key.chop(1);
        return key;
    }
    QString path = parsed.path(QUrl::FullyEncoded);
    while (path.endsWith('/'))
        path.chop(1);
    // The web app drops the port; this keeps it, so feeds served from
    // different ports on one host stay distinct.
    QString key = parsed.host().toLower();
    // An IPv6 host is bracketed, as in the URL, so its last group cannot be
    // read as the port.
    if (key.contains(':'))
        key = '[' + key + ']';
    if (parsed.port() != -1)
        key += ':' + QString::number(parsed.port());
    key += path;
    if (parsed.hasQuery()) {
        auto items = QUrlQuery(parsed).queryItems(QUrl::FullyEncoded);
        std::stable_sort(items.begin(), items.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
        QStringList pairs;
        for (const auto &[name, value] : items)
            pairs << name + '=' + value;
        if (!pairs.isEmpty())
            key += '?' + pairs.join('&');
    }
    return key;
}

QList<Feed> Store::feeds() {
    m_error.clear();
    QList<Feed> result;
    StoreQuery query(m_db);
    if (!query.exec(QString::fromLatin1(feedColumns) + " ORDER BY lower(f.title), f.id")) {
        fail(query.lastError().text());
        return result;
    }
    while (query.next())
        result << feedFrom(query);
    if (query.lastError().isValid()) {
        fail(query.lastError().text());
        return {};
    }
    return result;
}

std::optional<Feed> Store::feed(qint64 id) {
    StoreQuery query(m_db);
    query.prepare(QString::fromLatin1(feedColumns) + " WHERE f.id = ?");
    query.addBindValue(id);
    if (!query.exec()) {
        fail(query.lastError().text());
        return std::nullopt;
    }
    if (!query.next()) {
        fail(QStringLiteral("no feed with id %1").arg(id));
        return std::nullopt;
    }
    return feedFrom(query);
}

qint64 Store::categoryId(const QString &name) {
    const QString trimmed = name.trimmed();
    if (trimmed.isEmpty())
        return 0;
    StoreQuery query(m_db);
    query.prepare(QStringLiteral("INSERT INTO categories (name) VALUES (?) ON CONFLICT(name) DO NOTHING"));
    query.addBindValue(trimmed);
    if (!query.exec())
        return fail(query.lastError().text()), -1;
    query.prepare(QStringLiteral("SELECT id FROM categories WHERE name = ?"));
    query.addBindValue(trimmed);
    if (!query.exec() || !query.next())
        return fail(query.lastError().text()), -1;
    return query.value(0).toLongLong();
}

std::optional<SubscriptionsOwner> Store::subscriptionsOwner() {
    StoreQuery query(m_db);
    if (!query.exec(QStringLiteral("SELECT pubkey, generation FROM subscriptions_owner WHERE id = 1")))
        return fail(query.lastError().text()), std::nullopt;
    if (query.next())
        return SubscriptionsOwner{query.value(0).toString(), query.value(1).toLongLong()};
    if (query.lastError().isValid())
        return fail(query.lastError().text()), std::nullopt;
    return SubscriptionsOwner{};
}

qint64 Store::addFeed(const QString &url, const QString &title, const QString &category, bool *created) {
    if (created)
        *created = false;
    const qint64 category_ = categoryId(category);
    if (category_ < 0)
        return 0;
    const QString key = urlKey(url);
    StoreQuery query(m_db);
    query.prepare(QStringLiteral("INSERT INTO feeds (url, url_key, title, category_id, created_at)"
                                 " VALUES (?, ?, ?, ?, ?) ON CONFLICT(url_key) DO NOTHING"));
    query.addBindValue(url.trimmed());
    query.addBindValue(key);
    query.addBindValue(title.trimmed().isEmpty() ? url.trimmed() : title.trimmed());
    query.addBindValue(category_ ? QVariant(category_) : QVariant(QMetaType::fromType<qint64>()));
    query.addBindValue(QDateTime::currentSecsSinceEpoch());
    if (!query.exec())
        return fail(query.lastError().text()), 0;
    if (created)
        *created = query.numRowsAffected() == 1;
    query.prepare(QStringLiteral("SELECT id FROM feeds WHERE url_key = ?"));
    query.addBindValue(key);
    if (!query.exec() || !query.next())
        return fail(query.lastError().text()), 0;
    return query.value(0).toLongLong();
}

bool Store::removeFeed(qint64 id, FeedSnapshot *snapshot, qsizetype maxBytes, int maxItems) {
    const auto remove = [this, id] {
        StoreQuery query(m_db);
        query.prepare(QStringLiteral("DELETE FROM feeds WHERE id = ?"));
        query.addBindValue(id);
        if (!query.exec())
            return fail(query.lastError().text());
        return query.numRowsAffected() == 1 || fail(QStringLiteral("no feed with id %1").arg(id));
    };
    if (!snapshot)
        return remove();
    FeedSnapshot taken;
    taken.id = id;
    // Past the budget, reading stops, and the feed goes with no snapshot.
    bool tooLarge = false;
    const bool removed = transaction([&] {
        // Every column, whatever a later migration adds, so the restored
        // rows lack nothing the deleted ones had.
        const auto rows = [&](StoreQuery &query, QStringList *columns, QList<QVariantList> *into) {
            if (!query.exec())
                return fail(query.lastError().text());
            const QSqlRecord record = query.record();
            for (int i = 0; i < record.count(); ++i)
                *columns << record.fieldName(i);
            while (query.next()) {
                QVariantList row;
                for (int i = 0; i < record.count(); ++i) {
                    const QVariant value = query.value(i);
                    taken.bytes += qsizetype(sizeof(QVariant));
                    if (value.typeId() == QMetaType::QString)
                        taken.bytes += value.toString().size() * qsizetype(sizeof(QChar));
                    else if (value.typeId() == QMetaType::QByteArray)
                        taken.bytes += value.toByteArray().size();
                    row << value;
                }
                *into << row;
                if (taken.bytes > maxBytes || taken.items.size() > maxItems) {
                    tooLarge = true;
                    return true;
                }
            }
            return !query.lastError().isValid() || fail(query.lastError().text());
        };
        StoreQuery query(m_db);
        query.prepare(QStringLiteral("SELECT * FROM feeds WHERE id = ?"));
        query.addBindValue(id);
        QList<QVariantList> feed;
        if (!rows(query, &taken.feedColumns, &feed))
            return false;
        if (feed.isEmpty())
            return fail(QStringLiteral("no feed with id %1").arg(id));
        taken.feed = feed.first();
        query.prepare(QStringLiteral("SELECT c.name, c.color, c.icon FROM feeds f"
                                     " JOIN categories c ON c.id = f.category_id WHERE f.id = ?"));
        query.addBindValue(id);
        if (!query.exec())
            return fail(query.lastError().text());
        if (query.next()) {
            taken.category = query.value(0).toString();
            taken.categoryColor = query.value(1).toString();
            taken.categoryIcon = query.value(2).toString();
        }
        query.finish();
        // Read under the same write as the tags and the style, so they are
        // known to be that owner's, signed out too.
        const std::optional<SubscriptionsOwner> owner = subscriptionsOwner();
        if (!owner)
            return false;
        taken.account = owner->pubkey;
        taken.generation = owner->generation;
        StoreQuery items(m_db);
        items.setForwardOnly(true);
        items.prepare(QStringLiteral("SELECT * FROM items WHERE feed_id = ? ORDER BY id"));
        items.addBindValue(id);
        if (!tooLarge && !rows(items, &taken.itemColumns, &taken.items))
            return false;
        items.finish();
        return remove();
    });
    // A redo deletes into the snapshot the undo restored from.
    if (removed)
        *snapshot = tooLarge ? FeedSnapshot{} : std::move(taken);
    return removed;
}

bool Store::restoreFeed(const FeedSnapshot &snapshot, bool *lasting) {
    if (lasting)
        *lasting = false;
    const auto lastingFail = [this, lasting](const QString &message) {
        if (lasting)
            *lasting = true;
        return fail(message);
    };
    const auto column = [](const QStringList &columns, const char *name) {
        return columns.indexOf(QLatin1String(name));
    };
    const qsizetype keyColumn = column(snapshot.feedColumns, "url_key"),
                    urlColumn = column(snapshot.feedColumns, "url"),
                    categoryColumn = column(snapshot.feedColumns, "category_id"),
                    createdColumn = column(snapshot.feedColumns, "created_at"),
                    tagsColumn = column(snapshot.feedColumns, "tags"),
                    tagsEditColumn = column(snapshot.feedColumns, "tags_edit"),
                    placementEditColumn = column(snapshot.feedColumns, "category_edit");
    if (snapshot.feed.size() != snapshot.feedColumns.size() || keyColumn < 0 || urlColumn < 0 || categoryColumn < 0
        || createdColumn < 0)
        return lastingFail(QStringLiteral("nothing to restore"));
    const qsizetype title = column(snapshot.itemColumns, "title"), author = column(snapshot.itemColumns, "author"),
                    summary = column(snapshot.itemColumns, "summary"),
                    content = column(snapshot.itemColumns, "content"),
                    address = column(snapshot.itemColumns, "address"), url = column(snapshot.itemColumns, "url"),
                    flags = column(snapshot.itemColumns, "filter_flags"), id = column(snapshot.itemColumns, "id"),
                    guid = column(snapshot.itemColumns, "guid"), isRead = column(snapshot.itemColumns, "is_read"),
                    readAt = column(snapshot.itemColumns, "read_at");
    if (!snapshot.items.isEmpty()
        && (title < 0 || author < 0 || summary < 0 || content < 0 || address < 0 || url < 0 || flags < 0 || id < 0
            || guid < 0 || isRead < 0 || readAt < 0))
        return lastingFail(QStringLiteral("nothing to restore"));
    const auto insertSql = [this](const QString &table, const QStringList &columns) {
        QStringList names, marks;
        // The names come from the library itself, quoted all the same.
        for (const QString &name : columns)
            names << m_db.driver()->escapeIdentifier(name, QSqlDriver::FieldName);
        marks.fill(QStringLiteral("?"), columns.size());
        return QStringLiteral("INSERT INTO %1 (%2) VALUES (%3)").arg(table, names.join(", "), marks.join(", "));
    };
    return transaction([&] {
        StoreQuery query(m_db);
        query.prepare(QStringLiteral("SELECT 1 FROM feeds WHERE url_key = ?"));
        query.addBindValue(snapshot.feed.at(keyColumn));
        if (!query.exec())
            return fail(query.lastError().text());
        if (query.next())
            return lastingFail(
                QStringLiteral("%1 is subscribed to again").arg(snapshot.feed.at(urlColumn).toString()));
        query.finish();
        // The category may have gone with the last feed in it.
        const qint64 category = categoryId(snapshot.category);
        if (category < 0)
            return false;
        // The tags and the style came from the lists of the owner of the
        // metadata when the feed went. Under another, a publish would carry
        // them on into its list (Sync::subscriptionsContent()), as
        // setSyncAccount() clears them to prevent.
        // The same owner after another one took them over in between has
        // had them wiped and pulled again, its unpublished marks dropped.
        const std::optional<SubscriptionsOwner> owner = subscriptionsOwner();
        if (!owner)
            return false;
        const bool sameAccount = owner->pubkey == snapshot.account && owner->generation == snapshot.generation;
        QVariantList feed = snapshot.feed;
        feed[categoryColumn] = category ? QVariant(category) : QVariant(QMetaType::fromType<qint64>());
        feed[createdColumn] = QDateTime::currentSecsSinceEpoch();
        if (!sameAccount && tagsColumn >= 0)
            feed[tagsColumn] = QVariant(QMetaType::fromType<QString>());
        // Nor is a change made then still this account's to publish, as
        // setSyncAccount() clears every mark for another account.
        if (!sameAccount)
            for (const qsizetype edit : {tagsEditColumn, placementEditColumn})
                if (edit >= 0)
                    feed[edit] = QVariant(QMetaType::fromType<qint64>());
        query.prepare(insertSql(QStringLiteral("feeds"), snapshot.feedColumns));
        for (const QVariant &value : std::as_const(feed))
            query.addBindValue(value);
        if (!query.exec())
            return fail(query.lastError().text());
        // A list recorded since, with no feed left in the category, took its
        // style away only because nothing in the list was of it, so it comes
        // back with the feed. A list stored since that names the category,
        // with a style or without one, decided it: the mirror gave it what
        // that list has, and a newer one from the web app may have cleared
        // it, so the style is restored only where the category has none and
        // the list stored last names it nowhere.
        if (sameAccount && category && (!snapshot.categoryColor.isEmpty() || !snapshot.categoryIcon.isEmpty())) {
            query.prepare(QStringLiteral("SELECT 1 FROM categories WHERE id = ?"
                                         " AND COALESCE(color, '') = '' AND COALESCE(icon, '') = ''"));
            query.addBindValue(category);
            if (!query.exec())
                return fail(query.lastError().text());
            const bool unstyled = query.next();
            query.finish();
            const auto stored = syncRemote(QString::fromLatin1(Sync::subscriptionsTag));
            if (!m_error.isEmpty())
                return false;
            if (unstyled && !(stored && Sync::namesCategory(stored->content, snapshot.category))) {
                const auto orNull = [](const QString &text) {
                    return text.isEmpty() ? QVariant(QMetaType::fromType<QString>()) : QVariant(text);
                };
                query.prepare(QStringLiteral("UPDATE categories SET color = ?, icon = ? WHERE id = ?"));
                query.addBindValue(orNull(snapshot.categoryColor));
                query.addBindValue(orNull(snapshot.categoryIcon));
                query.addBindValue(category);
                if (!query.exec())
                    return fail(query.lastError().text());
            }
        }
        if (snapshot.items.isEmpty())
            return true;
        const KeywordFilter::Rules *rules = compiledFilterRules();
        if (!rules)
            return false;
        StoreQuery insert(m_db), index(m_db), synced(m_db);
        if (!prepareIndex(index))
            return false;
        insert.prepare(insertSql(QStringLiteral("items"), snapshot.itemColumns));
        synced.prepare(QStringLiteral("SELECT 1 FROM sync_read WHERE guid = ?"));
        for (QVariantList item : snapshot.items) {
            // Read on another device since, as saveItems() has it, with no
            // read time of this machine's.
            if (!item.at(isRead).toBool()) {
                synced.addBindValue(item.at(guid));
                if (!synced.exec())
                    return fail(synced.lastError().text());
                if (synced.next()) {
                    item[isRead] = 1;
                    item[readAt] = QVariant(QMetaType::fromType<qint64>());
                }
                synced.finish();
            }
            const QString itemTitle = item.at(title).toString(), itemAuthor = item.at(author).toString(),
                          itemSummary = item.at(summary).toString(), itemContent = item.at(content).toString(),
                          itemAddress = item.at(address).toString(), itemUrl = item.at(url).toString();
            const QString body = searchBody(itemSummary, itemContent, itemAddress, itemUrl);
            // The rules may have changed since the item was deleted, and
            // the flags kept are those the rules applied last have to give.
            KeywordFilter::Outcome outcome;
            if (!rules->isEmpty())
                outcome = itemAddress.isEmpty()
                              ? rules->evaluate(itemTitle, body, itemAuthor)
                              : rules->evaluateLazily(
                                    itemTitle,
                                    [&] { return filterBody(itemSummary, itemContent, itemAddress, itemUrl); },
                                    itemAuthor);
            item[flags] = outcome.flags();
            for (const QVariant &value : std::as_const(item))
                insert.addBindValue(value);
            if (!insert.exec())
                return fail(insert.lastError().text());
            if (!indexItem(index, item.at(id).toLongLong(), itemTitle, itemAuthor, body))
                return false;
        }
        insert.finish();
        index.finish();
        synced.finish();
        return true;
    });
}

bool Store::updateFeedDetails(qint64 id, const ParsedFeed &parsed) {
    // The feed's own title replaces a placeholder (the URL), but never a name
    // the user brought along from OPML.
    StoreQuery query(m_db);
    query.prepare(QStringLiteral(
        "UPDATE feeds SET title = CASE WHEN (title = '' OR title = url) AND ? <> '' THEN ? ELSE title END,"
        " site_url = ?, description = ? WHERE id = ?"));
    query.addBindValue(parsed.title);
    query.addBindValue(parsed.title);
    query.addBindValue(parsed.siteUrl);
    query.addBindValue(parsed.description);
    query.addBindValue(id);
    return query.exec() || fail(query.lastError().text());
}

bool Store::updateProfile(qint64 id, const ParsedFeed &profile, qint64 revision, const QString &eventId) {
    // Only a newer profile than the one the details came from, so a relay
    // sending an old one cannot bring back what the author has changed. Of
    // two from the same second the lower id wins, as NIP-01 says. The title
    // is replaced when it is a placeholder or an earlier profile's name,
    // never when the user brought it along from OPML.
    StoreQuery query(m_db);
    query.prepare(QStringLiteral(
        "UPDATE feeds SET"
        " title = CASE WHEN (title = '' OR title = url OR title = profile_title) AND ? <> '' THEN ? ELSE title END,"
        " profile_title = CASE WHEN (title = '' OR title = url OR title = profile_title) AND ? <> ''"
        " THEN ? ELSE profile_title END,"
        " site_url = ?, description = ?, profile_revision = ?, profile_event_id = ?"
        " WHERE id = ? AND (profile_revision IS NULL OR profile_revision < ?"
        " OR (profile_revision = ? AND (profile_event_id IS NULL OR profile_event_id > ?)))"));
    for (int i = 0; i < 4; ++i)
        query.addBindValue(profile.title);
    query.addBindValue(profile.siteUrl);
    query.addBindValue(profile.description);
    query.addBindValue(revision);
    query.addBindValue(eventId);
    query.addBindValue(id);
    query.addBindValue(revision);
    query.addBindValue(revision);
    query.addBindValue(eventId);
    return query.exec() || fail(query.lastError().text());
}

bool Store::setRelayHints(qint64 id, const QStringList &relays) {
    StoreQuery query(m_db);
    // NULL for none, otherwise a JSON array.
    QVariant hints(QMetaType::fromType<QString>());
    if (!relays.isEmpty())
        hints = jsonText(QJsonDocument(QJsonArray::fromStringList(relays)));
    query.prepare(QStringLiteral("UPDATE feeds SET relay_hints = ? WHERE id = ?"));
    query.addBindValue(hints);
    query.addBindValue(id);
    return query.exec() || fail(query.lastError().text());
}

bool Store::setFeedTags(qint64 id, const QStringList &tags) {
    StoreQuery query(m_db);
    QVariant value(QMetaType::fromType<QString>());
    if (!tags.isEmpty())
        value = jsonText(QJsonDocument(QJsonArray::fromStringList(tags)));
    query.prepare(QStringLiteral("UPDATE feeds SET tags = ? WHERE id = ?"));
    query.addBindValue(value);
    query.addBindValue(id);
    return query.exec() || fail(query.lastError().text());
}

bool Store::tagImportedFeeds(const QList<ImportedTags> &tags, int *tagged) {
    if (tagged)
        *tagged = 0;
    QList<qint64> ids;
    QHash<qint64, QStringList> cleaned;
    qsizetype budget = maxImportedTagBytes;
    int count = 0;
    // A string's bytes in the subscription list's content, quoted and
    // escaped once there and again in the event.
    const auto listBytes = [](const QString &text) {
        return NostrEvent::jsonString(QString::fromUtf8(NostrEvent::jsonString(text))).size() - 2;
    };
    for (const auto &[id, url, candidates] : tags) {
        // Each one checked on its own as parseTagList() checks a new one,
        // so the cost of a candidate is its own length.
        QStringList kept;
        QSet<QString> seen, names;
        qsizetype cost = 0;
        int examined = 0;
        for (const QString &candidate : candidates) {
            if (kept.size() >= Sync::maxTagsPerFeed || examined++ >= Opml::maxTagsPerOutline)
                break;
            const QString tag = Sync::typedTag(candidate);
            if (tag.isEmpty() || seen.contains(tag) || !Sync::tagProblem(tag).isEmpty())
                continue;
            const QString name = Sync::tagName(tag);
            if (names.contains(name))
                continue;
            seen.insert(tag);
            names.insert(name);
            kept << tag;
            // With its comma in the feed's array.
            cost += listBytes(tag) + 1;
        }
        if (kept.isEmpty())
            continue;
        // The feed's entry in the list's tags: its URL as the key, the
        // colon, the brackets, and its comma.
        cost += listBytes(url) + 4;
        if (cost > budget)
            break;
        budget -= cost;
        ids << id;
        cleaned.insert(id, kept);
        count += kept.size();
    }
    if (cleaned.isEmpty())
        return true;
    const SyncAccount account = syncAccount();
    if (!m_error.isEmpty())
        return false;
    const auto before = organization(ids, {});
    if (!before)
        return false;
    for (const qint64 id : std::as_const(ids))
        if (!setFeedTags(id, cleaned.value(id)))
            return false;
    const auto after = organization(ids, {});
    if (!after || !markSubscriptionsEdited(account.pubkey, *before, *after))
        return false;
    if (tagged)
        *tagged = count;
    return true;
}

bool Store::placeFeed(qint64 id, const QString &name) {
    const qint64 category = categoryId(name);
    if (category < 0)
        return false;
    StoreQuery query(m_db);
    query.prepare(QStringLiteral("UPDATE feeds SET category_id = ? WHERE id = ?"));
    query.addBindValue(category ? QVariant(category) : QVariant(QMetaType::fromType<qint64>()));
    query.addBindValue(id);
    return query.exec() || fail(query.lastError().text());
}

bool Store::replaceCategoryStyles(const QHash<QString, CategoryStyle> &styles, bool *wrote) {
    if (wrote)
        *wrote = false;
    StoreQuery query(m_db);
    // A category whose style was changed here keeps it until it goes out.
    if (!query.exec(QStringLiteral("SELECT id, name, color, icon FROM categories WHERE style_edit IS NULL")))
        return fail(query.lastError().text());
    QHash<qint64, CategoryStyle> changed;
    while (query.next()) {
        // An OPML import keeps a name as its file had it, which a list names
        // cleaned, as a sync import files it.
        const CategoryStyle style = styles.value(FeedParser::cleanText(query.value(1).toString()));
        if (style.color != query.value(2).toString() || style.icon != query.value(3).toString())
            changed.insert(query.value(0).toLongLong(), style);
    }
    if (query.lastError().isValid())
        return fail(query.lastError().text());
    query.finish();
    const auto orNull = [](const QString &text) {
        return text.isEmpty() ? QVariant(QMetaType::fromType<QString>()) : QVariant(text);
    };
    query.prepare(QStringLiteral("UPDATE categories SET color = ?, icon = ? WHERE id = ?"));
    for (auto it = changed.cbegin(); it != changed.cend(); ++it) {
        query.addBindValue(orNull(it->color));
        query.addBindValue(orNull(it->icon));
        query.addBindValue(it.key());
        if (!query.exec())
            return fail(query.lastError().text());
    }
    if (wrote)
        *wrote = !changed.isEmpty();
    return true;
}

bool Store::recordComplete(qint64 id, const QDateTime &time) {
    StoreQuery query(m_db);
    query.prepare(QStringLiteral("UPDATE feeds SET complete_at = ? WHERE id = ?"));
    query.addBindValue(time.toSecsSinceEpoch());
    query.addBindValue(id);
    return query.exec() || fail(query.lastError().text());
}

bool Store::setIncomplete(qint64 id, bool incomplete) {
    StoreQuery query(m_db);
    query.prepare(QStringLiteral("UPDATE feeds SET incomplete = ? WHERE id = ?"));
    query.addBindValue(incomplete ? 1 : 0);
    query.addBindValue(id);
    return query.exec() || fail(query.lastError().text());
}

bool Store::recordFetch(qint64 id, const QString &etag, const QString &lastModified, const QString &error) {
    StoreQuery query(m_db);
    if (error.isEmpty()) {
        query.prepare(QStringLiteral("UPDATE feeds SET etag = ?, last_modified = ?, last_error = NULL,"
                                     " last_fetched_at = ? WHERE id = ?"));
        query.addBindValue(etag.isEmpty() ? QVariant(QMetaType::fromType<QString>()) : QVariant(etag));
        query.addBindValue(lastModified.isEmpty() ? QVariant(QMetaType::fromType<QString>()) : QVariant(lastModified));
    } else {
        query.prepare(QStringLiteral("UPDATE feeds SET last_error = ?, last_fetched_at = ? WHERE id = ?"));
        query.addBindValue(error);
    }
    query.addBindValue(QDateTime::currentSecsSinceEpoch());
    query.addBindValue(id);
    return query.exec() || fail(query.lastError().text());
}

int Store::saveItems(qint64 feedId, const QList<ParsedItem> &items, int *markedRead) {
    if (markedRead)
        *markedRead = 0;
    if (!begin())
        return -1;
    const KeywordFilter::Rules *rules = compiledFilterRules();
    if (!rules) {
        rollback();
        return -1;
    }
    StoreQuery exists(m_db), upsert(m_db), version(m_db), replace(m_db), index(m_db), synced(m_db), rekey(m_db),
        rekeyedRead(m_db), legacy(m_db), rekeyed(m_db);
    synced.prepare(QStringLiteral("SELECT 1 FROM sync_read WHERE guid = ?"));
    // A row listed in windows1252_rekeyed already has the key of the text
    // it holds now, so it is not given another. Otherwise an item titled
    // "&eacute;’s", decoded as migration 15 keyed it, would take the row
    // "é&#146;s" gave the key of "é’s", and the update would write over it.
    rekey.prepare(QStringLiteral("UPDATE items SET guid = ? WHERE feed_id = ? AND guid = ?"
                                 " AND id NOT IN (SELECT id FROM windows1252_rekeyed)"));
    // Read on another device under the key a row is given, as the insert
    // below would have marked it had the article come under that key. Only
    // from unread to read, with no read time of this machine's and no
    // mark-read rule, as decodeStoredLatin1Entities() does for a row it
    // gives a new key.
    rekeyedRead.prepare(QStringLiteral("UPDATE items SET is_read = 1 WHERE feed_id = ? AND guid = ? AND is_read = 0"
                                       " AND EXISTS (SELECT 1 FROM sync_read WHERE guid = ?)"));
    legacy.prepare(QStringLiteral("SELECT 1 FROM items WHERE feed_id = ? AND guid = ?"
                                  " AND id <= (SELECT last_item FROM windows1252_rekey)"
                                  " AND id NOT IN (SELECT id FROM windows1252_rekeyed)"));
    rekeyed.prepare(QStringLiteral("INSERT OR IGNORE INTO windows1252_rekeyed (id) VALUES (?)"));
    exists.prepare(QStringLiteral("SELECT id, title, author, summary, content, address, url, filter_flags FROM items"
                                  " WHERE feed_id = ? AND guid = ?"));
    upsert.prepare(QStringLiteral(
        "INSERT INTO items (feed_id, guid, title, url, author, summary, content, published_at, created_at, address,"
        " revision, media_url, thumbnail_url, duration, is_read, read_at, filter_flags)"
        " VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ? OR EXISTS (SELECT 1 FROM sync_read WHERE guid = ?), ?, ?)"
        " ON CONFLICT(feed_id, guid) DO UPDATE SET title = excluded.title, url = excluded.url,"
        " author = excluded.author, summary = excluded.summary, content = excluded.content,"
        " published_at = COALESCE(excluded.published_at, items.published_at), media_url = excluded.media_url,"
        " thumbnail_url = excluded.thumbnail_url, duration = excluded.duration,"
        " filter_flags = excluded.filter_flags"));
    version.prepare(QStringLiteral(
        "SELECT id, revision, guid FROM items WHERE feed_id = ? AND address = ? ORDER BY revision DESC LIMIT 1"));
    // A newer version takes the older one's row, so the article keeps its
    // place and its read and starred flags.
    replace.prepare(QStringLiteral(
        "UPDATE items SET guid = ?, title = ?, url = ?, author = ?, summary = ?, content = ?,"
        " published_at = COALESCE(?, published_at), revision = ?, filter_flags = ? WHERE id = ?"));
    auto failed = [this](StoreQuery &query) {
        const QString message = query.lastError().text();
        rollback();
        fail(message);
        return -1;
    };
    auto indexFailed = [this] {
        const QString message = m_error;
        rollback();
        fail(message);
        return -1;
    };
    if (!prepareIndex(index)) {
        rollback();
        return -1;
    }
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    int added = 0, marked = 0;
    const auto outcome = [rules](const ParsedItem &item, const QString &address, const QString &body) {
        if (rules->isEmpty())
            return KeywordFilter::Outcome{};
        if (address.isEmpty())
            return rules->evaluate(item.title, body, item.author);
        return rules->evaluateLazily(
            item.title, [&] { return filterBody(item.summary, item.content, address, item.url); }, item.author);
    };
    // As SQLite keeps it, so the rules read the text the library has, here
    // and in every later pass over it.
    QList<ParsedItem> incoming = items;
    for (ParsedItem &item : incoming)
        for (QString *field : {&item.title, &item.url, &item.author, &item.summary, &item.content})
            *field = KeywordFilter::wellFormed(*field);
    // The keys an older readstr may have given each item
    // (windows1252LegacyKeys()), less those another item of this fetch has,
    // and the guid of the item that has each key, or an empty one when items
    // of different guids have it. Two articles of one fetch can have the
    // same older key ("Bulletin—" and "Bulletin…" both read as "Bulletin"),
    // and nothing tells which of them the row under it is, so neither takes
    // it. The guids of this fetch's items are collected when an item first
    // has an older key to look for.
    QList<QStringList> olderKeys(incoming.size());
    QHash<QString, QString> claimedBy;
    QSet<QString> fetchedGuids;
    for (qsizetype i = 0; i < incoming.size(); ++i) {
        QStringList older = windows1252LegacyKeys(incoming.at(i));
        if (older.isEmpty())
            continue;
        if (fetchedGuids.isEmpty())
            for (const ParsedItem &fetched : std::as_const(incoming))
                fetchedGuids.insert(fetched.guid);
        older.removeIf([&fetchedGuids](const QString &key) { return fetchedGuids.contains(key); });
        for (const QString &key : std::as_const(older)) {
            const auto claim = claimedBy.constFind(key);
            if (claim == claimedBy.cend())
                claimedBy.insert(key, incoming.at(i).guid);
            else if (*claim != incoming.at(i).guid)
                claimedBy[key].clear();
        }
        olderKeys[i] = older;
    }
    for (qsizetype i = 0; i < incoming.size(); ++i) {
        const ParsedItem &item = incoming.at(i);
        if (!item.address.isEmpty()) {
            version.addBindValue(feedId);
            version.addBindValue(item.address);
            if (!version.exec())
                return failed(version);
            if (version.next()) {
                const qint64 rowId = version.value(0).toLongLong();
                const qint64 revision = version.value(1).toLongLong();
                const QString guid = version.value(2).toString();
                version.finish();
                // An older or the same version, perhaps from a slower relay.
                // Of two from the same second the lower id wins, as NIP-01
                // says, so every reader settles on the same one.
                if (revision > item.revision || (revision == item.revision && guid <= item.guid))
                    continue;
                replace.addBindValue(item.guid);
                replace.addBindValue(item.title);
                replace.addBindValue(item.url);
                replace.addBindValue(item.author);
                replace.addBindValue(item.summary);
                replace.addBindValue(item.content);
                replace.addBindValue(timestamp(item.published));
                // The new version keeps the old one's read flag, so a rule
                // that marks read does not reach it.
                const QString body = searchBody(item.summary, item.content, item.address, item.url);
                replace.addBindValue(item.revision);
                replace.addBindValue(outcome(item, item.address, body).flags());
                replace.addBindValue(rowId);
                if (!replace.exec())
                    return failed(replace);
                if (!indexItem(index, rowId, item.title, item.author, body))
                    return indexFailed();
                continue;
            }
            version.finish();
        }
        exists.addBindValue(feedId);
        exists.addBindValue(item.guid);
        if (!exists.exec())
            return failed(exists);
        bool isNew = !exists.next();
        // Gives the row under the first of `oldKeys` the item's key, marks it
        // read if the last synced reads list has that key (rekeyedRead), and
        // reads that row in its place when one was found.
        const auto rekeyFrom = [&](const QStringList &oldKeys) {
            exists.finish();
            bool found = false;
            for (const QString &oldKey : oldKeys) {
                rekey.addBindValue(item.guid);
                rekey.addBindValue(feedId);
                rekey.addBindValue(oldKey);
                if (!rekey.exec()) {
                    failed(rekey);
                    return false;
                }
                found = rekey.numRowsAffected() > 0;
                if (found)
                    break;
            }
            if (found) {
                rekeyedRead.addBindValue(feedId);
                rekeyedRead.addBindValue(item.guid);
                rekeyedRead.addBindValue(item.guid);
                if (!rekeyedRead.exec()) {
                    failed(rekeyedRead);
                    return false;
                }
                exists.addBindValue(feedId);
                exists.addBindValue(item.guid);
                if (!exists.exec()) {
                    failed(exists);
                    return false;
                }
                isNew = !exists.next();
            }
            return true;
        };
        // Migration 15 keyed an item with no guid, id, or link by its title
        // with the newly known entity names decoded, but a feed that meant
        // such a name literally ("&amp;eacute;", or a plain-text title) keeps
        // sending it under its old key. Its row is found by the decoded key
        // and given the old one back, so the update below writes the literal
        // title to it rather than the article being added again.
        if (isNew && item.title.contains('&') && item.guid == FeedParser::fallbackGuid(item.title, item.content)) {
            const QString decoded =
                FeedParser::fallbackGuid(FeedParser::decodeAddedLatin1Entities(item.title), item.content);
            if (decoded != item.guid && !rekeyFrom({decoded}))
                return -1;
        }
        // An item that a readstr older than migration 19 read with a control
        // character for each reference from &#128; to &#159; in the feed's
        // XML has its row under the key it made of that reading. Its row is
        // found by that key and given the one the item has now, so the
        // update below writes the text read now to it rather than the
        // article being added again. A key another item of this fetch has is
        // that item's own row, which still lists it ("It s fine" beside
        // "It’s fine"), so it is not taken. Nor is a row added since the
        // migration, whose key no older readstr made. When more than one
        // row has one of the keys, or another item of this fetch has the
        // row's key too, nothing tells which is this article's, so none is
        // taken and the article is added beside them. A row given its key
        // here is not given another (windows1252_rekeyed).
        if (isNew) {
            QStringList stored;
            for (const QString &key : olderKeys.at(i)) {
                legacy.addBindValue(feedId);
                legacy.addBindValue(key);
                if (!legacy.exec())
                    return failed(legacy);
                if (legacy.next())
                    stored << key;
                legacy.finish();
            }
            if (stored.size() == 1 && claimedBy.value(stored.first()) == item.guid) {
                if (!rekeyFrom(stored))
                    return -1;
                if (!isNew) {
                    rekeyed.addBindValue(exists.value(0));
                    if (!rekeyed.exec())
                        return failed(rekeyed);
                }
            }
        }
        qint64 rowId = 0;
        // A refresh sends most items again as they were; only new or changed
        // text is indexed again, sparing the sanitizer. The URL counts too:
        // the sanitizer resolves relative images against it, so a new one
        // can bring an image's description into the index or take it out.
        bool textChanged = true;
        QString address = item.address;
        int flags = 0;
        if (!isNew) {
            rowId = exists.value(0).toLongLong();
            textChanged = exists.value(1).toString() != item.title || exists.value(2).toString() != item.author
                          || exists.value(3).toString() != item.summary
                          || exists.value(4).toString() != item.content || exists.value(6).toString() != item.url;
            // The upsert keeps the address the row has, which says how its
            // content reads.
            address = exists.value(5).toString();
            flags = exists.value(7).toInt();
        }
        exists.finish();
        QString body;
        bool markRead = false;
        if (textChanged) {
            body = searchBody(item.summary, item.content, address, item.url);
            const KeywordFilter::Outcome filtered = outcome(item, address, body);
            flags = filtered.flags();
            markRead = isNew && filtered.markRead;
        }
        // A new item the last synced reads list is read already: a rule
        // that would mark it read changes nothing, so it is neither counted
        // nor given a read time, and publishes nothing.
        if (markRead) {
            synced.addBindValue(item.guid);
            if (!synced.exec())
                return failed(synced);
            markRead = !synced.next();
            synced.finish();
        }
        upsert.addBindValue(feedId);
        upsert.addBindValue(item.guid);
        upsert.addBindValue(item.title);
        upsert.addBindValue(item.url);
        upsert.addBindValue(item.author);
        upsert.addBindValue(item.summary);
        upsert.addBindValue(item.content);
        upsert.addBindValue(timestamp(item.published));
        upsert.addBindValue(now);
        upsert.addBindValue(item.address.isEmpty() ? QVariant(QMetaType::fromType<QString>()) : QVariant(item.address));
        upsert.addBindValue(item.address.isEmpty() ? QVariant(QMetaType::fromType<qint64>()) : QVariant(item.revision));
        upsert.addBindValue(text(item.mediaUrl));
        upsert.addBindValue(text(item.thumbnailUrl));
        upsert.addBindValue(item.duration >= 0 ? QVariant(item.duration) : QVariant(QMetaType::fromType<double>()));
        upsert.addBindValue(markRead ? 1 : 0);
        upsert.addBindValue(item.guid);
        // Marked read here, so it is published with the user's own reads.
        upsert.addBindValue(markRead ? QVariant(now) : QVariant(QMetaType::fromType<qint64>()));
        upsert.addBindValue(flags);
        if (!upsert.exec())
            return failed(upsert);
        if (isNew)
            rowId = upsert.lastInsertId().toLongLong();
        if (textChanged && !indexItem(index, rowId, item.title, item.author, body))
            return indexFailed();
        // Only what a list can show is news: an article a rule hides is not.
        added += isNew && !(flags & KeywordFilter::Outcome::Hidden);
        marked += markRead;
    }
    // As Backend::markPending() would for a read the user made, so the
    // window publishes it, even after a headless refresh.
    if (marked > 0) {
        StoreQuery pending(m_db);
        pending.prepare(QStringLiteral(
            "UPDATE sync_account SET publish_pending = publish_pending | ? WHERE publish_reads = 1"));
        pending.addBindValue(publishBit(Sync::readStatusKind));
        if (!pending.exec())
            return failed(pending);
    }
    exists.finish();
    upsert.finish();
    version.finish();
    replace.finish();
    index.finish();
    synced.finish();
    rekey.finish();
    rekeyedRead.finish();
    rekeyed.finish();
    legacy.finish();
    if (!commit())
        return -1;
    if (markedRead)
        *markedRead = marked;
    return added;
}

namespace {
const char articleColumns[] =
    "SELECT i.id, i.feed_id, f.title, i.guid, i.title, i.url, i.author, i.summary, %1,"
    " i.published_at, i.is_read, i.is_starred, i.address, i.media_url, i.thumbnail_url, i.duration, f.url,"
    " i.filter_flags FROM items i JOIN feeds f ON f.id = i.feed_id";

Article articleFrom(const StoreQuery &query) {
    Article article;
    article.id = query.value(0).toLongLong();
    article.feedId = query.value(1).toLongLong();
    article.feedTitle = query.value(2).toString();
    article.guid = query.value(3).toString();
    article.title = query.value(4).toString();
    article.url = query.value(5).toString();
    article.author = query.value(6).toString();
    article.summary = query.value(7).toString();
    article.content = query.value(8).toString();
    if (!query.value(9).isNull())
        article.published = QDateTime::fromSecsSinceEpoch(query.value(9).toLongLong(), QTimeZone::UTC);
    article.read = query.value(10).toBool();
    article.starred = query.value(11).toBool();
    article.address = query.value(12).toString();
    article.mediaUrl = query.value(13).toString();
    article.thumbnailUrl = query.value(14).toString();
    if (!query.value(15).isNull())
        article.duration = query.value(15).toDouble();
    article.feedUrl = query.value(16).toString();
    article.highlighted = query.value(17).toInt() & KeywordFilter::Outcome::Highlighted;
    return article;
}

// Every spelling of a tag the feeds carry, for a filter of tags to find the
// others canonically equivalent to each of its own (scopeSql()); none for a
// filter of no tags. Should they not be read, the filter's tags match only as spelled,
// and the query they are read for fails as this one did, with its error.
QStringList storedTags(const QSqlDatabase &db, const ArticleFilter &filter) {
    QStringList tags;
    if (filter.tags.isEmpty())
        return tags;
    StoreQuery query(db);
    if (query.exec(QStringLiteral("SELECT DISTINCT t.value FROM feeds f, json_each(f.tags) t WHERE t.type = 'text'")))
        while (query.next())
            tags << query.value(0).toString();
    return tags;
}

// The conditions that keep a list to the filter's feeds, its feedId, its
// category, and its tags, which the open article (alsoId) is held to as
// well. `stored` is every spelling of a tag the feeds carry (storedTags()).
QString scopeSql(const ArticleFilter &filter, const QStringList &stored, QVariantList &values) {
    QString sql;
    if (filter.feedId) {
        sql += " AND i.feed_id = ?";
        values << filter.feedId;
    }
    if (!filter.category.isEmpty()) {
        // A name SQLite would be given as broken UTF-8 could match another
        // category's, so it matches none.
        if (Sync::hasLoneSurrogate(filter.category))
            return sql + QStringLiteral(" AND 0");
        sql += " AND i.feed_id IN (SELECT f.id FROM feeds f JOIN categories c ON c.id = f.category_id"
               " WHERE c.name = ?)";
        values << filter.category;
    }
    if (!filter.tags.isEmpty()) {
        // One feed lookup for the list, rather than one for each article,
        // which reads each feed's tags once against the tags wanted. Each
        // one wanted is any spelling a feed carries with the same NFC
        // (KeywordFilter::canonicalComposition()): an imported or renamed
        // tag is stored in NFC, and a view, or a feed tagged elsewhere, can
        // have the same tag with its accent apart, which no one can tell
        // from it. Spellings that differ otherwise, in case or spaces, are
        // other tags, as the web app has them. They are bound as one JSON
        // object, of each spelling to its NFC, so no count of them meets
        // SQLite's cap on parameters. A feed carries
        // every tag when as many distinct ones are among its spellings as
        // are wanted, which a tag it or the filter lists twice, or in two
        // spellings, does not change; json_each() gives NULL tags no rows. A
        // tag no feed can carry (Sync::storableTag()) is never bound, as
        // older SQLite could match it as another: wanted with the others,
        // it leaves no feed, and as one spelling of many, it is passed over;
        // nor does it bring in the spellings equivalent to it. NFC is put
        // only to tags storableTag() takes, which are short, and have no
        // half of a surrogate pair.
        QJsonObject spellings;
        QSet<QString> names;
        bool uncarried = false;
        for (const QString &tag : filter.tags) {
            if (!Sync::storableTag(tag)) {
                uncarried = true;
            } else {
                const QString name = KeywordFilter::canonicalComposition(tag);
                spellings.insert(tag, name);
                names.insert(name);
            }
        }
        if (spellings.isEmpty() || (uncarried && !filter.anyTag))
            return sql + QStringLiteral(" AND 0");
        for (const QString &tag : stored)
            if (!spellings.contains(tag) && Sync::storableTag(tag))
                if (const QString name = KeywordFilter::canonicalComposition(tag); names.contains(name))
                    spellings.insert(tag, name);
        // The spellings are put in a table of their own, read in that order,
        // so SQLite looks each of a feed's tags up in an index it builds on
        // them, rather than reading them all for every tag of every feed.
        sql += " AND i.feed_id IN (WITH w(key, value) AS MATERIALIZED (SELECT key, value FROM json_each(?))"
               " SELECT f.id FROM feeds f CROSS JOIN json_each(f.tags) t CROSS JOIN w WHERE t.value = w.key";
        values << jsonText(QJsonDocument(spellings));
        if (!filter.anyTag && names.size() > 1) {
            sql += " GROUP BY f.id HAVING COUNT(DISTINCT w.value) = ?";
            values << names.size();
        }
        sql += ')';
    }
    return sql;
}

// The WHERE conditions a filter adds, after "WHERE 1". An item a filter
// rule hides is never in a view.
QString filterSql(const ArticleFilter &filter, const QStringList &stored, QVariantList &values) {
    QString sql = QStringLiteral(" AND " NOT_HIDDEN("i.")) + scopeSql(filter, stored, values);
    QStringList only;
    if (filter.unreadOnly)
        only << QStringLiteral("i.is_read = 0");
    if (filter.starredOnly)
        only << QStringLiteral("i.is_starred = 1");
    if (filter.readOnly)
        only << QStringLiteral("i.is_read = 1");
    if (only.isEmpty())
        return sql;
    if (!filter.alsoId)
        return sql + " AND " + only.join(" AND ");
    values << filter.alsoId;
    return sql + " AND ((" + only.join(" AND ") + ") OR i.id = ?)";
}

// The join a search adds, which gives each match its score, s.score.
QString searchJoinSql(const QString &match) {
    return match.isEmpty() ? QString()
                           : QStringLiteral(" JOIN (SELECT rowid AS id, %1 AS score FROM items_fts"
                                            " WHERE items_fts MATCH ?) s ON s.id = i.id")
                                 .arg(QLatin1String(searchScore));
}

// A search lists the best matches first, and newest (or oldest) first among
// equally good ones.
QString orderSql(const ArticleFilter &filter, bool searching) {
    const QLatin1String direction = filter.oldestFirst ? QLatin1String(" ASC") : QLatin1String(" DESC");
    return QStringLiteral(" ORDER BY ") + (searching ? QStringLiteral("s.score, ") : QString())
           + QStringLiteral("COALESCE(i.published_at, i.created_at)") + direction + QStringLiteral(", i.id")
           + direction;
}

bool byWords(const ArticleFilter &filter) { return !filter.includeWords.isEmpty() || !filter.excludeWords.isEmpty(); }

// What a saved view's words are looked for in besides the title, summary,
// and author: the text without its markup, as the web app strips the tags
// before it looks. Both ways here, and matchingForm() after them, take time
// that grows linearly with the text, since a view reads it for each article
// it passes; the sanitizer, which the search index and the filter rules
// read through, would cost more than the whole list. An inline tag parts no
// word, as in the reader and searchBody(), so `pro<b>gram</b>ming` holds
// "programming".
QString wordsBody(const Article &article) {
    if (article.content.isEmpty())
        return {};
    if (!article.address.isEmpty())
        return matchingForm(FeedParser::decodeEntities(withoutLinkTargets(article.content)));
    return matchingForm(FeedParser::plainText(article.content, FeedParser::InlineTags::Join));
}
}

bool Store::matchesWords(const ArticleFilter &filter, const Article &article) {
    if (!byWords(filter))
        return true;
    std::optional<QString> body;
    // The text and the words are read alike, in their matchingForm(), as
    // the search reads them. The copies share the article's text unless it
    // has a character that form changes.
    const QString title = matchingForm(article.title), author = matchingForm(article.author),
                  summary = matchingForm(article.summary);
    const auto holds = [&](const QString &given, bool inSummary) {
        // A word of only invisible characters, or of symbols read as spaces
        // only, is no text to look for.
        const QString word = KeywordFilter::matchingPattern(given);
        if (word.isEmpty())
            return false;
        for (const QString *field : {&title, &author})
            if (field->contains(word, Qt::CaseInsensitive))
                return true;
        if (inSummary && summary.contains(word, Qt::CaseInsensitive))
            return true;
        if (!body)
            body = wordsBody(article);
        return body->contains(word, Qt::CaseInsensitive);
    };
    // The web app looks in the title, text, and author. Words to include
    // are looked for in the summary too, where a feed that gives no text
    // has all of it, which can only list more here; mute words are not, so
    // nothing the web app lists is hidden here.
    if (!filter.includeWords.isEmpty()
        && std::none_of(filter.includeWords.begin(), filter.includeWords.end(),
                        [&](const QString &word) { return holds(word, true); }))
        return false;
    return std::none_of(filter.excludeWords.begin(), filter.excludeWords.end(),
                        [&](const QString &word) { return holds(word, false); });
}

QList<Article> Store::articlesByWords(const ArticleFilter &filter, const QString &match, bool *scanCapped,
                                     QList<qint64> *scannedIds) {
    // SQL cannot read text past its markup, so the words are looked for
    // here: the list is read in order until it has `limit` articles that
    // hold them, or maxScanned are read. Keeping each view's match per
    // article, as filter_flags keeps the rules', is the way past that bound.
    const QString searchJoin = searchJoinSql(match);
    const QStringList stored = storedTags(m_db, filter);
    ArticleFilter rest = filter;
    rest.alsoId = 0;
    // Each article's place in the order too, to put alsoId in its own.
    // The ordered list leaves the text out, so a sort reads none of it;
    // each article's is read on its own, only when it is looked at.
    const auto withPlace = [&match](const char *content) {
        QString columns = QString::fromLatin1(articleColumns).arg(QLatin1String(content));
        columns.insert(columns.indexOf(QLatin1String(" FROM items i")),
                       QStringLiteral(", COALESCE(i.published_at, i.created_at), %1")
                           .arg(match.isEmpty() ? QLatin1String("0") : QLatin1String("s.score")));
        return columns;
    };
    const QString columns = withPlace("i.content");
    struct Place {
        double score = 0;
        qint64 date = 0;
        qint64 id = 0;
    };
    const auto placeOf = [](const StoreQuery &query) {
        return Place{query.value(19).toDouble(), query.value(18).toLongLong(), query.value(0).toLongLong()};
    };
    const auto before = [&filter](const Place &a, const Place &b) {
        if (a.score != b.score)
            return a.score < b.score;
        if (a.date != b.date)
            return filter.oldestFirst ? a.date < b.date : a.date > b.date;
        return filter.oldestFirst ? a.id < b.id : a.id > b.id;
    };
    QVariantList values;
    if (!match.isEmpty())
        values << match;
    QList<Article> result;
    QList<Place> places;
    QString sql = withPlace("NULL") + searchJoin + " WHERE 1" + filterSql(rest, stored, values);
    // Looked up on its own below, so it never counts against maxScanned.
    if (filter.alsoId) {
        sql += " AND i.id <> ?";
        values << filter.alsoId;
    }
    StoreQuery query(m_db);
    query.setForwardOnly(true);
    query.prepare(sql + orderSql(filter, !match.isEmpty()));
    for (const QVariant &value : std::as_const(values))
        query.addBindValue(value);
    if (!query.exec()) {
        fail(query.lastError().text());
        return {};
    }
    StoreQuery body(m_db);
    body.setForwardOnly(true);
    body.prepare(QStringLiteral("SELECT content FROM items WHERE id = ?"));
    QList<qint64> scanned;
    while ((filter.limit <= 0 || result.size() < filter.limit) && query.next()) {
        if (filter.maxScanned > 0 && scanned.size() >= filter.maxScanned) {
            if (scanCapped)
                *scanCapped = true;
            if (scannedIds)
                *scannedIds = scanned;
            break;
        }
        scanned << query.value(0).toLongLong();
#ifdef READSTR_TESTS
        if (wordsReadHook)
            wordsReadHook();
#endif
        Article article = articleFrom(query);
        body.addBindValue(article.id);
        if (!body.exec()) {
            fail(body.lastError().text());
            return {};
        }
        if (body.next())
            article.content = body.value(0).toString();
        body.finish();
        if (!matchesWords(filter, article))
            continue;
        if (!filter.withContent)
            article.content.clear();
        result << article;
        places << placeOf(query);
    }
    if (query.lastError().isValid()) {
        fail(query.lastError().text());
        return {};
    }
    query.finish();
    if (!filter.alsoId)
        return result;
    // As in the other lists: past the limit and the read state, but still
    // within feedId and a search, unless a rule hides it, and here only
    // when it holds the words.
    values.clear();
    if (!match.isEmpty())
        values << match;
    values << filter.alsoId;
    sql = columns + searchJoin + " WHERE i.id = ? AND " NOT_HIDDEN("i.") + scopeSql(filter, stored, values);
    query.prepare(sql);
    for (const QVariant &value : std::as_const(values))
        query.addBindValue(value);
    if (!query.exec()) {
        fail(query.lastError().text());
        return {};
    }
    if (query.next()) {
        Article article = articleFrom(query);
        if (matchesWords(filter, article)) {
            const Place place = placeOf(query);
            qsizetype at = 0;
            while (at < places.size() && !before(place, places.at(at)))
                ++at;
            if (!filter.withContent)
                article.content.clear();
            result.insert(at, article);
        }
    }
    if (query.lastError().isValid()) {
        fail(query.lastError().text());
        return {};
    }
    return result;
}

QList<Article> Store::articles(const ArticleFilter &filter, bool *scanCapped, QList<qint64> *scannedIds) {
    m_error.clear();
    if (scanCapped)
        *scanCapped = false;
    if (scannedIds)
        scannedIds->clear();
    const QString match = matchExpression(filter.query);
    if (byWords(filter))
        return articlesByWords(filter, match, scanCapped, scannedIds);
    const QStringList stored = storedTags(m_db, filter);
    QVariantList values;
    const QString searchJoin = searchJoinSql(match);
    const QString order = orderSql(filter, !match.isEmpty());
    QString sql = QString::fromLatin1(articleColumns).arg(filter.withContent ? "i.content" : "NULL") + searchJoin;
    if (!match.isEmpty())
        values << match;
    if (!filter.alsoId) {
        sql += " WHERE 1" + filterSql(filter, stored, values) + order + " LIMIT ?";
        values << (filter.limit > 0 ? filter.limit : -1);
    } else {
        // The limit applies to the rest, so the open article is listed even
        // when it is older than every one of them, still within feedId (and
        // the search, which the join outside holds it to).
        ArticleFilter rest = filter;
        rest.alsoId = 0;
        if (!match.isEmpty())
            values << match;
        sql += " WHERE i.id IN (SELECT id FROM (SELECT i.id FROM items i" + searchJoin + " WHERE 1"
               + filterSql(rest, stored, values) + " AND i.id <> ?" + order
               + " LIMIT ?) UNION SELECT i.id FROM items i WHERE i.id = ? AND " NOT_HIDDEN("i.");
        values << filter.alsoId << (filter.limit > 0 ? filter.limit : -1) << filter.alsoId;
        sql += scopeSql(filter, stored, values) + ')' + order;
    }

    QList<Article> result;
    StoreQuery query(m_db);
    query.prepare(sql);
    for (const QVariant &value : values)
        query.addBindValue(value);
    if (!query.exec()) {
        fail(query.lastError().text());
        return result;
    }
    while (query.next())
        result << articleFrom(query);
    if (query.lastError().isValid()) {
        fail(query.lastError().text());
        return {};
    }
    return result;
}

std::optional<Article> Store::article(qint64 id) {
    StoreQuery query(m_db);
    query.prepare(QString::fromLatin1(articleColumns).arg("i.content") + " WHERE i.id = ?");
    query.addBindValue(id);
    if (!query.exec()) {
        fail(query.lastError().text());
        return std::nullopt;
    }
    if (!query.next()) {
        fail(QStringLiteral("no article with id %1").arg(id));
        return std::nullopt;
    }
    return articleFrom(query);
}

std::optional<LibraryCounts> Store::counts() {
    StoreQuery query(m_db);
    // Hidden items count for none of them but the last id, which bounds
    // marking a view read.
    if (!query.exec(QStringLiteral("SELECT COALESCE(SUM(" NOT_HIDDEN("") "), 0),"
                                   " COALESCE(SUM(is_read = 0 AND " NOT_HIDDEN("") "), 0),"
                                   " (SELECT COUNT(*) FROM items WHERE is_starred = 1 AND " NOT_HIDDEN("") "),"
                                   " COALESCE(MAX(id), 0) FROM items"))
        || !query.next()) {
        fail(query.lastError().text());
        return std::nullopt;
    }
    return LibraryCounts{query.value(0).toInt(), query.value(1).toInt(), query.value(2).toInt(),
                         query.value(3).toLongLong()};
}

int Store::markRead(const ArticleFilter &filter, qint64 upToId, QList<ReadChange> *changes, qsizetype maxChanges,
                    bool *overflow) {
    if (overflow)
        *overflow = false;
    // A search marks only its matches read, as only they are in the view.
    const QString match = matchExpression(filter.query);
    const auto whereFor = [&](QVariantList &values) {
        QString where = QStringLiteral(" WHERE i.is_read = 0 AND i.id <= ?")
                        + filterSql(filter, storedTags(m_db, filter), values);
        if (!match.isEmpty()) {
            where += QStringLiteral(" AND i.id IN (SELECT rowid FROM items_fts WHERE items_fts MATCH ?)");
            values << match;
        }
        return where;
    };
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    if (byWords(filter))
        return markReadByWords(filter, upToId, whereFor, now, changes, maxChanges, overflow);
    QVariantList values;
    QString where;
    const auto mark = [&] {
        StoreQuery query(m_db);
        query.prepare(QStringLiteral("UPDATE items AS i SET is_read = 1, read_at = ?") + where);
        query.addBindValue(now);
        query.addBindValue(upToId);
        for (const QVariant &value : std::as_const(values))
            query.addBindValue(value);
        if (!query.exec())
            return fail(query.lastError().text()), -1;
        return query.numRowsAffected();
    };
#ifdef READSTR_TESTS
    if (markBeginHook)
        markBeginHook();
#endif
    // The view's tags are read in the transaction that marks its articles,
    // under the write lock: another connection may give a feed of the view
    // another spelling of a tag with the same NFC before it begins, which
    // tags read earlier would miss.
    int marked = -1;
    if (!changes) {
        const bool ok = transaction([&] {
            where = whereFor(values);
            marked = mark();
            return marked >= 0;
        });
        return ok ? marked : -1;
    }
    // Listed and marked in one transaction, so the list is exactly what
    // was marked.
    QList<ReadChange> found;
    bool tooMany = false;
    const bool ok = transaction([&] {
        where = whereFor(values);
        StoreQuery query(m_db);
        query.setForwardOnly(true);
        query.prepare(QStringLiteral("SELECT i.id, i.read_at FROM items AS i") + where);
        query.addBindValue(upToId);
        for (const QVariant &value : std::as_const(values))
            query.addBindValue(value);
        if (!query.exec())
            return fail(query.lastError().text());
        while (query.next()) {
            if (found.size() >= maxChanges) {
                tooMany = true;
                found = {};
                break;
            }
            ReadChange change{query.value(0).toLongLong(), {false, std::nullopt}, {true, now}};
            if (!query.value(1).isNull())
                change.before.readAt = query.value(1).toLongLong();
            found << change;
        }
        if (query.lastError().isValid())
            return fail(query.lastError().text());
        query.finish();
        marked = mark();
        return marked >= 0;
    });
    if (!ok)
        return -1;
    *changes << found;
    if (overflow)
        *overflow = tooMany;
    return marked;
}

int Store::markReadByWords(const ArticleFilter &filter, qint64 upToId,
                           const std::function<QString(QVariantList &)> &where, qint64 now,
                           QList<ReadChange> *changes, qsizetype maxChanges, bool *overflow) {
    // The view's tags, the articles to look at and which of them hold the
    // words, all from one snapshot of the library, so the articles are
    // looked for as the tags were read: another connection may give a feed
    // of the view another spelling of a tag with the same NFC meanwhile,
    // which the tags read would miss. Under WAL a read transaction keeps no
    // writer waiting, so other connections write meanwhile; only those a
    // capped list read, when it was capped.
    {
        StoreQuery query(m_db);
        if (!query.exec(QStringLiteral("BEGIN")))
            return fail(query.lastError().text()), -1;
    }
    QList<qint64> candidates;
    QVariantList values;
    QString scope;
    // Each article as it is now, which the words are looked for in as
    // articles() looks for them, still held to all the view's other rules.
    StoreQuery text(m_db);
    const auto prepare = [&] {
        text.setForwardOnly(true);
        text.prepare(QStringLiteral("SELECT i.read_at, i.title, i.summary, i.author, i.content, i.address"
                                    " FROM items AS i")
                     + scope + QStringLiteral(" AND i.id = ?"));
    };
    // Whether the article `id` is still in the view and holds the words.
    const auto holds = [&](qint64 id, std::optional<qint64> *readAt) {
        text.addBindValue(upToId);
        for (const QVariant &value : values)
            text.addBindValue(value);
        text.addBindValue(id);
        if (!text.exec())
            return std::optional<bool>{};
        if (!text.next())
            return std::optional<bool>{false};
        Article article;
        article.title = text.value(1).toString();
        article.summary = text.value(2).toString();
        article.author = text.value(3).toString();
        article.content = text.value(4).toString();
        article.address = text.value(5).toString();
        if (readAt && !text.value(0).isNull())
            *readAt = text.value(0).toLongLong();
        text.finish();
        return std::optional<bool>{matchesWords(filter, article)};
    };
    QList<qint64> ids;
    const auto scan = [&] {
        scope = where(values);
#ifdef READSTR_TESTS
        if (wordsScopeHook)
            wordsScopeHook();
#endif
        {
            const QSet<qint64> scanned(filter.scannedIds.cbegin(), filter.scannedIds.cend());
            StoreQuery query(m_db);
            query.setForwardOnly(true);
            query.prepare(QStringLiteral("SELECT i.id FROM items AS i") + scope);
            query.addBindValue(upToId);
            for (const QVariant &value : std::as_const(values))
                query.addBindValue(value);
            if (!query.exec())
                return fail(query.lastError().text());
            // The open article is looked up apart from the capped scan, so it
            // is never in `scanned`, though the list shows it when it holds
            // the words.
            while (query.next())
                if (const qint64 id = query.value(0).toLongLong();
                    scanned.isEmpty() || scanned.contains(id) || (filter.alsoId && id == filter.alsoId))
                    candidates << id;
            if (query.lastError().isValid())
                return fail(query.lastError().text());
        }
        prepare();
        for (const qint64 id : std::as_const(candidates)) {
            const std::optional<bool> match = holds(id, nullptr);
            if (!match)
                return fail(text.lastError().text());
            if (*match)
                ids << id;
        }
        return true;
    };
    bool read = false;
    try {
        read = scan();
    } catch (...) {
        // Otherwise the snapshot stays open until this connection closes,
        // and the next begin() on it fails.
        rollback();
        throw;
    }
    text.finish();
    if (!read) {
        rollback();
        return -1;
    }
    if (!commit())
        return -1;
#ifdef READSTR_TESTS
    if (filterWriteHook)
        filterWriteHook();
#endif
    // Then marked in one short transaction, each only if it is still in
    // the view and holds the words, as a refresh may have changed its
    // text since, its read time before read there, so the list is exactly
    // what was marked.
    QList<ReadChange> found;
    bool tooMany = false;
    int marked = 0;
    const bool ok = transaction([&] {
        // The view's tags matched again as the feeds carry them now: another
        // connection may have since given a feed of the view one in another
        // spelling with the same NFC, which the scope read before would miss.
        values.clear();
        scope = where(values);
        prepare();
        StoreQuery write(m_db);
        write.prepare(QStringLiteral("UPDATE items SET is_read = 1, read_at = ? WHERE id = ?"));
        for (const qint64 id : std::as_const(ids)) {
            ReadChange change{id, {false, std::nullopt}, {true, now}};
            const std::optional<bool> match = holds(id, &change.before.readAt);
            if (!match)
                return fail(text.lastError().text());
            if (!*match)
                continue;
            write.addBindValue(now);
            write.addBindValue(id);
            if (!write.exec())
                return fail(write.lastError().text());
            ++marked;
            if (!changes || tooMany)
                continue;
            if (found.size() >= maxChanges) {
                tooMany = true;
                found = {};
                continue;
            }
            found << change;
        }
        return true;
    });
    if (!ok)
        return -1;
    if (changes)
        *changes << found;
    if (overflow)
        *overflow = tooMany;
    return marked;
}

std::optional<ReadState> Store::readState(qint64 articleId) {
    StoreQuery query(m_db);
    query.prepare(QStringLiteral("SELECT is_read, read_at FROM items WHERE id = ?"));
    query.addBindValue(articleId);
    if (!query.exec()) {
        fail(query.lastError().text());
        return std::nullopt;
    }
    if (!query.next()) {
        fail(QStringLiteral("no article with id %1").arg(articleId));
        return std::nullopt;
    }
    ReadState state{query.value(0).toBool(), std::nullopt};
    if (!query.value(1).isNull())
        state.readAt = query.value(1).toLongLong();
    return state;
}

namespace {
const char readStateUpdate[] = "UPDATE items SET is_read = ?, read_at = ? WHERE id = ?";

// Runs `query`, prepared from readStateUpdate, for one article: how many
// rows it changed, or -1.
int writeReadState(StoreQuery &query, qint64 articleId, const ReadState &state) {
    query.addBindValue(state.read ? 1 : 0);
    query.addBindValue(state.readAt ? QVariant(*state.readAt) : QVariant(QMetaType::fromType<qint64>()));
    query.addBindValue(articleId);
    return query.exec() ? query.numRowsAffected() : -1;
}
}

bool Store::setReadState(qint64 articleId, const ReadState &state) {
    StoreQuery query(m_db);
    query.prepare(QString::fromLatin1(readStateUpdate));
    const int changed = writeReadState(query, articleId, state);
    if (changed < 0)
        return fail(query.lastError().text());
    return changed == 1 || fail(QStringLiteral("no article with id %1").arg(articleId));
}

int Store::restoreReadStates(const QList<ReadChange> &changes, bool undo) {
    int found = 0;
    const bool ok = transaction([&] {
        StoreQuery query(m_db);
        query.prepare(QString::fromLatin1(readStateUpdate));
        for (const ReadChange &change : changes) {
            const int changed = writeReadState(query, change.id, undo ? change.before : change.after);
            if (changed < 0)
                return fail(query.lastError().text());
            found += changed;
        }
        return true;
    });
    return ok ? found : -1;
}

bool Store::setFlag(const char *column, qint64 articleId, bool value) {
    StoreQuery query(m_db);
    query.prepare(QStringLiteral("UPDATE items SET %1 = ? WHERE id = ?").arg(QLatin1String(column)));
    query.addBindValue(value ? 1 : 0);
    query.addBindValue(articleId);
    if (!query.exec())
        return fail(query.lastError().text());
    return query.numRowsAffected() == 1 || fail(QStringLiteral("no article with id %1").arg(articleId));
}

bool Store::setRead(qint64 articleId, bool read) {
    StoreQuery query(m_db);
    query.prepare(QStringLiteral("UPDATE items SET is_read = ?, read_at = ? WHERE id = ?"));
    query.addBindValue(read ? 1 : 0);
    query.addBindValue(read ? QVariant(QDateTime::currentSecsSinceEpoch()) : QVariant(QMetaType::fromType<qint64>()));
    query.addBindValue(articleId);
    if (!query.exec())
        return fail(query.lastError().text());
    return query.numRowsAffected() == 1 || fail(QStringLiteral("no article with id %1").arg(articleId));
}
bool Store::setStarred(qint64 articleId, bool starred) { return setFlag("is_starred", articleId, starred); }

bool Store::setRead(qint64 articleId, bool read, ReadChange *change) {
    return transaction([&] {
        const auto before = readState(articleId);
        if (!before || !setRead(articleId, read))
            return false;
        const auto after = readState(articleId);
        if (!after)
            return false;
        *change = {articleId, *before, *after};
        return true;
    });
}

bool Store::setStarred(qint64 articleId, bool starred, bool *was) {
    return transaction([&] {
        StoreQuery query(m_db);
        query.prepare(QStringLiteral("SELECT is_starred FROM items WHERE id = ?"));
        query.addBindValue(articleId);
        if (!query.exec())
            return fail(query.lastError().text());
        if (!query.next())
            return fail(QStringLiteral("no article with id %1").arg(articleId));
        *was = query.value(0).toBool();
        query.finish();
        return setStarred(articleId, starred);
    });
}

SyncAccount Store::syncAccount() {
    m_error.clear();
    SyncAccount account;
    StoreQuery query(m_db);
    if (!query.exec(QStringLiteral(
            "SELECT npub, pubkey, relay_hints, synced_at, publish_reads, publish_confirmed, publish_pending,"
            " (SELECT views_edits FROM saved_views_owner WHERE id = 1),"
            " (SELECT edits FROM subscriptions_owner WHERE id = 1),"
            " " ANY_PENDING_EDIT
            " FROM sync_account WHERE id = 1"))) {
        fail(query.lastError().text());
        return account;
    }
    if (query.next()) {
        account.npub = query.value(0).toString();
        account.pubkey = query.value(1).toString();
        account.relays = QJsonDocument::fromJson(query.value(2).toString().toUtf8()).toVariant().toStringList();
        if (!query.value(3).isNull())
            account.syncedAt = QDateTime::fromSecsSinceEpoch(query.value(3).toLongLong(), QTimeZone::UTC);
        account.publishReads = query.value(4).toBool();
        account.publishConfirmed = query.value(5).toBool();
        // The marks say whether a change to the categories or tags waits,
        // so the bit holds exactly while one does.
        account.publishPending =
            (query.value(6).toInt() & ~subscriptionsEditedBit) | (query.value(9).toBool() ? subscriptionsEditedBit : 0);
        account.viewsEdits = query.value(7).toLongLong();
        account.subscriptionsEdits = query.value(8).toLongLong();
    }
    query.finish();
    if (account.pubkey.isEmpty())
        return account;
    if (!query.exec(QStringLiteral("SELECT d_tag, created_at, event_id FROM sync_applied"))) {
        fail(query.lastError().text());
        return {};
    }
    while (query.next()) {
        account.applied.insert(query.value(0).toString(), query.value(1).toLongLong());
        account.appliedIds.insert(query.value(0).toString(), query.value(2).toString());
    }
    return account;
}

std::optional<bool> Store::savedViewsOfAnother(const QString &pubkey) {
    m_error.clear();
    StoreQuery query(m_db);
    query.prepare(QStringLiteral("SELECT 1 FROM saved_views_owner o WHERE o.pubkey <> '' AND o.pubkey <> ?"
                                 " AND EXISTS (SELECT 1 FROM saved_views)"));
    query.addBindValue(pubkey);
    if (!query.exec()) {
        fail(query.lastError().text());
        return std::nullopt;
    }
    return query.next();
}

std::optional<bool> Store::subscriptionEditsOfAnother(const QString &pubkey) {
    m_error.clear();
    StoreQuery query(m_db);
    query.prepare(QStringLiteral("SELECT 1 FROM subscriptions_owner WHERE id = 1 AND pubkey <> '' AND pubkey <> ?"
                                 " AND " ANY_PENDING_EDIT));
    query.addBindValue(pubkey);
    if (!query.exec()) {
        fail(query.lastError().text());
        return std::nullopt;
    }
    return query.next();
}

bool Store::setSyncAccount(const QString &npub, const QString &pubkey, const QStringList &relays,
                           bool dropOtherViews) {
    return transaction([&] {
        const std::optional<bool> others = savedViewsOfAnother(pubkey);
        if (!others)
            return false;
        // Another account's views, unpublished edits and mute words among
        // them, would go out under this one with its first edit, since a
        // pull keeps the views its list lacks (Sync::mergeViews()); and
        // nothing brings back the mute words or the edits, so they go only
        // when the caller says so, once the user has agreed.
        if (*others && !dropOtherViews)
            return fail(QStringLiteral("the saved views here belong to another npub"));
        // Likewise for changes to the categories and tags that another
        // account has not published yet, which go with the rest of its tags
        // below, under the same agreement: nothing brings those back either.
        const std::optional<bool> otherEdits = subscriptionEditsOfAnother(pubkey);
        if (!otherEdits)
            return false;
        if (*otherEdits && !dropOtherViews)
            return fail(QStringLiteral("the category and tag changes here belong to another npub"));
        StoreQuery query(m_db);
        if (*others && !query.exec(QStringLiteral("DELETE FROM saved_views")))
            return fail(query.lastError().text());
        // Views made with no owner, before any account, are this one's now.
        query.prepare(QStringLiteral("INSERT INTO saved_views_owner (id, pubkey) VALUES (1, ?)"
                                     " ON CONFLICT(id) DO UPDATE SET pubkey = excluded.pubkey"));
        query.addBindValue(pubkey);
        if (!query.exec())
            return fail(query.lastError().text());
        query.prepare(QStringLiteral("SELECT 1 FROM sync_account WHERE pubkey = ?"));
        query.addBindValue(pubkey);
        if (!query.exec())
            return fail(query.lastError().text());
        const bool same = query.next();
        query.finish();
        // Another account's watermarks and read GUIDs say nothing about this
        // one's events.
        if (!same && !clearSyncState())
            return false;
        // Nor do another account's tags and category styles, which a
        // publish carries on for a feed its list does not list (Sync::
        // subscriptionsContent()), so they would otherwise go into this
        // account's list; nor its changes not published yet, which the
        // marks would publish under this one. Those of this account, kept
        // since it stopped syncing, stay with their marks, which a pull
        // keeps and the next publish carries (Sync::mirrorList()). With no
        // owner known, as for changes made before any account, or tags
        // kept from before the owner was recorded, only the rows marked as
        // changed here are surely this library's own, and become this
        // account's; the rest may be an earlier account's, so they go.
        const std::optional<SubscriptionsOwner> known = subscriptionsOwner();
        if (!known)
            return false;
        const QString owner = known->pubkey;
        QList<const char *> wipe;
        if (owner.isEmpty())
            wipe = {"UPDATE feeds SET tags = NULL WHERE tags IS NOT NULL AND tags_edit IS NULL",
                    "UPDATE categories SET color = NULL, icon = NULL"
                    " WHERE (color IS NOT NULL OR icon IS NOT NULL) AND style_edit IS NULL"};
        else if (owner != pubkey)
            wipe = {"UPDATE feeds SET tags = NULL, tags_edit = NULL, category_edit = NULL"
                    " WHERE tags IS NOT NULL OR tags_edit IS NOT NULL OR category_edit IS NOT NULL",
                    "UPDATE categories SET color = NULL, icon = NULL, style_edit = NULL"
                    " WHERE color IS NOT NULL OR icon IS NOT NULL OR style_edit IS NOT NULL"};
        for (const char *statement : std::as_const(wipe))
            if (!query.exec(QString::fromLatin1(statement)))
                return fail(query.lastError().text());
        // Any other owner taking over starts a new generation, the first
        // account after none too, as a change made with no owner already
        // never goes back once one owns the library; the same one signing
        // in again, or signing out, keeps it.
        query.prepare(QStringLiteral("INSERT INTO subscriptions_owner (id, pubkey, generation) VALUES (1, ?, ?)"
                                     " ON CONFLICT(id) DO UPDATE SET pubkey = excluded.pubkey,"
                                     " generation = excluded.generation"));
        query.addBindValue(pubkey);
        query.addBindValue(known->generation + (owner != pubkey ? 1 : 0));
        if (!query.exec())
            return fail(query.lastError().text());
        query.prepare(QStringLiteral("INSERT INTO sync_account (id, npub, pubkey, relay_hints) VALUES (1, ?, ?, ?)"
                                     " ON CONFLICT(id) DO UPDATE SET npub = excluded.npub, pubkey = excluded.pubkey,"
                                     " relay_hints = excluded.relay_hints"));
        query.addBindValue(npub);
        query.addBindValue(pubkey);
        query.addBindValue(jsonList(relays));
        if (!query.exec())
            return fail(query.lastError().text());
        // Changes kept from before the account's row was made, as while no
        // account was set, still wait to go out, under this one.
        query.prepare(QStringLiteral("UPDATE sync_account SET publish_pending = publish_pending | ? WHERE id = 1"
                                     " AND " ANY_PENDING_EDIT));
        query.addBindValue(publishBit(Sync::subscriptionsKind));
        return query.exec() || fail(query.lastError().text());
    });
}

bool Store::clearSyncState() {
    StoreQuery query(m_db);
    for (const char *statement :
         {"DELETE FROM sync_account", "DELETE FROM sync_applied", "DELETE FROM sync_read", "DELETE FROM sync_remote"})
        if (!query.exec(QString::fromLatin1(statement)))
            return fail(query.lastError().text());
    return true;
}

std::optional<PendingEdits> Store::pendingEdits() {
    m_error.clear();
    PendingEdits edits;
    StoreQuery query(m_db);
    for (const auto &[sql, into] :
         {std::pair{"SELECT id, tags_edit FROM feeds WHERE tags_edit IS NOT NULL", &edits.tags},
          std::pair{"SELECT id, category_edit FROM feeds WHERE category_edit IS NOT NULL", &edits.placements},
          std::pair{"SELECT id, style_edit FROM categories WHERE style_edit IS NOT NULL", &edits.styles}}) {
        if (!query.exec(QString::fromLatin1(sql))) {
            fail(query.lastError().text());
            return std::nullopt;
        }
        while (query.next())
            into->insert(query.value(0).toLongLong(), query.value(1).toLongLong());
    }
    return edits;
}

bool Store::clearPendingEdits(const PendingEdits &carried) {
    StoreQuery query(m_db);
    for (const auto &[sql, marks] :
         {std::pair{"UPDATE feeds SET tags_edit = NULL WHERE id = ? AND tags_edit <= ?", &carried.tags},
          std::pair{"UPDATE feeds SET category_edit = NULL WHERE id = ? AND category_edit <= ?", &carried.placements},
          std::pair{"UPDATE categories SET style_edit = NULL WHERE id = ? AND style_edit <= ?", &carried.styles}}) {
        query.prepare(QString::fromLatin1(sql));
        for (auto it = marks->cbegin(); it != marks->cend(); ++it) {
            query.addBindValue(it.key());
            query.addBindValue(it.value());
            if (!query.exec())
                return fail(query.lastError().text());
        }
    }
    return true;
}

bool Store::clearSyncAccount() {
    return transaction([this] { return clearSyncState(); });
}

bool Store::setSyncApplied(const QString &dTag, qint64 createdAt, const QString &eventId) {
    StoreQuery query(m_db);
    query.prepare(QStringLiteral(
        "INSERT INTO sync_applied (d_tag, created_at, event_id) VALUES (?, ?, ?) ON CONFLICT(d_tag)"
        " DO UPDATE SET created_at = excluded.created_at, event_id = excluded.event_id"
        " WHERE excluded.created_at > sync_applied.created_at OR (excluded.created_at = sync_applied.created_at"
        " AND excluded.event_id < sync_applied.event_id)"));
    query.addBindValue(dTag);
    query.addBindValue(createdAt);
    query.addBindValue(eventId);
    return query.exec() || fail(query.lastError().text());
}

bool Store::recordSynced(const QDateTime &time) {
    StoreQuery query(m_db);
    query.prepare(QStringLiteral("UPDATE sync_account SET synced_at = ?"));
    query.addBindValue(time.toSecsSinceEpoch());
    return query.exec() || fail(query.lastError().text());
}

int publishBit(int kind) {
    switch (kind) {
    case 30404:
        return 1;
    case 30405:
        return 2;
    case 30406:
        return 4;
    }
    return 0;
}

bool Store::updateSyncAccount(const QString &pubkey, const QString &assignments, const QVariantList &values) {
    StoreQuery query(m_db);
    query.prepare(QStringLiteral("UPDATE sync_account SET %1 WHERE pubkey = ?").arg(assignments));
    for (const QVariant &value : values)
        query.addBindValue(value);
    query.addBindValue(pubkey);
    if (!query.exec())
        return fail(query.lastError().text());
    return query.numRowsAffected() == 1 || fail(QStringLiteral("the sync account changed"));
}

bool Store::setPublishReads(const QString &pubkey, bool publish) {
    return updateSyncAccount(pubkey, QStringLiteral("publish_reads = ?"), {publish ? 1 : 0});
}

bool Store::setPublishConfirmed(const QString &pubkey) {
    return updateSyncAccount(pubkey, QStringLiteral("publish_confirmed = 1"), {});
}

bool Store::markPublishPending(const QString &pubkey, int mask, bool pending) {
    // subscriptionsEditedBit is never stored: the marks say it.
    return updateSyncAccount(pubkey,
                             pending ? QStringLiteral("publish_pending = publish_pending | ?")
                                     : QStringLiteral("publish_pending = publish_pending & ~?"),
                             {mask & ~subscriptionsEditedBit});
}

bool Store::rememberReadGuids(const QStringList &guids) {
    StoreQuery query(m_db);
    if (!query.exec(QStringLiteral("DELETE FROM sync_read")))
        return fail(query.lastError().text());
    query.prepare(QStringLiteral("INSERT INTO sync_read (guid) VALUES (?) ON CONFLICT DO NOTHING"));
    for (const QString &guid : guids) {
        query.addBindValue(guid);
        if (!query.exec())
            return fail(query.lastError().text());
    }
    return true;
}

std::optional<QStringList> Store::rememberedReadGuids() {
    StoreQuery query(m_db);
    if (!query.exec(QStringLiteral("SELECT guid FROM sync_read"))) {
        fail(query.lastError().text());
        return std::nullopt;
    }
    QStringList guids;
    while (query.next())
        guids << query.value(0).toString();
    return guids;
}

bool Store::eachReadGuid(const std::function<bool(const QString &)> &take) {
    StoreQuery query(m_db);
    query.setForwardOnly(true);
    if (!query.exec(QStringLiteral(
            "SELECT guid FROM items WHERE is_read = 1 ORDER BY read_at IS NULL, read_at DESC, id DESC")))
        return fail(query.lastError().text());
    while (query.next())
        if (!take(query.value(0).toString()))
            break;
    return true;
}

bool Store::setSyncRemote(const QString &dTag, const QString &eventId, const QString &content, qint64 storedAt) {
    StoreQuery query(m_db);
    query.prepare(QStringLiteral(
        "INSERT INTO sync_remote (d_tag, event_id, content, stored_at) VALUES (?, ?, ?, ?) ON CONFLICT(d_tag)"
        " DO UPDATE SET event_id = excluded.event_id, content = excluded.content, stored_at = excluded.stored_at"
        " WHERE sync_remote.event_id <> excluded.event_id"));
    query.addBindValue(dTag);
    query.addBindValue(eventId);
    query.addBindValue(content);
    query.addBindValue(storedAt < 0 ? QDateTime::currentSecsSinceEpoch() : storedAt);
    return query.exec() || fail(query.lastError().text());
}

std::optional<SyncRemote> Store::syncRemote(const QString &dTag) {
    m_error.clear();
    StoreQuery query(m_db);
    query.prepare(QStringLiteral("SELECT event_id, content, stored_at FROM sync_remote WHERE d_tag = ?"));
    query.addBindValue(dTag);
    if (!query.exec()) {
        fail(query.lastError().text());
        return std::nullopt;
    }
    if (!query.next())
        return std::nullopt;
    return SyncRemote{query.value(0).toString(), query.value(1).toString(), query.value(2).toLongLong()};
}

int Store::applyReadGuids(const QStringList &guids) {
    if (!rememberReadGuids(guids))
        return -1;
    StoreQuery query(m_db);
    // Only ever from unread to read: a GUID missing from the list says
    // nothing about an article read here.
    if (!query.exec(QStringLiteral(
            "UPDATE items SET is_read = 1 WHERE is_read = 0 AND guid IN (SELECT guid FROM sync_read)")))
        return fail(query.lastError().text()), -1;
    return query.numRowsAffected();
}

int Store::pendingReadCount() {
    StoreQuery query(m_db);
    if (!query.exec(QStringLiteral("SELECT COUNT(*) FROM sync_read s"
                                   " WHERE NOT EXISTS (SELECT 1 FROM items i WHERE i.guid = s.guid)"))
        || !query.next())
        return fail(query.lastError().text()), -1;
    return query.value(0).toInt();
}

QList<SavedView> Store::savedViews() {
    m_error.clear();
    QList<SavedView> result;
    StoreQuery query(m_db);
    if (!query.exec(QStringLiteral("SELECT id, view, exclude FROM saved_views ORDER BY position, id"))) {
        fail(query.lastError().text());
        return result;
    }
    while (query.next())
        result << SavedView{query.value(0).toString(),
                            QJsonDocument::fromJson(query.value(1).toString().toUtf8()).object(),
                            QJsonDocument::fromJson(query.value(2).toString().toUtf8()).toVariant().toStringList()};
    return result;
}

bool Store::replaceSavedViews(const QList<SavedView> &views) {
    StoreQuery query(m_db);
    if (!query.exec(QStringLiteral("DELETE FROM saved_views")))
        return fail(query.lastError().text());
    query.prepare(QStringLiteral("INSERT INTO saved_views (id, position, view, exclude) VALUES (?, ?, ?, ?)"));
    for (qsizetype i = 0; i < views.size(); ++i) {
        const SavedView &view = views.at(i);
        query.addBindValue(view.id);
        query.addBindValue(i);
        query.addBindValue(jsonText(QJsonDocument(view.view)));
        query.addBindValue(jsonList(view.exclude));
        if (!query.exec())
            return fail(query.lastError().text());
    }
    return true;
}

bool Store::markViewsEdited(const QString &pubkey) {
    if (!updateSyncAccount(pubkey, QStringLiteral("publish_pending = publish_pending | ?"),
                           {publishBit(Sync::viewsKind) | viewsEditedBit}))
        return false;
    // setSyncAccount() gave the views to the account it set, so the row is
    // there and names it; the count is the library's, kept across accounts.
    StoreQuery query(m_db);
    query.prepare(
        QStringLiteral("UPDATE saved_views_owner SET views_edits = views_edits + 1 WHERE id = 1 AND pubkey = ?"));
    query.addBindValue(pubkey);
    if (!query.exec())
        return fail(query.lastError().text());
    return query.numRowsAffected() == 1 || fail(QStringLiteral("the saved views belong to another npub"));
}

namespace {
bool sameStyle(const std::optional<CategoryStyle> &a, const std::optional<CategoryStyle> &b) {
    return a.has_value() == b.has_value() && (!a || (a->color == b->color && a->icon == b->icon));
}

// Whether the feeds and categories `now` has (organization() leaves out the
// feeds that are gone) are as `expected` has them.
bool sameOrganization(const Organization &now, const Organization &expected) {
    for (auto it = now.feeds.cbegin(); it != now.feeds.cend(); ++it) {
        const auto want = expected.feeds.constFind(it.key());
        if (want == expected.feeds.cend() || want->category != it->category || want->tags != it->tags)
            return false;
    }
    for (auto it = expected.categories.cbegin(); it != expected.categories.cend(); ++it)
        if (!sameStyle(now.categories.value(it.key()), *it))
            return false;
    return true;
}

// How many of the feeds `after` has differ from `before`.
int changedFeeds(const Organization &before, const Organization &after) {
    int changed = 0;
    for (auto it = after.feeds.cbegin(); it != after.feeds.cend(); ++it) {
        const auto was = before.feeds.constFind(it.key());
        changed += was == before.feeds.cend() || was->category != it->category || was->tags != it->tags;
    }
    return changed;
}
}

bool Store::markSubscriptionsEdited(const QString &pubkey, const Organization &before, const Organization &after) {
    if (!pubkey.isEmpty()
        && !updateSyncAccount(pubkey, QStringLiteral("publish_pending = publish_pending | ?"),
                              {publishBit(Sync::subscriptionsKind)}))
        return false;
    // Counted and marked even with no account set, so the account that
    // signs in next publishes the change, when it is the one the tags
    // belong to or the first one (setSyncAccount()).
    StoreQuery query(m_db);
    if (!query.exec(QStringLiteral("UPDATE subscriptions_owner SET edits = edits + 1 WHERE id = 1"))
        || !query.exec(QStringLiteral("SELECT edits FROM subscriptions_owner WHERE id = 1")))
        return fail(query.lastError().text());
    if (!query.next())
        return fail(QStringLiteral("the subscription list's owner is missing"));
    const qint64 edit = query.value(0).toLongLong();
    query.finish();
    // Only what this change changed, a feed's tags apart from its
    // category, so a pull still brings what the web app changed of the
    // rest, and a publish carries that on as it came.
    for (auto it = after.feeds.cbegin(); it != after.feeds.cend(); ++it) {
        const auto was = before.feeds.constFind(it.key());
        const bool found = was != before.feeds.cend();
        for (const auto &[changed, sql] :
             {std::pair{!found || was->tags != it->tags, "UPDATE feeds SET tags_edit = ? WHERE id = ?"},
              std::pair{!found || was->category != it->category, "UPDATE feeds SET category_edit = ? WHERE id = ?"}}) {
            if (!changed)
                continue;
            query.prepare(QString::fromLatin1(sql));
            query.addBindValue(edit);
            query.addBindValue(it.key());
            if (!query.exec())
                return fail(query.lastError().text());
        }
    }
    // A category gone has no row to mark: the feeds it moved are marked.
    query.prepare(QStringLiteral("UPDATE categories SET style_edit = ? WHERE name = ?"));
    for (auto it = after.categories.cbegin(); it != after.categories.cend(); ++it) {
        if (!*it || sameStyle(before.categories.value(it.key()), *it))
            continue;
        query.addBindValue(edit);
        query.addBindValue(it.key());
        if (!query.exec())
            return fail(query.lastError().text());
    }
    return true;
}

std::optional<Organization> Store::organization(const QList<qint64> &feedIds, const QStringList &names) {
    Organization organization;
    StoreQuery query(m_db);
    query.prepare(QStringLiteral("SELECT c.name, f.tags FROM feeds f LEFT JOIN categories c ON c.id = f.category_id"
                                 " WHERE f.id = ?"));
    for (const qint64 id : feedIds) {
        query.addBindValue(id);
        if (!query.exec()) {
            fail(query.lastError().text());
            return std::nullopt;
        }
        if (query.next())
            organization.feeds.insert(
                id, {query.value(0).toString(),
                     QJsonDocument::fromJson(query.value(1).toString().toUtf8()).toVariant().toStringList()});
        query.finish();
    }
    query.prepare(QStringLiteral("SELECT color, icon FROM categories WHERE name = ?"));
    for (const QString &name : names) {
        query.addBindValue(name);
        if (!query.exec()) {
            fail(query.lastError().text());
            return std::nullopt;
        }
        organization.categories.insert(name, query.next() ? std::optional(CategoryStyle{query.value(0).toString(),
                                                                                         query.value(1).toString()})
                                                          : std::nullopt);
        query.finish();
    }
    return organization;
}

bool Store::applyOrganization(const Organization &organization) {
    StoreQuery query(m_db);
    query.prepare(QStringLiteral("UPDATE feeds SET category_id = ?, tags = ? WHERE id = ?"));
    for (auto it = organization.feeds.cbegin(); it != organization.feeds.cend(); ++it) {
        const qint64 category = categoryId(it->category);
        if (category < 0)
            return false;
        query.addBindValue(category ? QVariant(category) : QVariant(QMetaType::fromType<qint64>()));
        query.addBindValue(jsonList(it->tags));
        query.addBindValue(it.key());
        if (!query.exec())
            return fail(query.lastError().text());
    }
    for (auto it = organization.categories.cbegin(); it != organization.categories.cend(); ++it) {
        if (*it) {
            const qint64 category = categoryId(it.key());
            if (category < 0)
                return false;
            query.prepare(QStringLiteral("UPDATE categories SET color = ?, icon = ? WHERE id = ?"));
            query.addBindValue(text((*it)->color));
            query.addBindValue(text((*it)->icon));
            query.addBindValue(category);
        } else {
            // A feed this change did not touch that is in it still, as one
            // a pull filed there since, keeps it.
            query.prepare(QStringLiteral("DELETE FROM categories WHERE name = ?"
                                         " AND NOT EXISTS (SELECT 1 FROM feeds WHERE category_id = categories.id)"));
            query.addBindValue(it.key());
        }
        if (!query.exec())
            return fail(query.lastError().text());
    }
    return true;
}

bool Store::reorganize(const std::function<bool(Organization &target, OrganizeChange &change)> &plan,
                       OrganizeChange *change, const std::optional<QString> &expectedPubkey) {
    OrganizeChange done;
    const bool saved = transaction([&] {
        const SyncAccount account = syncAccount();
        if (!m_error.isEmpty())
            return false;
        if (expectedPubkey && account.pubkey != *expectedPubkey)
            return fail(Sync::accountChanged());
        done.account = account.pubkey;
        const std::optional<SubscriptionsOwner> owner = subscriptionsOwner();
        if (!owner)
            return false;
        done.owner = owner->pubkey;
        done.generation = owner->generation;
        Organization target;
        if (!plan(target, done))
            return false;
        const auto before = organization(target.feeds.keys(), target.categories.keys());
        if (!before || !applyOrganization(target))
            return false;
        const auto after = organization(target.feeds.keys(), target.categories.keys());
        if (!after)
            return false;
        done.before = *before;
        done.after = *after;
        done.feeds = changedFeeds(done.before, done.after);
        // Nothing changed, nothing to publish, and nothing to undo.
        done.changed = done.feeds > 0 || !sameOrganization(done.after, done.before);
        if (!done.changed)
            return true;
        return markSubscriptionsEdited(account.pubkey, done.before, done.after);
    });
    if (saved && change)
        *change = done;
    return saved;
}

QString Store::matchCategory(const QStringList &names, const QString &typed, const QString &renamed) {
    const QString name = typed.trimmed();
    if (name.isEmpty())
        return {};
    if (name == renamed || names.contains(name))
        return name;
    QString found;
    for (const QString &each : names)
        if (each != renamed && QString::compare(each, name, Qt::CaseInsensitive) == 0
            && (found.isNull() || each < found))
            found = each;
    return found;
}

QStringList Store::categoriesWithFeeds() {
    m_error.clear();
    StoreQuery query(m_db);
    if (!query.exec(QStringLiteral("SELECT DISTINCT c.name FROM feeds f JOIN categories c ON c.id = f.category_id"
                                   " WHERE c.name <> ''"))) {
        fail(query.lastError().text());
        return {};
    }
    QStringList names;
    while (query.next())
        names << query.value(0).toString();
    if (query.lastError().isValid()) {
        fail(query.lastError().text());
        return {};
    }
    return names;
}

bool Store::renameCategory(const QString &from, const QString &to, OrganizeChange *change,
                           const std::optional<QString> &expectedPubkey) {
    // SQLite would be given a name with half of a surrogate pair as broken
    // UTF-8, which could match another category's, so no category has one.
    if (Sync::hasLoneSurrogate(from))
        return fail(Sync::noSuchCategory(from));
    if (const QString why = Sync::categoryNameProblem(to); !why.isEmpty())
        return fail(why);
    return reorganize(
        [&](Organization &target, OrganizeChange &done) {
            const QStringList shown = categoriesWithFeeds();
            if (!m_error.isEmpty())
                return false;
            const QString match = matchCategory(shown, to, from);
            const QString name = match.isNull() ? to.trimmed() : match;
            done.category = name;
            const auto found = organization({}, {from, name});
            if (!found)
                return false;
            const std::optional<CategoryStyle> source = found->categories.value(from),
                                               joined = found->categories.value(name);
            if (!source)
                return fail(Sync::noSuchCategory(from));
            if (from == name)
                return true;
            const QList<Feed> feeds = this->feeds();
            if (!m_error.isEmpty())
                return false;
            for (const Feed &feed : feeds)
                if (feed.category == from)
                    target.feeds.insert(feed.id, {name, feed.tags});
            // A category no feed is in any more, which the sources do not
            // show, is not one to merge with: its row takes the rename.
            done.merged = joined && std::any_of(feeds.cbegin(), feeds.cend(),
                                                [&](const Feed &feed) { return feed.category == name; });
            const bool joinedStyled = done.merged && (!joined->color.isEmpty() || !joined->icon.isEmpty());
            target.categories.insert(name, joinedStyled ? joined : source);
            target.categories.insert(from, std::nullopt);
            return true;
        },
        change, expectedPubkey);
}

bool Store::deleteCategory(const QString &name, OrganizeChange *change, const std::optional<QString> &expectedPubkey) {
    // As in renameCategory().
    if (Sync::hasLoneSurrogate(name))
        return fail(Sync::noSuchCategory(name));
    return reorganize(
        [&](Organization &target, OrganizeChange &) {
            const auto found = organization({}, {name});
            if (!found)
                return false;
            if (!found->categories.value(name))
                return fail(Sync::noSuchCategory(name));
            const QList<Feed> feeds = this->feeds();
            if (!m_error.isEmpty())
                return false;
            for (const Feed &feed : feeds)
                if (feed.category == name)
                    target.feeds.insert(feed.id, {QString(), feed.tags});
            target.categories.insert(name, std::nullopt);
            return true;
        },
        change, expectedPubkey);
}

bool Store::setFeedCategory(qint64 feedId, const QString &name, OrganizeChange *change,
                            const std::optional<QString> &expectedPubkey) {
    if (Sync::hasLoneSurrogate(name))
        return fail(Sync::categoryNameProblem(name));
    return reorganize(
        [&](Organization &target, OrganizeChange &done) {
            const std::optional<Feed> feed = this->feed(feedId);
            if (!feed)
                return false;
            // A category with feeds is taken by its name as it is kept, even
            // one an imported OPML file named in a way that could not be
            // typed here; only a new name is checked, and trimmed, and a
            // leftover row no feed is in is matched like a typed name. An
            // empty name means none, but one of spaces alone is refused, as
            // for a rename.
            const auto existing = name.isEmpty() ? std::optional<Organization>() : organization({}, {name});
            if (!name.isEmpty() && !existing)
                return false;
            const bool known = existing && existing->categories.value(name);
            if (!name.isEmpty() && !known)
                if (const QString why = Sync::categoryNameProblem(name); !why.isEmpty())
                    return fail(why);
            QString category = known ? name : name.trimmed();
            // Matched, as renameCategory() does, against the categories with
            // feeds only, so a row no feed is in any more does not make a
            // look-alike of one that has them.
            if (!category.isEmpty()) {
                const QStringList shown = categoriesWithFeeds();
                if (!m_error.isEmpty())
                    return false;
                if (!shown.contains(category))
                    if (const QString match = matchCategory(shown, category); !match.isNull())
                        category = match;
            }
            done.category = category;
            target.feeds.insert(feedId, {category, feed->tags});
            // Both kept as they are, so an undo puts back the category it
            // came from with its style, even once that category is gone.
            QStringList names;
            if (!feed->category.isEmpty())
                names << feed->category;
            if (!category.isEmpty() && category != feed->category)
                names << category;
            const auto found = organization({}, names);
            if (!found)
                return false;
            for (const QString &each : std::as_const(names))
                target.categories.insert(each, found->categories.value(each).value_or(CategoryStyle{}));
            return true;
        },
        change, expectedPubkey);
}

bool Store::setFeedTagList(qint64 feedId, const QString &list, OrganizeChange *change,
                           const std::optional<QString> &expectedPubkey) {
    return reorganize(
        [&](Organization &target, OrganizeChange &) {
            const std::optional<Feed> feed = this->feed(feedId);
            if (!feed)
                return false;
            // Checked against the tags the feed has now, which are kept as
            // they are where the list leaves them so (Sync::parseTagList()).
            QString problem;
            const std::optional<QStringList> tags = Sync::parseTagList(list, &problem, feed->tags);
            if (!tags)
                return fail(problem);
            target.feeds.insert(feedId, {feed->category, *tags});
            return true;
        },
        change, expectedPubkey);
}

namespace {
// `tags` with every tag that shows as `name` (Sync::tagName()) in place of
// `to`, once, where the first of them was, or left out for an empty one.
// `to` joins a tag the feed carries that shows the same, which it keeps in
// its place, but only one storableTag() takes: one kept from before such
// tags were refused is in no view of the new name, so the feed still gets
// `to` beside it. Every other tag is kept as it is stored: two spellings of one
// name (an "é" as one character, and as "e" and a combining accent) are two
// tags to the web app, so neither is dropped for a rename of another tag.
QStringList retagged(const QStringList &tags, const QString &name, const QString &to) {
    const QString shown = Sync::tagName(to);
    const bool carried = std::any_of(tags.cbegin(), tags.cend(), [&](const QString &tag) {
        const QString each = Sync::tagName(tag);
        return each != name && each == shown && Sync::storableTag(tag);
    });
    QStringList out;
    bool placed = to.isEmpty() || carried;
    for (const QString &tag : tags) {
        if (Sync::tagName(tag) != name) {
            if (!out.contains(tag))
                out << tag;
        } else if (!placed) {
            out << to;
            placed = true;
        }
    }
    return out;
}
}

bool Store::renameTag(const QString &name, const QString &to, OrganizeChange *change,
                      const std::optional<QString> &expectedPubkey) {
    // No feed carries a tag with half of a surrogate pair (Sync::
    // storableTag()), and one would reach SQLite as broken UTF-8.
    if (Sync::hasLoneSurrogate(name))
        return fail(Sync::noSuchTag(name));
    const QString tag = Sync::typedTag(to);
    if (const QString why = Sync::tagProblem(tag); !why.isEmpty())
        return fail(why);
    return retagFeeds(name, tag, change, expectedPubkey);
}

bool Store::deleteTag(const QString &name, OrganizeChange *change, const std::optional<QString> &expectedPubkey) {
    // As in renameTag().
    if (Sync::hasLoneSurrogate(name))
        return fail(Sync::noSuchTag(name));
    return retagFeeds(name, {}, change, expectedPubkey);
}

bool Store::retagFeeds(const QString &name, const QString &to, OrganizeChange *change,
                       const std::optional<QString> &expectedPubkey) {
    const QString shown = Sync::tagName(name);
    return reorganize(
        [&](Organization &target, OrganizeChange &) {
            const QList<Feed> feeds = this->feeds();
            if (!m_error.isEmpty())
                return false;
            for (const Feed &feed : feeds)
                if (std::any_of(feed.tags.cbegin(), feed.tags.cend(),
                                [&](const QString &each) { return Sync::tagName(each) == shown; }))
                    target.feeds.insert(feed.id, {feed.category, retagged(feed.tags, shown, to)});
            return (!shown.isEmpty() && !target.feeds.isEmpty()) || fail(Sync::noSuchTag(name));
        },
        change, expectedPubkey);
}

bool Store::restoreOrganization(const OrganizeChange &change, bool undo, bool *lasting) {
    if (lasting)
        *lasting = false;
    // A change that changed nothing, as a list of tags saved again as it
    // was, has nothing to put back, and nothing to publish.
    if (!change.changed)
        return true;
    const Organization &expected = undo ? change.after : change.before;
    const Organization &wanted = undo ? change.before : change.after;
    bool refused = false;
    const bool restored = transaction([&] {
        const SyncAccount account = syncAccount();
        if (!m_error.isEmpty())
            return false;
        // Signed out, the account is empty either side, so the owner says
        // whose tags and styles these are: another account that signed in
        // since wiped and took them (setSyncAccount()), and would publish
        // the last one's put back here. Owners match only exactly, empty
        // too: a change made before any account owned the library is not
        // put back after one does, nor one made under an owner onto a
        // library with none. Nor is one put back once another owner has
        // been in between, though the first owns the library again.
        const std::optional<SubscriptionsOwner> owner = subscriptionsOwner();
        if (!owner)
            return false;
        if (account.pubkey != change.account || owner->pubkey != change.owner
            || owner->generation != change.generation) {
            refused = true;
            return fail(Sync::accountChanged());
        }
        const auto now = organization(wanted.feeds.keys(), wanted.categories.keys());
        if (!now)
            return false;
        if (!sameOrganization(*now, expected)) {
            refused = true;
            return fail(Sync::organizationChanged());
        }
        // The feeds unsubscribed since are left out.
        Organization target = wanted;
        target.feeds.removeIf(
            [&](QHash<qint64, Organization::Placement>::iterator it) { return !now->feeds.contains(it.key()); });
        if (!applyOrganization(target))
            return false;
        const auto after = organization(target.feeds.keys(), target.categories.keys());
        return after && markSubscriptionsEdited(account.pubkey, *now, *after);
    });
    if (lasting)
        *lasting = refused;
    return restored;
}

std::optional<QList<KeywordFilter::Rule>> Store::filterRules(QStringList *dropped) {
    bool ok = false;
    const QStringList source = filterSource(&ok);
    if (!ok)
        return std::nullopt;
    return parseFilterRules(source, dropped);
}

QStringList Store::filterSource(bool *ok) {
    StoreQuery query(m_db);
    QStringList source;
    *ok = query.exec(QStringLiteral("SELECT rule FROM filter_rules ORDER BY position"));
    if (!*ok) {
        fail(query.lastError().text());
        return source;
    }
    while (query.next())
        source << query.value(0).toString();
    *ok = !query.lastError().isValid() || fail(query.lastError().text());
    return source;
}

const KeywordFilter::Rules *Store::compiledFilterRules() {
    bool ok = false;
    const QStringList source = filterSource(&ok);
    if (!ok)
        return nullptr;
    if (source != m_filterSource) {
        // What cannot be read is left out here too; the window says so.
        m_filterRules = KeywordFilter::Rules(parseFilterRules(source, nullptr));
        m_filterSource = source;
    }
    return &m_filterRules;
}

namespace {
// Items read, worked out, and written per short transaction when the rules
// change, so no write of the window's or of a headless refresh waits
// longer than one batch takes.
constexpr int refilterBatch = 500;

// The columns searchBody() reads besides the title and author, or NULLs in
// their place when no rule reads the text, so the query keeps its shape.
QString contentColumns(bool needed) {
    return needed ? QStringLiteral("summary, content, address, url") : QStringLiteral("NULL, NULL, NULL, NULL");
}

// The condition that an item's first `compared` text columns (title,
// author, then those of contentColumns()) are still as read, one value bound
// for each, appended to a WHERE clause. saveItems() reads a NULL as an empty
// string, so a save that makes one the other leaves the flags as they are,
// and here the two are the same too; the address it never changes.
QString textUnchanged(int compared) {
    static const char *const columns[] = {"title", "author", "summary", "content", "address", "url"};
    QString condition;
    for (int column = 0; column < compared; ++column) {
        const QLatin1String name(columns[column]);
        condition += name == QLatin1String("address")
                         ? QStringLiteral(" AND address IS ?")
                         : QStringLiteral(" AND COALESCE(%1, '') = COALESCE(?, '')").arg(name);
    }
    return condition;
}
}

bool Store::applyFilterRules(const std::function<bool()> &superseded, bool *ran) {
    if (ran)
        *ran = false;
    const auto stopped = [&superseded] { return superseded && superseded(); };
    // How many times the rules were saved, or nothing on failure.
    const auto savesNow = [this]() -> std::optional<qint64> {
        StoreQuery query(m_db);
        if (!query.exec(QStringLiteral("SELECT saves FROM filter_state WHERE id = 1")) || !query.next()) {
            fail(query.lastError().isValid() ? query.lastError().text() : QStringLiteral("no filter state"));
            return std::nullopt;
        }
        return query.value(0).toLongLong();
    };
    // The rules, how often they were saved, and what was applied last, all
    // from one snapshot of the library, so each says the same of the rules.
    bool ok = false;
    QStringList source;
    std::optional<qint64> saves;
    QVariant applied;
    {
        StoreQuery query(m_db);
        if (!query.exec(QStringLiteral("BEGIN")))
            return fail(query.lastError().text());
        source = filterSource(&ok);
        if (ok && !(query.exec(QStringLiteral("SELECT saves, applied FROM filter_state WHERE id = 1")) && query.next())) {
            fail(query.lastError().isValid() ? query.lastError().text() : QStringLiteral("no filter state"));
            ok = false;
        }
        if (!ok) {
            rollback();
            return false;
        }
        saves = query.value(0).toLongLong();
        applied = query.value(1);
        query.finish();
        if (!commit())
            return false;
    }
    const QList<KeywordFilter::Rule> rules = parseFilterRules(source, nullptr);
    const QString key = KeywordFilter::flagsKey(rules);
    if (!applied.isNull() && applied.toString() == key)
        return true;
    if (ran)
        *ran = true;
    const KeywordFilter::Rules compiled(rules);
    // What an item's flags depend on, and so what is read, and what must be
    // as it was read for the flags worked out from it to be written: with
    // no rules, nothing (only items with flags are read, to clear them);
    // without a rule that reads the text, the title and the author.
    int compared = 2;
    if (compiled.isEmpty())
        compared = 0;
    else if (compiled.needsContent())
        compared = 6;
    StoreQuery read(m_db);
    read.setForwardOnly(true);
    read.prepare(QStringLiteral("SELECT id, filter_flags, title, author, %1 FROM items WHERE id > ?%2"
                                " ORDER BY id LIMIT ?")
                     .arg(contentColumns(compared == 6),
                          compared == 0 ? QStringLiteral(" AND filter_flags <> 0") : QString()));
    const QString updateSql =
        QStringLiteral("UPDATE items SET filter_flags = ? WHERE id = ?") + textUnchanged(compared);
    struct Change {
        qint64 id = 0;
        int flags = 0;
        // The text the flags were worked out from, as read.
        QVariantList text;
    };
    qint64 last = 0;
    for (;;) {
        if (stopped())
            return true;
        // Read and worked out with no transaction open, so other
        // connections write meanwhile.
        QList<Change> changes;
        int rows = 0;
        read.addBindValue(last);
        read.addBindValue(refilterBatch);
        if (!read.exec())
            return fail(read.lastError().text());
        while (read.next()) {
            ++rows;
            last = read.value(0).toLongLong();
            // The text as the reader shows it, made only when a rule reads it.
            const auto body = [&read] {
                return filterBody(read.value(4).toString(), read.value(5).toString(), read.value(6).toString(),
                                  read.value(7).toString());
            };
            const int flags =
                compiled.isEmpty()
                    ? 0
                    : compiled.evaluateLazily(read.value(2).toString(), body, read.value(3).toString()).flags();
            if (flags == read.value(1).toInt())
                continue;
            Change change{last, flags, {}};
            for (int column = 0; column < compared; ++column)
                change.text << read.value(2 + column);
            changes << change;
        }
        if (read.lastError().isValid())
            return fail(read.lastError().text());
        read.finish();
        const bool done = rows < refilterBatch;
        if (stopped())
            return true;
#ifdef READSTR_TESTS
        if (filterWriteHook)
            filterWriteHook();
#endif
        // A pass takes the write lock once per batch, so a writer that
        // keeps it nearly all the time (a long refresh in another process)
        // could outlast one busy timeout; holding nothing, the pass can
        // wait a few in turn.
        bool began = false;
        for (int attempt = 0; attempt < 3 && !began; ++attempt)
            began = begin();
        if (!began)
            return false;
        bool stale = false;
        const bool written = [&] {
            // Rules were saved meanwhile, even the same ones again, and
            // whoever saved them works the flags out for them; these would
            // only be overwritten, or mark as applied what is not.
            const auto now = savesNow();
            if (!now)
                return false;
            stale = *now != *saves;
            if (stale)
                return true;
            StoreQuery update(m_db);
            // An item whose text changed since it was read was saved since,
            // with these rules or newer ones, and keeps the flags that save
            // gave it.
            update.prepare(updateSql);
            for (const Change &change : std::as_const(changes)) {
                update.addBindValue(change.flags);
                update.addBindValue(change.id);
                for (const QVariant &value : change.text)
                    update.addBindValue(value);
                if (!update.exec())
                    return fail(update.lastError().text());
            }
            if (done) {
                update.prepare(QStringLiteral("UPDATE filter_state SET applied = ? WHERE id = 1"));
                update.addBindValue(key);
                if (!update.exec())
                    return fail(update.lastError().text());
            }
            return true;
        }();
        if (!written) {
            rollback();
            return false;
        }
        if (!commit())
            return false;
        if (done || stale)
            return true;
#ifdef READSTR_TESTS
        if (filterBatchHook)
            filterBatchHook(stopped);
#endif
        const auto now = savesNow();
        if (!now)
            return false;
        if (*now != *saves)
            return true;
    }
}

bool Store::setFilterRules(const QList<KeywordFilter::Rule> &rules, const std::function<bool()> &superseded,
                           bool *saved) {
    if (saved)
        *saved = false;
    if (rules.size() > KeywordFilter::maxRules)
        return fail(QStringLiteral("more than %1 filter rules").arg(KeywordFilter::maxRules));
    // As saved rules are read (KeywordFilter::checkSaved()), so a list that
    // still holds one saved before soft hyphens were refused in a pattern can
    // be saved again when another rule in it changes.
    for (const KeywordFilter::Rule &rule : rules)
        if (KeywordFilter::checkSaved(rule.type, rule.pattern) != KeywordFilter::Problem::None || rule.id.isEmpty())
            return fail(QStringLiteral("not a valid filter rule: %1").arg(rule.pattern));
    const QString key = KeywordFilter::flagsKey(rules);
    const bool kept = transaction([&] {
        StoreQuery query(m_db);
        if (!query.exec(QStringLiteral("DELETE FROM filter_rules")))
            return fail(query.lastError().text());
        query.prepare(QStringLiteral("INSERT INTO filter_rules (position, rule) VALUES (?, ?)"));
        for (qsizetype i = 0; i < rules.size(); ++i) {
            query.addBindValue(i);
            query.addBindValue(jsonText(QJsonDocument(KeywordFilter::toJson(rules.at(i), int(i)))));
            if (!query.exec())
                return fail(query.lastError().text());
        }
        // Until the pass below is done, the flags are those of no one list
        // of rules; a change that leaves them as they are (a disabled rule
        // edited, rules renamed) needs no pass at all.
        query.prepare(QStringLiteral("UPDATE filter_state SET saves = saves + 1,"
                                     " applied = CASE WHEN applied IS ? THEN applied END WHERE id = 1"));
        query.addBindValue(key);
        return query.exec() || fail(query.lastError().text());
    });
    if (saved)
        *saved = kept;
    return kept && applyFilterRules(superseded);
}

int Store::markReadByFilter(const QString &ruleId, const std::function<bool()> &stopped, int *marked,
                            QList<ReadChange> *changes, qsizetype maxChanges, bool *overflow) {
    int count = 0;
    if (marked)
        *marked = 0;
    if (overflow)
        *overflow = false;
    // Whether it still keeps the changes, which it stops doing past
    // `maxChanges` of them.
    qsizetype kept = 0;
    const auto stop = [&stopped] { return stopped && stopped(); };
    // The rules as kept and how many times they were saved.
    const auto state = [this](QStringList *source, qint64 *saves) {
        bool ok = false;
        *source = filterSource(&ok);
        if (!ok)
            return false;
        StoreQuery query(m_db);
        if (!query.exec(QStringLiteral("SELECT saves FROM filter_state WHERE id = 1")) || !query.next())
            return fail(query.lastError().isValid() ? query.lastError().text() : QStringLiteral("no filter state"));
        *saves = query.value(0).toLongLong();
        return true;
    };
    // Both from one snapshot, so each says the same of the rules.
    QStringList source;
    qint64 saves = 0;
    {
        StoreQuery query(m_db);
        if (!query.exec(QStringLiteral("BEGIN"))) {
            fail(query.lastError().text());
            return -1;
        }
        if (!state(&source, &saves)) {
            rollback();
            return -1;
        }
        if (!commit())
            return -1;
    }
    // The rules and the text as they are, not the flags, which may still
    // be those of rules a pass has not finished with.
    const QList<KeywordFilter::Rule> rules = parseFilterRules(source, nullptr);
    const auto rule = std::find_if(rules.cbegin(), rules.cend(),
                                   [&ruleId](const KeywordFilter::Rule &each) { return each.id == ruleId; });
    if (rule == rules.cend() || rule->action != KeywordFilter::Action::MarkRead)
        return 0;
    const KeywordFilter::Rules alone({*rule});
    if (alone.isEmpty())
        return 0;
    // A hide wins over everything, so only the hiding rules say whether an
    // article is shown.
    QList<KeywordFilter::Rule> hiding;
    std::copy_if(rules.cbegin(), rules.cend(), std::back_inserter(hiding),
                 [](const KeywordFilter::Rule &each) { return each.action == KeywordFilter::Action::Hide; });
    const KeywordFilter::Rules hides(hiding);
    const bool needsContent = alone.needsContent() || hides.needsContent();
    const int compared = needsContent ? 6 : 2;
    StoreQuery read(m_db);
    read.setForwardOnly(true);
    read.prepare(QStringLiteral("SELECT id, title, author, %1 FROM items WHERE is_read = 0 AND id > ?"
                                " ORDER BY id LIMIT ?")
                     .arg(contentColumns(needsContent)));
    const QString updateSql = QStringLiteral("UPDATE items SET is_read = 1, read_at = ? WHERE id = ? AND is_read = 0")
                              + textUnchanged(compared);
    struct Match {
        qint64 id = 0;
        // The text it matched in, as read.
        QVariantList text;
    };
    qint64 last = 0;
    for (;;) {
        if (stop())
            break;
        // Read and worked out in batches with no transaction open, as
        // applyFilterRules() does, so other connections write meanwhile.
        QList<Match> matches;
        int rows = 0;
        read.addBindValue(last);
        read.addBindValue(refilterBatch);
        if (!read.exec()) {
            fail(read.lastError().text());
            return -1;
        }
        while (read.next()) {
            ++rows;
            last = read.value(0).toLongLong();
            std::optional<QString> text;
            const auto body = [&read, &text] {
                if (!text)
                    text = filterBody(read.value(3).toString(), read.value(4).toString(), read.value(5).toString(),
                                      read.value(6).toString());
                return *text;
            };
            const QString title = read.value(1).toString(), author = read.value(2).toString();
            if (!alone.evaluateLazily(title, body, author).markRead || hides.evaluateLazily(title, body, author).hidden)
                continue;
            Match match{last, {}};
            for (int column = 0; column < compared; ++column)
                match.text << read.value(1 + column);
            matches << match;
        }
        if (read.lastError().isValid()) {
            fail(read.lastError().text());
            return -1;
        }
        read.finish();
        const bool done = rows < refilterBatch;
        if (matches.isEmpty()) {
            if (done)
                break;
            continue;
        }
        if (stop())
            break;
#ifdef READSTR_TESTS
        if (filterWriteHook)
            filterWriteHook();
#endif
        bool began = false;
        for (int attempt = 0; attempt < 3 && !began; ++attempt)
            began = begin();
        if (!began)
            return -1;
        bool stale = false;
        int written = 0;
        QList<ReadChange> batch;
        const bool ok = [&] {
            // Rules saved since, even the same ones again, end it: the rule
            // asked for may be another now, or gone. What is marked stays
            // marked; it was the rule's when it was written.
            QStringList sourceNow;
            qint64 savesNow = 0;
            if (!state(&sourceNow, &savesNow))
                return false;
            stale = savesNow != saves || sourceNow != source;
            if (stale)
                return true;
            StoreQuery update(m_db), readAt(m_db);
            // An item read meanwhile, or whose text changed, is left as it is.
            update.prepare(updateSql);
            if (changes)
                readAt.prepare(QStringLiteral("SELECT read_at FROM items WHERE id = ?"));
            const qint64 now = QDateTime::currentSecsSinceEpoch();
            for (const Match &match : std::as_const(matches)) {
                // Read under this batch's write lock, so it is the time the
                // update below replaces.
                ReadChange change{match.id, {false, std::nullopt}, {true, now}};
                if (changes) {
                    readAt.addBindValue(match.id);
                    if (!readAt.exec())
                        return fail(readAt.lastError().text());
                    if (readAt.next() && !readAt.value(0).isNull())
                        change.before.readAt = readAt.value(0).toLongLong();
                    readAt.finish();
                }
                update.addBindValue(now);
                update.addBindValue(match.id);
                for (const QVariant &value : match.text)
                    update.addBindValue(value);
                if (!update.exec())
                    return fail(update.lastError().text());
                if (update.numRowsAffected() == 1 && changes)
                    batch << change;
                written += update.numRowsAffected();
            }
            return true;
        }();
        if (!ok) {
            rollback();
            return -1;
        }
        if (!commit())
            return -1;
        count += written;
        if (marked)
            *marked = count;
        if (changes) {
            kept += batch.size();
            if (kept > maxChanges) {
                *changes = {};
                changes = nullptr;
                if (overflow)
                    *overflow = true;
            } else {
                *changes << batch;
            }
        }
        if (done || stale)
            break;
    }
    return count;
}

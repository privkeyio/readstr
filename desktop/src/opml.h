#pragma once

#include <QByteArray>
#include <QList>
#include <QString>
#include <QStringList>

// OPML import and export, ported from the web app (src/lib/opml.ts) so files
// move between the two. Folders are outline nesting; the `category` attribute
// holds comma-separated tags. An entry of it that starts with a slash is a
// folder path, as OPML 2.0 allows ("/Tech/News"), and is not read as a tag.
// The attribute has no escape for a comma, so an export leaves out a tag
// that holds one, as it does one that XML cannot carry as it is, one with
// spaces around it, and one that starts with a slash, rather than write it
// as something else. Input is bounded and entities are never expanded; a
// malformed file yields nothing rather than part of it.
namespace Opml {
inline constexpr qint64 maxBytes = 8 * 1024 * 1024;
inline constexpr int maxOutlines = 5000;
inline constexpr int maxDepth = 64;
// The most tags read from one outline's `category` attribute, four times
// what a feed can carry (Sync::maxTagsPerFeed), so refused and repeated
// ones leave room for the rest; those after them are not read.
inline constexpr int maxTagsPerOutline = 400;

struct Outline {
    QString title;
    QString xmlUrl;
    QString npub;
    QString folder;
    QStringList tags;
};

struct ExportFeed {
    // "RSS", "NOSTR", or "NOSTR_VIDEO", as in the web app.
    QString type = QStringLiteral("RSS");
    QString url;
    QString title;
    QString category;
    QStringList tags;
};

struct Plan {
    QList<Outline> toAdd;
    int skipped = 0;
};

QList<Outline> parse(const QByteArray &xml, QString *error = nullptr);
QByteArray build(const QList<ExportFeed> &feeds);
// Drops outlines already subscribed (or repeated in the file), comparing
// URLs with Store::urlKey and npubs case-insensitively. Folders become
// categories, which is how the desktop app organizes feeds.
Plan plan(const QList<Outline> &parsed, const QStringList &existingUrls, const QStringList &existingNpubs = {});
}

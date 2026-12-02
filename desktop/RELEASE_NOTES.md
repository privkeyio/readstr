# desktop-v0.1.0

The first release of Readstr for Omarchy, a native desktop feed reader built
with C++ and Qt Quick. It keeps its library on your machine and syncs with the
Readstr web app over Nostr when you give it an npub.

## What it does

- Reads RSS, Atom, and JSON Feed, plus Nostr long-form articles (NIP-23) and
  videos (NIP-71) by the authors you follow by npub or nprofile.
- One window with three panes (sources, articles, reader), driven from the
  keyboard with the same keys as [omafeed](https://github.com/pch/omafeed)
  where they overlap. `?` lists every shortcut. The window follows
  the Omarchy theme and language as they change, in English, Danish,
  Portuguese, Brazilian Portuguese, and Russian.
- Shows articles as a strict subset of HTML, with no scripts, styles, frames,
  or forms. Remote images are not loaded unless you ask for them, per article
  (`I`) or for every article (Settings), because loading them tells the
  image's host what you read.
- Plays Nostr videos in mpv through `readstr play`, which sends mpv's
  traffic through a local proxy that refuses addresses on this machine or the
  local network.
- Full-text search of the selected source (`Ctrl+F`), keyword filters that
  hide, highlight, or mark articles read (with RE2 regular expressions),
  saved views, categories with colors and icons, tags, OPML import and
  export, and undo and redo (`Ctrl+Z`, `Ctrl+Shift+Z`) for the last 100
  changes.
- Syncs with the web app over Nostr. It pulls the subscription list, read
  articles, and saved views (kinds 30404, 30405, 30406) with only your npub.
  It publishes the subscription list and saved views too once you store your
  signing key in the desktop keyring (Secret Service) or pair a NIP-46 remote
  signer such as Amber, and press "Publish now" once for that npub. Read
  articles are published only if you also tick "Also publish my read
  articles (public)" in the Sync dialog, which is off by default because the
  list is public. Nothing is published before that.
- Refreshes feeds when the window opens and about every 30 minutes while it
  stays open. Nothing refreshes while the window is closed.
- Has a headless command line (`readstr feeds`, `articles`, `search`,
  `subscribe`, `refresh`, `import`, `export`, `sync`, `count`, and more), most
  of it with stable `--json` output for scripts and agents.
- Ships a bar widget for the Omarchy shell that shows the unread count and
  opens Readstr when clicked.

See [desktop/README.md](https://github.com/privkeyio/readstr/blob/desktop-v0.1.0/desktop/README.md)
for the details and the limits of each feature.

## Requirements

- Omarchy, or Arch Linux with a Wayland session. The package is built for
  x86_64 and aarch64.
- The PKGBUILD's runtime dependencies: `qt6-base`, `qt6-declarative`,
  `qt6-svg`, `qt6-wayland`, `qt6-websockets`, `qt6-imageformats`,
  `sqlite>=3.43`, `libsecp256k1`, `openssl`, `qrencode`, `re2`,
  `xdg-desktop-portal`, and `mpv`. SQLite must be 3.43 or later because
  search needs FTS5's contentless deletes, and Readstr refuses to open the
  library without them.
- To build: `base-devel` (which brings `pkgconf`, needed to find re2), plus
  `qmake6` from `qt6-base`.
- To play videos: Linux 6.7 or later with Landlock (ABI 4), because
  `readstr play` refuses to run mpv when it cannot confine mpv's network
  connections.
- To store a signing key or a remote signer pairing: a Secret Service
  provider, such as GNOME Keyring, KeePassXC, or KWallet's bridge. Without
  one, Readstr can still pull with an npub but cannot publish.

## Install from source

Readstr is not in the Omarchy package repository yet, so
`omarchy pkg add readstr` does not work for this release. Build and install
the package from the release's "Source code (tar.gz)" download with makepkg:

```sh
tar -xzf readstr-desktop-v0.1.0.tar.gz
cd readstr-desktop-v0.1.0/desktop/pkgbuild
makepkg -si
```

Readstr then appears in the app launcher (`Super + Space`), and `readstr` is
on your PATH.

The package installs the bar widget in `/usr/share/readstr/shell-plugin/`,
because Omarchy loads shell plugins only from `~/.config/omarchy/plugins/`,
which a package cannot write. Link it in once and enable it:

```sh
ln -s /usr/share/readstr/shell-plugin ~/.config/omarchy/plugins/readstr
omarchy plugin enable readstr
```

If `enable` says the plugin is not known, the shell has not seen the link
yet: run `omarchy-shell shell rescanPlugins` and enable it again.

## Known issues

The bar widget:

- The bar widget has not yet been tried in a live Omarchy shell. Please
  report anything that looks wrong.
- After upgrading the package, the widget keeps running the old code until
  you run `omarchy restart shell`.
- Clicking the widget focuses the first window whose app id or title is
  exactly "Readstr" (in any letter case), so another window titled "Readstr"
  can be focused instead of the app.

Video playback:

- mpv's TCP connections are confined to the video proxy's port, not to its
  address, because Landlock rules can name only ports. A service listening
  on that same port elsewhere on your local network stays reachable by mpv,
  although the port is chosen at random each time. Landlock does not limit
  UDP or local sockets at all.

Sync:

- Readstr asks a fixed list of relays (relay.damus.io, relay.primal.net,
  nos.lol, relay.snort.social) unless you set `READSTR_RELAYS`. It does not
  read your relay list (NIP-65).
- Saved views of one feed or one category made in the web app are listed
  greyed out and cannot be opened, because they name the feed or category by
  the web app's own ids. Such views cannot be made on the desktop either.
- Saved views changed before you set an npub are not published once you set
  one, unless the relays hold no list of views for that npub.
- Deletions do not sync: deleting a saved view here leaves it in the web app.
  Without a signing key or remote signer, a feed unsubscribed here comes back
  with the next newer subscription list the web app publishes.
- The command line does not publish. A change made there goes out with the
  window's next publish.
- There is no keyboard shortcut that only syncs. `Ctrl+R` refreshes the
  feeds and then pulls, and `readstr sync` pulls from a terminal.

Feeds and reading:

- When a feed moves permanently (HTTP 301 or 308), Readstr follows the
  redirect on every refresh but keeps the old address.
- Named entities other than the most common ones (`&amp;`, `&nbsp;`,
  `&mdash;` and the like), such as `&eacute;`, show as written instead of as
  the letter, and search finds them only as written.
- Search drops words made only of emoji or other symbols.
- "Load remote images" is one setting for every feed; it cannot be turned on
  or off per feed.
- Some markup does not render: MathML is dropped, KaTeX shows its flattened
  copy, and MathJax shows its TeX source. Table cells lose `colspan` and
  `rowspan`, and a table's caption is lost. Code blocks have no background
  or highlighting, task-list checkboxes lose their state, Markdown footnotes
  show as `[^1]`, and links to a `#fragment` in the same article open the
  browser instead of scrolling. `O` opens the original in the browser.

The window:

- Tab does not move to the buttons at the bottom of dialogs, or to the
  buttons in the Sync dialog, so publishing ("Publish now") needs a mouse
  click. Enter confirms and Esc closes a dialog.
- Tags that show as nothing or hide other text (Unicode tag characters, a
  lone zero-width joiner, or combining marks) are accepted when typed.
- When a theme's text or accent colour is too close to its background,
  Readstr adjusts it to reach WCAG AA contrast, but dimmed secondary text,
  such as feed names, dates, and hints, is not adjusted and can fall below
  that in some themes.

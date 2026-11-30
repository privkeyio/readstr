# Rendering fixtures

Each file is one feed (or one Nostr event) holding a single article. Each one
copies the markup structure of one platform or one kind of content, so the
reader can be checked against what real feeds send. All of the content is made
up: there is no third-party article text, and there are no real people or
accounts. Hosts are under reserved names (`example.*`, `.invalid`). Every
fixture was written on 2026-11-30. Each XML file also says what it copies in a
comment at its top.

| File | Copies | Exercises |
|------|--------|-----------|
| `blogger.atom` | Blogger Atom | separator/imageanchor div, `<br>` lines, styled spans |
| `cdata.xml` | RSS generators' CDATA use | split `]]>`, CDATA inside the HTML, comments |
| `cjk.xml` | Chinese, Japanese, and Korean blogs | long unspaced runs, ruby with and without `rp` |
| `code-heavy.xml` | developer blog | highlight.js and Prism spans, a line wider than the column, kbd/samp/var |
| `details-dl.xml` | FAQ and glossary pages | details/summary, dl/dt/dd, mark, del/ins, q, cite, address |
| `embeds.xml` | embed markup | YouTube and Vimeo iframes, X and Instagram blockquotes, CodePen, video, object |
| `emoji.json` | JSON Feed 1.1 | ZWJ sequences, skin tones, flags, keycaps, variation selectors |
| `entities.xml` | escaped HTML in RSS | named Latin-1 entities (bead readstr-lg8), typographic, numeric, double-escaped |
| `footnotes.xml` | Pandoc footnotes | `sup` references, a `section.footnotes` with back links |
| `ghost.xml` | Ghost | kg-card image, callout, bookmark, toggle, and embed cards |
| `github-releases.atom` | GitHub releases Atom | markdown-heading wrappers with an svg anchor, a task list, `tt` |
| `hugo.xml` | Hugo RSS | the whole post escaped in `description`, Chroma inline styles, Goldmark footnotes |
| `images.xml` | modern blog themes | srcset, picture, lazy `data-src`, noscript, no alt, an image in a link, `data:` |
| `jekyll.atom` | Jekyll (jekyll-feed) | Rouge highlighting, a kramdown definition list, abbr, footnotes |
| `lists-quotes.xml` | newsletters | `ol start`, three-level lists, paragraphs in items, nested blockquotes |
| `long-article.xml` | long-read magazine post | 24 sections and 72 paragraphs (generated from a few sentences) |
| `math.xml` | science blogs | sup/sub, MathML, KaTeX output, MathJax delimiters |
| `medium.xml` | Medium | figure/figcaption, `pre` with `<br>`, the 1x1 stat pixel, "originally published" |
| `mixed-bidi.xml` | bilingual blog | English and Arabic paragraphs, Hebrew inside English, `&rlm;`, an override |
| `nip23.json` | NIP-23 long-form event (kind 30023) | Markdown lists, task list, table, fenced code, footnote, raw HTML, `nostr:` |
| `peertube.xml` | PeerTube video RSS | media:group, media:player, a torrent enclosure, an embed iframe |
| `plain-text.xml` | hand-written RSS | a plain-text description with line breaks and a bare URL |
| `podcast.xml` | podcast RSS | itunes tags, an audio enclosure, podcast:chapters, show notes, `<audio>` |
| `rtl-arabic.xml` | Arabic blog | `dir="rtl"`, Arabic-Indic digits, a list, a quote |
| `rtl-hebrew.atom` | Hebrew Atom | `xml:lang="he"`, XHTML content, Latin code and links |
| `substack.xml` | Substack | captioned-image container, picture/srcset, footnote anchors, subscribe form |
| `tables.xml` | documentation tables | caption, thead/tbody/tfoot, colspan/rowspan, 12 columns, a nested table |
| `wordpress-classic.xml` | WordPress, classic editor | wp-caption, srcset, more link, inline styles, "appeared first on" |
| `wordpress-gutenberg.xml` | WordPress, block editor | wp-block-image, table, pullquote, code, YouTube embed, buttons, gallery |
| `youtube.atom` | YouTube channel Atom | yt:videoId and media:group, with no Atom content or summary |

## Using them

`ReadstrTests::renderFixtures`, which `bin/test` runs, loads every fixture
through the real parser (or `NostrSource` and the Markdown path for
`nip23.json`), the sanitizer, and the reader window. It checks that each one
shows text exactly when the parser found some, that nothing runs wider than the
column, and that no QML warning appears.

`bin/render-shots OUTPUT_DIR` runs the same test with `READSTR_RENDER_SHOTS`
set. It saves two PNGs for each article: `NN-name.png` is the window as it
shows the article, and `NN-name-full.png` is the whole article. For every
article with images it then saves `NN-name-images.png` and
`NN-name-images-full.png` with Load remote images on; those images are served
from 127.0.0.1. The shots run offscreen, in a temporary library, in the app's
Material style and default theme, in English, and at the window's default size
of 1200 by 760. Don't commit the PNGs.

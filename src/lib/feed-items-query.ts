export type FeedItemsQueryInput = { feedId?: string; feedIds?: string[]; tags?: string[]; categoryId?: string }

// 'waiting': the view is filtered by tags or a category and the matching feeds
// are not known yet, so asking for items now would list every article.
// 'empty': the filter matches no feed, so the view lists nothing, as on the desktop.
export type FeedItemsQuery =
  | { state: 'waiting' }
  | { state: 'empty' }
  | { state: 'ready'; input: FeedItemsQueryInput }

const isFeedId = (id: unknown): id is string => !!id && typeof id === 'string' && id !== 'undefined'

// `feeds` is the getFeeds result, which the server already narrows to the
// selected tags or category; `feedsLoaded` says whether it has arrived.
export function feedItemsQuery(opts: {
  selectedFeed: string | null
  organizationMode: 'tags' | 'categories'
  selectedTags: string[]
  selectedCategoryId: string | null
  feeds: { id: unknown }[]
  feedsLoaded: boolean
}): FeedItemsQuery {
  if (opts.selectedFeed !== 'all') {
    return { state: 'ready', input: isFeedId(opts.selectedFeed) ? { feedId: opts.selectedFeed } : {} }
  }
  let view: FeedItemsQueryInput | null = null
  if (opts.organizationMode === 'tags') {
    if (opts.selectedTags.length > 0) view = { tags: opts.selectedTags }
  } else if (opts.selectedCategoryId) {
    view = { categoryId: opts.selectedCategoryId }
  }
  if (!view) return { state: 'ready', input: {} }
  if (!opts.feedsLoaded) return { state: 'waiting' }
  // The server filters by the view itself, as getFeeds does, rather than by
  // the matching feeds' ids, which may be more than getFeedItems takes or a
  // GET URL can hold.
  return opts.feeds.some((f) => isFeedId(f.id)) ? { state: 'ready', input: view } : { state: 'empty' }
}

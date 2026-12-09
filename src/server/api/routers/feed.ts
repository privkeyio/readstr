import { z } from 'zod'
import { TRPCError } from '@trpc/server'
import { createTRPCRouter, subscribedProcedure } from '@/server/api/trpc'
import { fetchAndParseFeed } from '@/lib/rss-parser'
import { getNostrFetcher } from '@/lib/nostr-fetcher'
import { withRequestFetcher } from '@/lib/safe-relays'
import { rateLimit } from '@/server/rate-limit'
import { MAX_RELAY_URL_LENGTH, MAX_CLIENT_RELAYS } from '@/lib/relays'
import { discoverFeed } from '@/lib/feed-discovery'
import { READ_SYNC_FEED_IDS_MAX } from '@/lib/read-sync'
import {
  advanceReadListAppliedInputSchema,
  chunk,
  getReadListAppliedInputSchema,
  GUID_QUERY_CHUNK,
  markReadByGuidsInputSchema,
  markReadListAppliedInputSchema,
  readSyncKey,
  ReadSyncGuidCollector,
} from '@/server/read-sync'
import { randomUUID } from 'node:crypto'
import { FeedType, Prisma } from '@prisma/client'
import { nip19 } from 'nostr-tools'
import {
  fetchSubscriptionListFromServer,
  getSyncRelaysFromServer,
  isAcceptableListCreatedAt,
  MAX_SYNC_FEEDS,
  normalizeUrlForComparison,
  normalizeNpub
} from '@/lib/nostr-sync'

function limitPerUser(name: string, pubkey: string, max: number, windowMs: number) {
  const limit = rateLimit(name, pubkey, max, windowMs)
  if (!limit.allowed) {
    throw new TRPCError({
      code: 'TOO_MANY_REQUESTS',
      message: `Too many requests. Try again in ${limit.retryAfterSeconds}s.`,
    })
  }
}

// Unsubscribing only soft-deletes the row, so subscribing again revives it.
// Clearing readListAppliedAt lets read sync apply the pulled list to the feed
// again, as it would to a feed subscribed for the first time.
const REACTIVATE_SUBSCRIPTION = { deletedAt: null, readListAppliedAt: null }
// Feed ids per batched revive query during a subscription list import.
const REVIVE_BATCH_SIZE = 500
// Largest value of a Postgres integer column, as Category.sortOrder
const INT4_MAX = 2147483647

// A tags or category view's filter, shared by getFeeds and getFeedItems so a
// view the sidebar can show is always one whose articles can be listed. Tags
// take no length cap because subscribing and tag edits store tags of any
// length. A category id is a generated cuid or "uncategorized". Neither can
// hold NUL, which Postgres refuses in text, so it is refused here as bad input.
const noNul = (v: string) => !v.includes('\u0000')
const viewFilterSchema = z.object({
  tags: z.array(z.string().refine(noNul, 'Tag must not contain NUL')).max(100).optional(),
  categoryId: z.string().max(100).refine(noNul, 'Category id must not contain NUL').optional(),
})

// The subscriptions a tags or category view lists. getFeeds and getFeedItems
// both filter with it, so a view's articles come from exactly the feeds its
// sidebar shows. A feed matches only when it carries every selected tag, and
// "uncategorized" selects the feeds in no category.
function viewSubscriptionWhere(view?: { tags?: string[]; categoryId?: string }): Prisma.SubscriptionWhereInput {
  const where: Prisma.SubscriptionWhereInput = {}
  if (view?.tags && view.tags.length > 0) {
    where.tags = { hasEvery: view.tags }
  }
  if (view?.categoryId) {
    where.categoryId = view.categoryId === 'uncategorized' ? null : view.categoryId
  }
  return where
}

// Profile discovery opens up to MAX_REQUEST_RELAYS sockets and lookups per
// call, so it gets its own per-user budget.
function limitProfileDiscovery(name: string, pubkey: string) {
  limitPerUser(name, pubkey, 30, 60 * 1000)
}

// Read-status sync budgets. A publish fetches the list at most once per
// 30-second debounce, plus a page close or a settings toggle, so a few a
// minute is plenty. Applying an 8 MiB pulled list takes about 175 calls of
// 48 KB each, so 250 per 10 minutes lets one full pull through. Applying the
// list to newly subscribed feeds (calls scoped with feedIds) sends the whole
// list again, so those calls get a budget of their own: a pull and a cover
// run in the same window then both fit, and neither starves the other. For
// the largest lists that is about one cover run per window: a second feed
// added within it waits for the retry after the window. The cover check runs
// at most once a minute from feeds refetches plus once per subscribe, import
// or pull, and marking feeds applied once per cover run, so those two budgets
// only stop a runaway client.
const READ_GUIDS_FOR_SYNC_PER_MINUTE = 6
const MARK_READ_BY_GUIDS_PER_10_MIN = 250
const MARK_READ_BY_GUIDS_COVER_PER_10_MIN = 250
const READ_SYNC_UNCOVERED_PER_10_MIN = 120
const MARK_READ_LIST_APPLIED_PER_10_MIN = 60
// The applied list's created_at is read once per pull and recorded once per
// applied pull or publish, and publishes are debounced, so this only stops a
// runaway client.
const READ_LIST_APPLIED_CREATED_AT_PER_10_MIN = 120

// Type for subscription with feed include
type SubscriptionWithFeed = Prisma.SubscriptionGetPayload<{ include: { feed: true } }>

// Type for subscription with full feed details including counts
type SubscriptionWithFeedAndCategory = Prisma.SubscriptionGetPayload<{
  include: {
    feed: { include: { _count: { select: { items: true } } } }
    category: true
  }
}>

// Type for feed item with feed
type FeedItemWithFeedAndReads = Prisma.FeedItemGetPayload<{
  include: {
    feed: true
    readItems: true
    favorites: true
  }
}>

// Type for favorite with feed item and feed
type FavoriteWithFeedItem = Prisma.FavoriteGetPayload<{
  include: { feedItem: { include: { feed: true } } }
}>

// Type for category with counts
type CategoryWithCount = Prisma.CategoryGetPayload<{
  include: { _count: { select: { subscriptions: true } } }
}>

// Type for category with subscriptions
type CategoryWithSubscriptions = Prisma.CategoryGetPayload<{
  include: {
    subscriptions: {
      include: {
        feed: { include: { items: true } }
      }
    }
  }
}>

// Habla.news is a dedicated long-form content viewer that handles naddr links well
const NOSTR_ARTICLE_VIEWER_URL = 'https://habla.news'
// Njump.me as fallback for videos and other content
const NOSTR_EVENT_VIEWER_URL = 'https://njump.me'

const buildNostrOriginalUrl = (feedType: FeedType, guid?: string | null, authorNpub?: string | null, dTag?: string | null) => {
  if (!guid) return undefined
  if (feedType !== 'NOSTR' && feedType !== 'NOSTR_VIDEO') return undefined

  try {
    // Decode author npub to hex if available
    let authorHex: string | undefined
    if (authorNpub) {
      try {
        const decoded = nip19.decode(authorNpub)
        if (decoded.type === 'npub') {
          authorHex = decoded.data
        }
      } catch (e) {
        // Ignore invalid npub
      }
    }

    // For NIP-23 long-form articles (NOSTR type), use Habla.news with naddr
    if (feedType === 'NOSTR' && dTag && authorHex) {
      const naddr = nip19.naddrEncode({
        kind: 30023,
        pubkey: authorHex,
        identifier: dTag,
      })
      return `${NOSTR_ARTICLE_VIEWER_URL}/a/${naddr}`
    }

    // Fallback to njump.me with nevent for videos or if d-tag missing
    const nevent = nip19.neventEncode({
      id: guid,
      author: authorHex,
      relays: ['wss://relay.damus.io', 'wss://nos.lol']
    })
    return `${NOSTR_EVENT_VIEWER_URL}/${nevent}`
  } catch (error) {
    console.error('Failed to build Nostr original URL', { feedType, guid, error })
    return undefined
  }
}

const assertCategoryOwnership = async (db: any, userPubkey: string, categoryId: string) => {
  const category = await db.category.findFirst({
    where: { id: categoryId, userPubkey },
    select: { id: true },
  })
  if (!category) {
    throw new TRPCError({ code: 'FORBIDDEN', message: 'Category not found' })
  }
}

// How long a claim on the user's subscription list lasts unless renewed. The
// pull holding it renews it before each write of the apply and before each
// feed lookup, once SUBSCRIPTION_LIST_RENEW_MS has passed since it last did,
// so the lease need only outlast the longest single step between two
// renewals, not the whole apply: that is the lookup of one new feed, which may
// try a dozen URLs at ten seconds each. Four minutes covers that and the
// renewal interval with room to spare, and still frees the list soon after the
// process holding it dies.
// Each server sets and checks the expiry by its own clock, so the margin also
// covers instances whose clocks differ by a little.
export const SUBSCRIPTION_LIST_LEASE_MS = 4 * 60 * 1000
const SUBSCRIPTION_LIST_RENEW_MS = 30 * 1000

type SubscriptionListClaim = {
  token: string
  createdAt: number
  // The updatedAt the claim's writes keep, as getFeeds reads it as the last sync
  syncedAt: Date
  // When the lease was last set, by this server's clock
  renewedAt: number
}

// Thrown when renewing finds that another pull took the claim over after its
// lease ran out, so the apply stops before it writes anything more.
class SubscriptionListClaimLost extends Error {
  constructor() {
    super('Another pull took over the subscription list claim')
  }
}

// Matches a preference row whose watermark is older than a list created at
// createdAt, so a list is applied, and the watermark moved, only forward.
const watermarkBefore = (createdAt: number) => ({
  OR: [{ lastSubscriptionSyncCreatedAt: null }, { lastSubscriptionSyncCreatedAt: { lt: BigInt(createdAt) } }],
})

// Writes to the user's preference row where `where` holds, without moving the
// last sync time: Prisma stamps updatedAt on any write that leaves it out, so
// the write gives back the value the claim last saw. When another write moved
// it since, as a pull that synced meanwhile does, giving the old value back
// would reopen that pull's throttle, so the write stamps the time now instead,
// which is no earlier. Returns the number of rows written.
const updateKeepingSyncTime = async (
  db: any,
  claim: SubscriptionListClaim,
  where: Record<string, unknown>,
  data: Record<string, unknown>,
): Promise<number> => {
  const kept = await db.userPreference.updateMany({
    where: { ...where, updatedAt: claim.syncedAt },
    data: { ...data, updatedAt: claim.syncedAt },
  })
  if (kept.count > 0) return kept.count
  const now = new Date()
  const { count } = await db.userPreference.updateMany({ where, data: { ...data, updatedAt: now } })
  if (count > 0) claim.syncedAt = now
  return count
}

// Claims the user's subscription list for applying the one created at
// createdAt, or returns null when another pull holds it or a list as new was
// already applied. Checking the watermark in the same conditional write means a
// list older than one applied since this pull read it is never applied.
const claimSubscriptionList = async (
  db: any,
  userPubkey: string,
  prefs: { updatedAt: Date } | null,
  createdAt: number,
): Promise<SubscriptionListClaim | null> => {
  const now = new Date()
  // getFeeds takes updatedAt as the last sync, so the claim keeps it: a pull
  // that throws before it ends must not hold off the next one.
  const claim: SubscriptionListClaim = {
    token: randomUUID(),
    createdAt,
    syncedAt: prefs?.updatedAt ?? new Date(0),
    renewedAt: now.getTime(),
  }
  const data = {
    subscriptionListClaimToken: claim.token,
    subscriptionListClaimUntil: new Date(now.getTime() + SUBSCRIPTION_LIST_LEASE_MS),
  }
  try {
    if (!prefs) {
      try {
        await db.userPreference.create({ data: { userPubkey, ...data, updatedAt: claim.syncedAt } })
        return claim
      } catch (e) {
        // Another request created the row first, so it is claimed as any other
        if (!(e instanceof Prisma.PrismaClientKnownRequestError && e.code === 'P2002')) throw e
      }
    }
    const count = await updateKeepingSyncTime(
      db,
      claim,
      {
        userPubkey,
        AND: [
          { OR: [{ subscriptionListClaimUntil: null }, { subscriptionListClaimUntil: { lt: now } }] },
          watermarkBefore(createdAt),
        ],
      },
      data,
    )
    return count === 1 ? claim : null
  } catch (e) {
    // A write that failed in flight may still have committed the claim, which
    // would hold off every pull until its lease ran out. Releasing it by its
    // token frees it at once if so, and changes nothing if it never committed.
    await releaseSubscriptionList(db, userPubkey, claim)
    throw e
  }
}

// Extends the claim's lease once SUBSCRIPTION_LIST_RENEW_MS has passed since it
// was last set, so each write of the apply starts with most of a lease left.
// Throws SubscriptionListClaimLost when another pull holds the claim now: it
// may have applied a newer list since, which this one must not write over.
const keepSubscriptionList = async (db: any, userPubkey: string, claim: SubscriptionListClaim) => {
  const now = Date.now()
  if (now - claim.renewedAt < SUBSCRIPTION_LIST_RENEW_MS) return
  const count = await updateKeepingSyncTime(
    db,
    claim,
    { userPubkey, subscriptionListClaimToken: claim.token },
    { subscriptionListClaimUntil: new Date(now + SUBSCRIPTION_LIST_LEASE_MS) },
  )
  if (count === 0) throw new SubscriptionListClaimLost()
  claim.renewedAt = now
}

// Clears the claim only while this pull still holds it, so a pull whose lease
// ran out cannot free the list while another pull applies one.
const releaseSubscriptionList = async (db: any, userPubkey: string, claim: SubscriptionListClaim) => {
  try {
    await updateKeepingSyncTime(
      db,
      claim,
      { userPubkey, subscriptionListClaimToken: claim.token },
      { subscriptionListClaimToken: null, subscriptionListClaimUntil: null },
    )
  } catch (e) {
    // The lease frees the list when it runs out.
    console.error('❌ Auto-sync error releasing the subscription list:', e)
  }
}

const refreshAllUserFeedsInternal = async (db: any, userPubkey: string, force = false) => {
  // 1. Get all active subscriptions for this user
  const subscriptions = await db.subscription.findMany({
    where: { userPubkey: userPubkey, deletedAt: null },
    include: { feed: true },
  })

  // 2. Identify unique active feeds that need refreshing
  const feedsToRefresh = subscriptions
    .map((s: any) => s.feed)
    .filter((f: any) => f.isActive)

  // Deduplicate by feed ID to avoid double-processing
  const uniqueFeeds = Array.from(new Map(feedsToRefresh.map((f: any) => [f.id, f])).values())

  const results = {
    total: uniqueFeeds.length,
    refreshed: 0,
    newItems: 0,
    errors: [] as string[],
  }

  if (uniqueFeeds.length === 0) return results

  // 3. Process feeds with a concurrency limit to prevent resource exhaustion
  const CONCURRENCY_LIMIT = 5
  // Throttle individual feed fetches: don't hit the same feed more than once every 5 minutes globally
  const GLOBAL_REFRESH_COOLDOWN_MS = 5 * 60 * 1000

  for (let i = 0; i < uniqueFeeds.length; i += CONCURRENCY_LIMIT) {
    const chunk = uniqueFeeds.slice(i, i + CONCURRENCY_LIMIT)

    await Promise.all(chunk.map(async (feed: any) => {
      try {
        // Global cooldown check: skip if recently fetched by ANY user (unless forced)
        const now = new Date()
        const isCooldownActive = feed.lastFetchedAt && (now.getTime() - feed.lastFetchedAt.getTime() < GLOBAL_REFRESH_COOLDOWN_MS)
        if (isCooldownActive && !force) {
          results.refreshed++
          return
        }

        let fetchedItems: any[] = []

        // A. Handle RSS Feeds
        if (feed.type === 'RSS' && feed.url) {
          const parsedFeed = await fetchAndParseFeed(feed.url)
          fetchedItems = parsedFeed.items.map((item: any) => ({
            feedId: feed.id,
            title: item.title || 'Untitled',
            content: item.content || '',
            author: item.author,
            publishedAt: item.publishedAt,
            url: item.url || null,
            guid: item.guid || item.url || null,
            videoId: item.videoId,
            embedUrl: item.embedUrl,
            thumbnail: item.thumbnail,
          }))
        }
        // B. Handle Nostr Feeds
        else if ((feed.type === 'NOSTR' || feed.type === 'NOSTR_VIDEO') && feed.npub) {
          const nostrFetcher = getNostrFetcher()
          if (feed.type === 'NOSTR') {
            const posts = await nostrFetcher.fetchLongFormPosts(feed.npub, 50, feed.lastFetchedAt || undefined)
            fetchedItems = posts.map((post: any) => ({
              feedId: feed.id,
              title: post.title || 'Untitled',
              content: post.content || '',
              author: post.author,
              publishedAt: post.publishedAt,
              url: post.url || null,
              guid: post.id, // Event ID as GUID
            }))
          } else {
            const videos = await nostrFetcher.fetchVideoEvents(feed.npub, 50, feed.lastFetchedAt || undefined)
            fetchedItems = videos.map((video: any) => ({
              feedId: feed.id,
              title: video.title || 'Untitled Video',
              content: video.content || '',
              author: video.author,
              publishedAt: video.publishedAt,
              url: video.videoUrl || null,
              guid: video.id, // Event ID as GUID
              embedUrl: video.embedUrl,
              thumbnail: video.thumbnail,
            }))
          }
        }

        // 4. Update feed metadata (timestamp)
        await db.feed.update({
          where: { id: feed.id },
          data: { lastFetchedAt: new Date() },
        })

        // 5. Bulk insert new items
        if (fetchedItems.length > 0) {
          // Filter out items without a GUID (Prisma requirement for unique constraint)
          const validItems = fetchedItems.filter((item: any) => item.guid)

          if (validItems.length > 0) {
            const created = await db.feedItem.createMany({
              data: validItems,
              skipDuplicates: true,
            })
            results.newItems += created.count
          }
        }

        results.refreshed++
      } catch (error) {
        const errorMsg = error instanceof Error ? error.message : 'Unknown error'
        results.errors.push(`Failed to refresh ${feed.title || feed.id}: ${errorMsg}`)
        console.error(`❌ Sync error for feed ${feed.id}:`, error)
      }
    }))
  }

  return results
}

export const feedRouter = createTRPCRouter({
  // Update user's Nostr relays (deprecated - relays are managed client-side now)
  updateNostrRelays: subscribedProcedure
    .input(z.object({
      relays: z.array(z.string()).max(50),
    }))
    .mutation(async ({ ctx, input }) => {
      // This endpoint is kept for backward compatibility but no longer stores relays
      // Relays are now managed client-side in localStorage
      return { success: true }
    }),

  // Get all user feeds with unread counts
  getFeeds: subscribedProcedure
    .input(viewFilterSchema.extend({
      autoSync: z.boolean().default(true),
      forceSync: z.boolean().optional(),
    }).optional())
    .query(async ({ ctx, input }) => {
      // 1. Check for automatic sync if enabled
      if (input?.autoSync !== false) {
        // Set while this pull holds the claim on the user's subscription list
        let listClaim: SubscriptionListClaim | null = null
        try {
          // Get user preferences for relays and last sync
          const prefs = await ctx.db.userPreference.findUnique({
            where: { userPubkey: ctx.nostrPubkey },
          })

          // Only sync if never synced, synced more than 15 minutes ago, or forced
          const lastSync = prefs?.updatedAt
          const SYNC_INTERVAL = 15 * 60 * 1000 // 15 minutes
          const syncThreshold = new Date(Date.now() - SYNC_INTERVAL)

          if (!lastSync || lastSync < syncThreshold || input?.forceSync === true) {
            // Sampled before the fetch, so an edit made while it ran counts as newer
            const pullStartedAt = Date.now()
            // Use default relays for sync
            const remoteResult = await fetchSubscriptionListFromServer(ctx.nostrPubkey)
            // created_at comes from a relay; the fetch already skips invalid or
            // future-dated events, and this keeps any that slip through away
            // from Date, Prisma and BigInt.
            const remoteCreatedAt = isAcceptableListCreatedAt(remoteResult.createdAt)
              ? remoteResult.createdAt
              : undefined

            // Ignore stale events: a relay must not roll back state with an
            // equal-or-older subscription list than the one we last applied.
            const remoteIsFresh =
              remoteCreatedAt != null &&
              (prefs?.lastSubscriptionSyncCreatedAt == null ||
                remoteCreatedAt > Number(prefs.lastSubscriptionSyncCreatedAt))

            if (remoteResult.success && remoteResult.data) {
              const remoteList = remoteResult.data

              // Two pulls of one account may overlap, and the one with the
              // older list must not undo the other's. Only the pull holding the
              // claim applies its list; another leaves the watermark as it is,
              // so the list it skipped stays newer than the watermark. It still
              // records this pull as the last sync below, so the next getFeeds
              // takes that list up once the sync interval has passed, or at
              // once when it forces a sync.
              listClaim = remoteIsFresh
                ? await claimSubscriptionList(ctx.db, ctx.nostrPubkey, prefs, remoteCreatedAt)
                : null
              const applyList = listClaim !== null
              // Called before each write of the apply; throws once the claim is lost
              const keepClaim = async () => {
                if (listClaim) await keepSubscriptionList(ctx.db, ctx.nostrPubkey, listClaim)
              }

              // A feed unsubscribed before the list was published is missing
              // locally, so the list revives it. One unsubscribed since counts
              // as local, so an older list cannot undo the unsubscribe.
              const remoteListAt = new Date((remoteCreatedAt ?? 0) * 1000)
              // A list dated ahead of this server's clock by an allowed skew
              // says nothing of edits made here before its created_at.
              const editGuardAt = new Date(Math.min(remoteListAt.getTime(), pullStartedAt))

              const allSubs: SubscriptionWithFeed[] = await ctx.db.subscription.findMany({
                where: { userPubkey: ctx.nostrPubkey },
                include: { feed: true },
              })
              const isLocal = (s: SubscriptionWithFeed) => s.deletedAt === null || s.deletedAt >= remoteListAt
              const rssKey = (url: string) => `RSS:${normalizeUrlForComparison(url)}`
              const npubKey = (value: string) => `NOSTR:${normalizeNpub(value)}`
              const subKey = (s: SubscriptionWithFeed) =>
                s.feed.type === 'RSS' ? rssKey(s.feed.url!) : npubKey(s.feed.npub || s.feed.url!)
              const isHttpUrl = (value: string) => /^\s*https?:\/\//i.test(value)
              // An RSS URL with an npub in it, as a bridge's, deletes that RSS
              // feed, not the npub's Nostr feed.
              const remoteDeletedNpubs = new Set((remoteList.deleted ?? []).filter((d) => !isHttpUrl(d)).map(npubKey))

              // The list names an npub for the main or the video feed alike, so
              // a local video row only stands in for its main feed when the list
              // also records that npub as deleted, as it does after the user
              // dropped the main feed but kept the videos.
              const localKeys = new Set(
                allSubs
                  .filter((s) => isLocal(s) && (s.feed.type !== 'NOSTR_VIDEO' || remoteDeletedNpubs.has(subKey(s))))
                  .map(subKey)
              )

              // Rows unsubscribed before the list, by normalized URL or npub, so
              // a list entry spelled differently still revives the same row.
              const revivable = new Map<string, SubscriptionWithFeed>()
              const revivableVideo = new Map<string, SubscriptionWithFeed>()
              for (const s of allSubs) {
                if (isLocal(s)) continue
                if (s.feed.type === 'NOSTR_VIDEO') revivableVideo.set(subKey(s), s)
                else revivable.set(subKey(s), s)
              }

              // The list's tag and category entries by the key of the feed they are
              // about. One spelled as the list lists a feed is about that feed,
              // of that kind; any other goes by its shape, an http(s) URL being
              // an RSS feed, so an entry spelled differently still finds its
              // feed. An exact entry wins over one that only normalizes to the
              // same key, so an RSS URL with an npub in it never speaks for that
              // npub's Nostr feed, nor an npub for the RSS feed.
              const exactRss = new Set(remoteList.rss.map((u) => u.trim()))
              const exactNostr = new Set(remoteList.nostr.map((n) => n.trim()))
              const entriesByKey = <T>(map: Record<string, T> | undefined, clean: (value: T) => T) => {
                const exact = new Map<string, T>()
                const spelled = new Map<string, T>()
                for (const [entryKey, value] of Object.entries(map ?? {})) {
                  const k = entryKey.trim()
                  const isExact = exactRss.has(k) || exactNostr.has(k)
                  const isRss = exactRss.has(k) || (!exactNostr.has(k) && (isHttpUrl(k) || !/npub1/i.test(k)))
                  const key = isRss ? rssKey(k) : npubKey(k)
                  const target = isExact ? exact : spelled
                  if (!target.has(key)) target.set(key, clean(value))
                }
                for (const [key, value] of spelled) if (!exact.has(key)) exact.set(key, value)
                return exact
              }
              // Tags trimmed, without empty ones or exact repeats; they and
              // category names stay case-sensitive, as on the desktop.
              const cleanTags = (tags: string[]) => [...new Set(tags.map((t) => t.trim()).filter(Boolean))]
              const remoteTags = entriesByKey(remoteList.tags, cleanTags)
              const remoteCategories = entriesByKey(remoteList.categories, (c) => c)
              // Feeds whose category entry was dropped as invalid
              const droppedCategories = entriesByKey(
                Object.fromEntries((remoteList.droppedCategoryKeys ?? []).map((k) => [k, true])),
                (v) => v
              )
              // The list's tags for a row of the given type. The list has one
              // entry per npub, which older publishes filled from the video
              // feed, so a main Nostr feed only keeps a 'video' tag it has; a
              // video feed always has one.
              const withoutVideo = (tags: string[]) => tags.filter((t) => t !== 'video')
              const tagsForRow = (type: string, listTags: string[], current: string[] = []) => {
                if (type === 'NOSTR_VIDEO') return listTags.includes('video') ? listTags : [...listTags, 'video']
                if (type === 'NOSTR' && !current.includes('video')) return withoutVideo(listTags)
                return listTags
              }
              // Each category's color and icon: those of the first entry naming
              // it that gives either, as the desktop picks them.
              type Style = { color?: string; icon?: string }
              const pickStyle = <K>(styles: Map<K, Style>, key: K, { color, icon }: Style) => {
                const found = styles.get(key)
                if (!found || (!found.color && !found.icon && (color || icon))) styles.set(key, { color, icon })
              }
              const remoteCategoryEntries = Object.values(remoteList.categories ?? {}).filter((c) => c.name.trim())

              // The user's categories by name, loaded once, and the one a list
              // entry names, created with the list's color and icon when missing.
              type UserCategory = Prisma.CategoryGetPayload<object>
              let userCategories: Map<string, UserCategory> | undefined
              let nextSortOrder = 0
              const loadCategories = async () => {
                if (!userCategories) {
                  const found = await ctx.db.category.findMany({ where: { userPubkey: ctx.nostrPubkey } })
                  userCategories = new Map(found.map((c) => [c.name, c]))
                  nextSortOrder = Math.min(found.reduce((max, c) => Math.max(max, c.sortOrder), -1) + 1, INT4_MAX)
                }
                return userCategories
              }
              // A name matches exactly, else trimmed, so a name the web stored
              // with spaces at its ends maps back to its own category; one it
              // creates is trimmed.
              const findCategory = (categories: Map<string, UserCategory>, rawName: string) =>
                categories.get(rawName) ?? categories.get(rawName.trim())
              // A created name is trimmed, so the entries naming it are those of
              // that trimmed name that name no loaded category exactly.
              let newCategoryStyles: Map<string, Style> | undefined
              const categoryIdFor = async (category: { name: string } | undefined): Promise<string | null> => {
                const name = category?.name.trim()
                if (!category || !name) return null
                const categories = await loadCategories()
                const existing = findCategory(categories, category.name)
                if (existing) return existing.id
                if (!newCategoryStyles) {
                  newCategoryStyles = new Map()
                  for (const entry of remoteCategoryEntries) {
                    if (entry.name === entry.name.trim() || !categories.has(entry.name)) pickStyle(newCategoryStyles, entry.name.trim(), entry)
                  }
                }
                const style = newCategoryStyles.get(name)
                let created: UserCategory | null
                await keepClaim()
                try {
                  created = await ctx.db.category.create({
                    data: {
                      userPubkey: ctx.nostrPubkey,
                      name,
                      color: style?.color || undefined,
                      icon: style?.icon || undefined,
                      // Past the Int4 maximum they share it rather than fail
                      sortOrder: Math.min(nextSortOrder++, INT4_MAX),
                    },
                  })
                } catch (e) {
                  // A concurrent sync may have created it first
                  created = await ctx.db.category.findFirst({ where: { userPubkey: ctx.nostrPubkey, name } })
                  if (!created) throw e
                }
                categories.set(name, created)
                return created.id
              }

              // Identify new feeds from remote
              const feedsToAdd: Array<{ key: string; type: 'RSS' | 'NOSTR'; url: string; tags: string[]; category?: { name: string; color?: string; icon?: string } }> = []
              const queuedKeys = new Set<string>()
              const queueFeed = (type: 'RSS' | 'NOSTR', url: string, key: string) => {
                if (localKeys.has(key) || queuedKeys.has(key)) return
                queuedKeys.add(key)
                feedsToAdd.push({
                  key,
                  type,
                  url,
                  tags: remoteTags.get(key) ?? [],
                  category: remoteCategories.get(key),
                })
              }
              for (const rssUrl of remoteList.rss) queueFeed('RSS', rssUrl, rssKey(rssUrl))
              for (const npub of remoteList.nostr) queueFeed('NOSTR', npub, npubKey(npub))

              let applyFailed = false
              if (applyList && feedsToAdd.length > 0) {
                // Revivals batched by the tags and category they get
                const revives = new Map<string, { tags: string[]; categoryId: string | null; feedIds: string[] }>()
                const queueRevive = (feedId: string, tags: string[], categoryId: string | null) => {
                  const group = JSON.stringify([tags, categoryId])
                  const entry = revives.get(group) ?? { tags, categoryId, feedIds: [] }
                  entry.feedIds.push(feedId)
                  revives.set(group, entry)
                }

                for (const feed of feedsToAdd) {
                  // An npub in both nostr and deleted means the user kept the
                  // videos but dropped the main feed, so only the video comes back.
                  const videoOnly = feed.type === 'NOSTR' && remoteDeletedNpubs.has(feed.key)
                  const video = feed.type === 'NOSTR' ? revivableVideo.get(feed.key) : undefined
                  if (videoOnly && !video) continue
                  try {
                    let categoryId: string | null
                    try {
                      categoryId = await categoryIdFor(feed.category)
                    } catch (e) {
                      if (e instanceof SubscriptionListClaimLost) throw e
                      applyFailed = true
                      console.error(`❌ Auto-sync error creating category ${feed.category?.name}:`, e)
                      continue
                    }

                    // A revived row takes the list's tags and category, as a
                    // resubscribe takes the ones the user picks.
                    const deleted = videoOnly ? undefined : revivable.get(feed.key)
                    if (deleted || videoOnly) {
                      if (deleted) queueRevive(deleted.feedId, tagsForRow(deleted.feed.type, feed.tags, deleted.tags), categoryId)
                      if (video) queueRevive(video.feedId, tagsForRow('NOSTR_VIDEO', feed.tags), categoryId)
                      continue
                    }

                    let feedUrl = feed.url
                    let feedRecord = await ctx.db.feed.findFirst({
                      where: feed.type === 'RSS'
                        ? { type: 'RSS', url: feedUrl }
                        : { type: 'NOSTR', npub: feed.url, title: { not: { endsWith: '(Videos)' } } }
                    })

                    if (!feedRecord) {
                      if (feed.type === 'RSS') {
                        // Renewed before the lookup as well as before the
                        // write, since a feed that is not found writes
                        // nothing, and a run of them would otherwise let the
                        // lease lapse while this pull is still working.
                        await keepClaim()
                        const discovery = await discoverFeed(feedUrl)
                        if (discovery.found) {
                          feedUrl = discovery.feedUrl!
                          await keepClaim()
                          feedRecord = await ctx.db.feed.create({
                            data: {
                              type: 'RSS',
                              url: feedUrl,
                              title: discovery.title || new URL(feedUrl).hostname,
                            }
                          })
                        }
                      } else {
                        await keepClaim()
                        feedRecord = await ctx.db.feed.create({
                          data: {
                            type: 'NOSTR',
                            npub: feed.url,
                            title: `Nostr Feed (${feed.url.slice(0, 8)}...)`,
                          }
                        })
                      }
                    }

                    if (feedRecord) {
                      // Discovery can land on a row the list spelled differently.
                      // Only one unsubscribed before the list is revived; an
                      // active one, perhaps subscribed meanwhile, keeps its tags,
                      // category and read sync coverage.
                      await keepClaim()
                      await ctx.db.subscription.updateMany({
                        where: { userPubkey: ctx.nostrPubkey, feedId: feedRecord.id, deletedAt: { lt: remoteListAt } },
                        data: { ...REACTIVATE_SUBSCRIPTION, tags: tagsForRow(feed.type, feed.tags), categoryId },
                      })
                      await ctx.db.subscription.upsert({
                        where: {
                          userPubkey_feedId: {
                            userPubkey: ctx.nostrPubkey,
                            feedId: feedRecord.id,
                          }
                        },
                        create: {
                          userPubkey: ctx.nostrPubkey,
                          feedId: feedRecord.id,
                          tags: tagsForRow(feed.type, feed.tags),
                          categoryId,
                        },
                        update: {},
                      })
                    }
                  } catch (e) {
                    if (e instanceof SubscriptionListClaimLost) throw e
                    applyFailed = true
                    console.error(`❌ Auto-sync error adding feed ${feed.url}:`, e)
                  }
                }

                // The deletedAt condition makes each revive atomic: a row the
                // user resubscribed to meanwhile is active and keeps its choices,
                // and a retry of the same list skips the batches already done.
                for (const { tags, categoryId, feedIds } of revives.values()) {
                  for (let i = 0; i < feedIds.length; i += REVIVE_BATCH_SIZE) {
                    await keepClaim()
                    try {
                      await ctx.db.subscription.updateMany({
                        where: {
                          userPubkey: ctx.nostrPubkey,
                          feedId: { in: feedIds.slice(i, i + REVIVE_BATCH_SIZE) },
                          deletedAt: { lt: remoteListAt },
                        },
                        data: { ...REACTIVATE_SUBSCRIPTION, tags, categoryId },
                      })
                    } catch (e) {
                      applyFailed = true
                      console.error('❌ Auto-sync error reviving feeds:', e)
                    }
                  }
                }
              }

              // Feeds already subscribed follow the list for their tags and
              // category, by the desktop's rules. One the list lists or has tags
              // for takes the list's tags, none without an entry, and its
              // category; no category entry means uncategorized. When either
              // map is full, a publish may have cut it short, so a feed without
              // an entry in it keeps what it has. A list that leaves a map out
              // altogether gives no feed an entry in it, as our publishers
              // leave out an empty one.
              // A category the list names takes the color and icon it gives.
              // Categories no feed is in any more are kept, as the user made them.
              //
              // The web publishes after each edit, best effort and without
              // retry, so an edit may not be in the list yet. A row whose tags
              // or category the user set at or after the list's created_at
              // keeps them, and a category the user styled since keeps its
              // feeds and its style: the list was made without that edit, so it
              // says nothing newer of them. organizedAt and styledAt record
              // only such edits, not the writes of this pull or other upkeep.
              //
              // The list has one entry per npub, about the main Nostr feed when
              // there is one, and our publishes list a main feed unsubscribed
              // from as deleted. So a video feed follows the entry only when the
              // list records the main feed as deleted or there is no main feed
              // here at all; otherwise it keeps its own tags and category.
              if (applyList) {
                try {
                  const listedKeys = new Set([...remoteList.rss.map(rssKey), ...remoteList.nostr.map(npubKey)])
                  const categoriesMayBeCut =
                    Object.keys(remoteList.categories ?? {}).length + (remoteList.droppedCategoryKeys?.length ?? 0) >= MAX_SYNC_FEEDS
                  const tagsMayBeCut = Object.keys(remoteList.tags ?? {}).length >= MAX_SYNC_FEEDS
                  const editedSince = (at: Date | null | undefined) => at != null && at >= editGuardAt
                  const notEditedSince = [{ organizedAt: null }, { organizedAt: { lt: editGuardAt } }]
                  const categories = await loadCategories()
                  const categoriesById = new Map([...categories.values()].map((c) => [c.id, c]))
                  const mainKeys = new Set(allSubs.filter((s) => s.feed.type === 'NOSTR').map(subKey))

                  // Tag changes batched by the tags they give, and category moves
                  // by the category they leave and the one they give
                  const tagChanges = new Map<string, { tags: string[]; feedIds: string[] }>()
                  const moves = new Map<string, { from: string | null; to: string | null; feedIds: string[] }>()
                  for (const s of allSubs) {
                    if (s.deletedAt !== null || editedSince(s.organizedAt)) continue
                    const key = subKey(s)
                    // The list keeps only the videos of an npub it records as deleted
                    if (s.feed.type === 'NOSTR' && remoteDeletedNpubs.has(key)) continue
                    if (s.feed.type === 'NOSTR_VIDEO' && mainKeys.has(key) && !remoteDeletedNpubs.has(key)) continue
                    const listTags = remoteTags.get(key)
                    if (!listTags && !listedKeys.has(key)) continue

                    const tags = !listTags && tagsMayBeCut ? s.tags : tagsForRow(s.feed.type, listTags ?? [], s.tags)
                    let categoryId = s.categoryId
                    const current = s.categoryId ? categoriesById.get(s.categoryId) : undefined
                    if (!editedSince(current?.styledAt)) {
                      const entry = remoteCategories.get(key)
                      if (entry) {
                        try {
                          categoryId = await categoryIdFor(entry)
                        } catch (e) {
                          if (e instanceof SubscriptionListClaimLost) throw e
                          applyFailed = true
                          console.error(`❌ Auto-sync error creating category ${entry.name}:`, e)
                          continue
                        }
                      } else if (listedKeys.has(key) && !categoriesMayBeCut && !droppedCategories.has(key)) {
                        categoryId = null
                      }
                    }
                    // A video feed's 'video' tag may sit anywhere among its tags
                    const sameTags = s.feed.type === 'NOSTR_VIDEO'
                      ? JSON.stringify(withoutVideo(tags)) === JSON.stringify(withoutVideo(s.tags)) && s.tags.includes('video')
                      : JSON.stringify(tags) === JSON.stringify(s.tags)
                    if (categoryId === s.categoryId && sameTags) continue

                    if (!sameTags) {
                      const group = JSON.stringify(tags)
                      const change = tagChanges.get(group) ?? { tags, feedIds: [] }
                      change.feedIds.push(s.feedId)
                      tagChanges.set(group, change)
                    }
                    if (categoryId !== s.categoryId) {
                      const group = JSON.stringify([s.categoryId, categoryId])
                      const move = moves.get(group) ?? { from: s.categoryId, to: categoryId, feedIds: [] }
                      move.feedIds.push(s.feedId)
                      moves.set(group, move)
                    }
                  }

                  // One query per distinct tags, and one per distinct pair of
                  // categories moved from and to, per batch of feeds, so at most
                  // two per subscription; the user's subscriptions bound it, as
                  // the list caps feeds and entries at MAX_SYNC_FEEDS.
                  // The organizedAt condition keeps an edit made while this ran.
                  // A move also needs the feed still in the category it was
                  // decided from, and that category not styled since, so a
                  // rename or restyle made while this ran keeps its feeds.
                  for (const { tags, feedIds } of tagChanges.values()) {
                    for (let i = 0; i < feedIds.length; i += REVIVE_BATCH_SIZE) {
                      await keepClaim()
                      try {
                        await ctx.db.subscription.updateMany({
                          where: {
                            userPubkey: ctx.nostrPubkey,
                            feedId: { in: feedIds.slice(i, i + REVIVE_BATCH_SIZE) },
                            deletedAt: null,
                            OR: notEditedSince,
                          },
                          data: { tags },
                        })
                      } catch (e) {
                        applyFailed = true
                        console.error('❌ Auto-sync error updating feed tags:', e)
                      }
                    }
                  }
                  for (const { from, to, feedIds } of moves.values()) {
                    for (let i = 0; i < feedIds.length; i += REVIVE_BATCH_SIZE) {
                      await keepClaim()
                      try {
                        await ctx.db.subscription.updateMany({
                          where: {
                            userPubkey: ctx.nostrPubkey,
                            feedId: { in: feedIds.slice(i, i + REVIVE_BATCH_SIZE) },
                            deletedAt: null,
                            OR: notEditedSince,
                            categoryId: from,
                            ...(from !== null && {
                              category: { is: { OR: [{ styledAt: null }, { styledAt: { lt: editGuardAt } }] } },
                            }),
                          },
                          data: { categoryId: to },
                        })
                      } catch (e) {
                        applyFailed = true
                        console.error('❌ Auto-sync error updating feed categories:', e)
                      }
                    }
                  }

                  // A style goes to the category its entry names, found as a
                  // feed's category is
                  const styles = new Map<UserCategory, Style>()
                  for (const entry of remoteCategoryEntries) {
                    const category = findCategory(categories, entry.name)
                    if (category) pickStyle(styles, category, entry)
                  }
                  // Restyles batched by the color and icon they give
                  const restyles = new Map<string, { color?: string; icon?: string; ids: string[] }>()
                  for (const [category, style] of styles) {
                    const color = style.color || undefined
                    const icon = style.icon || undefined
                    if ((!color && !icon) || editedSince(category.styledAt)) continue
                    if ((!color || category.color === color) && (!icon || category.icon === icon)) continue
                    const group = JSON.stringify([color, icon])
                    const restyle = restyles.get(group) ?? { color, icon, ids: [] }
                    restyle.ids.push(category.id)
                    restyles.set(group, restyle)
                  }
                  for (const { color, icon, ids } of restyles.values()) {
                    for (let i = 0; i < ids.length; i += REVIVE_BATCH_SIZE) {
                      await keepClaim()
                      try {
                        await ctx.db.category.updateMany({
                          where: {
                            userPubkey: ctx.nostrPubkey,
                            id: { in: ids.slice(i, i + REVIVE_BATCH_SIZE) },
                            OR: [{ styledAt: null }, { styledAt: { lt: editGuardAt } }],
                          },
                          data: { ...(color && { color }), ...(icon && { icon }) },
                        })
                      } catch (e) {
                        applyFailed = true
                        console.error('❌ Auto-sync error updating category styles:', e)
                      }
                    }
                  }
                } catch (e) {
                  if (e instanceof SubscriptionListClaimLost) throw e
                  applyFailed = true
                  console.error('❌ Auto-sync error applying feed tags and categories:', e)
                }
              }

              if (listClaim) {
                // Advance the freshness watermark only for an applied list so
                // older events are rejected later and cannot roll back state,
                // and not when applying it failed so the next sync retries it.
                // It never goes back, and a pull whose claim another took over
                // after its lease ran out leaves it alone: that pull may have
                // written over part of this list, which must then apply again.
                // Only the claim holder moves the watermark, so a write that
                // finds no row means another pull took the claim over.
                if (!applyFailed) {
                  const written = await updateKeepingSyncTime(
                    ctx.db,
                    listClaim,
                    {
                      userPubkey: ctx.nostrPubkey,
                      subscriptionListClaimToken: listClaim.token,
                      ...watermarkBefore(listClaim.createdAt),
                    },
                    { lastSubscriptionSyncCreatedAt: BigInt(listClaim.createdAt) },
                  )
                  if (written === 0) throw new SubscriptionListClaimLost()
                }
                await releaseSubscriptionList(ctx.db, ctx.nostrPubkey, listClaim)
                listClaim = null
              }

              // Update updatedAt manually to track last sync even if no feeds
              // were added. It comes after the release, as the claim's writes
              // keep the last sync time from before the pull, so a pull that
              // throws before this point does not hold off the next one.
              await ctx.db.userPreference.upsert({
                where: { userPubkey: ctx.nostrPubkey },
                create: { userPubkey: ctx.nostrPubkey },
                update: { updatedAt: new Date() },
              })

              // Also trigger a refresh of feed contents if forced or on sync
              await refreshAllUserFeedsInternal(ctx.db, ctx.nostrPubkey)
            } else if (input?.forceSync === true) {
              // Even if Nostr sync wasn't needed, if forced, refresh feed contents
              await refreshAllUserFeedsInternal(ctx.db, ctx.nostrPubkey)
            }
          }
        } catch (e) {
          if (e instanceof SubscriptionListClaimLost) {
            // The pull that took the claim over owns the list and the
            // watermark now, so this one leaves both alone, and records no
            // last sync of its own, as it did not apply its list. The release
            // is a defensive one: guarded by this pull's token, it clears
            // nothing another pull holds, and runs before the refresh so a
            // claim this pull somehow kept is not held through it.
            // A forced sync still refreshes feed contents, since nothing
            // guarantees the pull that took over gets as far as refreshing.
            console.warn('⚠️ Auto-sync stopped applying an older subscription list:', e.message)
            if (listClaim) {
              const lost = listClaim
              listClaim = null
              await releaseSubscriptionList(ctx.db, ctx.nostrPubkey, lost)
            }
            if (input?.forceSync === true) {
              try {
                await refreshAllUserFeedsInternal(ctx.db, ctx.nostrPubkey)
              } catch (refreshError) {
                console.error('❌ Auto-sync error refreshing feeds:', refreshError)
              }
            }
          } else {
            console.error('❌ Auto-sync failed:', e)
          }
        } finally {
          if (listClaim) await releaseSubscriptionList(ctx.db, ctx.nostrPubkey, listClaim)
        }
      }

      const whereClause: Prisma.SubscriptionWhereInput = {
        ...viewSubscriptionWhere(input),
        userPubkey: ctx.nostrPubkey,
        deletedAt: null, // Exclude soft-deleted subscriptions
      }

      const subscriptions = await ctx.db.subscription.findMany({
        where: whereClause,
        include: {
          feed: {
            include: {
              _count: {
                select: {
                  items: {
                    where: {
                      readItems: {
                        none: {
                          userPubkey: ctx.nostrPubkey,
                        },
                      },
                    },
                  },
                },
              },
            },
          },
          category: true,
        },
      })

      return subscriptions.map((sub: SubscriptionWithFeedAndCategory) => ({
        id: sub.feed.id,
        title: sub.feed.title,
        type: sub.feed.type,
        url: sub.feed.url,
        npub: sub.feed.npub,
        unreadCount: sub.feed._count.items,
        subscribedAt: sub.createdAt,
        tags: sub.tags,
        categoryId: sub.categoryId,
        category: sub.category ? {
          id: sub.category.id,
          name: sub.category.name,
          color: sub.category.color,
          icon: sub.category.icon,
        } : null,
      }))
    }),

  // Get all subscriptions for sync (including deleted)
  getAllSubscriptionsForSync: subscribedProcedure
    .query(async ({ ctx }) => {
      const subscriptions = await ctx.db.subscription.findMany({
        where: { 
          userPubkey: ctx.nostrPubkey,
        },
        include: {
          feed: true,
          category: true,
        },
        // A stable order, so each publish builds the same list from the same rows
        orderBy: [{ createdAt: 'asc' }, { id: 'asc' }],
      })

      return subscriptions.map(sub => ({
        type: sub.feed.type,
        url: sub.feed.url || sub.feed.npub || '',
        tags: sub.tags,
        category: sub.category ? {
          name: sub.category.name,
          color: sub.category.color,
          icon: sub.category.icon,
        } : null,
        deletedAt: sub.deletedAt,
      }))
    }),

  // Get feed items for a specific feed or all feeds
  getFeedItems: subscribedProcedure
    // A tags or category view sends its filter rather than its feeds' ids,
    // which may be more than feedIds or a GET URL can hold.
    .input(viewFilterSchema.extend({
      feedId: z.string().optional(),
      feedIds: z.array(z.string()).max(500).optional(),
      limit: z.number().int().min(1).max(100).default(50),
      cursor: z.string().optional(),
      unreadOnly: z.boolean().optional(),
    }))
    .query(async ({ ctx, input }) => {
      const whereClause: Prisma.FeedItemWhereInput = {}

      // Sanitize feedIds to guard against deserialization quirks (e.g. ['undefined'])
      const sanitizedFeedIds = Array.isArray(input.feedIds)
        ? input.feedIds.filter((id): id is string => !!id && typeof id === 'string' && id !== 'undefined')
        : []

      // Scope any client-supplied feedId/feedIds and view filter to the
      // caller's subscriptions.
      const subscriptions = await ctx.db.subscription.findMany({
        where: { ...viewSubscriptionWhere(input), userPubkey: ctx.nostrPubkey, deletedAt: null },
        select: { feedId: true },
      })
      const subscribedFeedIds = new Set(subscriptions.map((s: { feedId: string }) => s.feedId))

      let scopedFeedIds: string[]
      if (input.feedId) {
        scopedFeedIds = subscribedFeedIds.has(input.feedId) ? [input.feedId] : []
      } else if (input.feedIds !== undefined) {
        // An explicit feedIds is a filter even when empty, as for a tags view
        // that matches no feed: it lists nothing, never every article.
        scopedFeedIds = sanitizedFeedIds.filter((id) => subscribedFeedIds.has(id))
      } else {
        scopedFeedIds = [...subscribedFeedIds]
      }

      if (scopedFeedIds.length === 0) {
        return {
          items: [],
          nextCursor: undefined,
        }
      }

      whereClause.feedId = {
        in: scopedFeedIds,
      }

      if (input.unreadOnly) {
        whereClause.readItems = {
          none: {
            userPubkey: ctx.nostrPubkey,
          },
        }
      }

      let items
      try {
        items = await ctx.db.feedItem.findMany({
          where: whereClause,
          include: {
            feed: true,
            readItems: {
              where: {
                userPubkey: ctx.nostrPubkey,
              },
            },
            favorites: {
              where: {
                userPubkey: ctx.nostrPubkey,
              },
            },
          },
          orderBy: [
            { publishedAt: 'desc' },
            { id: 'desc' },
          ],
          take: input.limit + 1,
          cursor: input.cursor ? { id: input.cursor } : undefined,
        })
      } catch (error) {
        console.error('❌ Error querying feed items:', {
          user: ctx.nostrPubkey,
          whereClause,
          input,
          error,
        })
        throw error
      }

      let nextCursor: string | undefined = undefined
      if (items.length > input.limit) {
        const nextItem = items.pop()
        nextCursor = nextItem!.id
      }

      try {
        const mappedItems = items.map((item: FeedItemWithFeedAndReads) => {
          // For NOSTR items, item.url holds the d-tag
          const originalUrl = buildNostrOriginalUrl(item.feed.type, item.guid, item.author, item.url) ?? item.url ?? undefined

          return {
            id: item.id,
            feedId: item.feedId,
            guid: item.guid,
            title: item.title,
            content: item.content,
            author: item.author,
            publishedAt: item.publishedAt,
            url: item.url,
            originalUrl,
            videoId: item.videoId,
            embedUrl: item.embedUrl,
            thumbnail: item.thumbnail,
            isRead: item.readItems.length > 0,
            isFavorited: item.favorites.length > 0,
            feedTitle: item.feed.title,
            feedType: item.feed.type,
          }
        })

        return {
          items: mappedItems,
          nextCursor,
        }
      } catch (error) {
        console.error('❌ Error mapping feed items:', error)
        console.error('Items count:', items.length)
        console.error('Sample item:', items[0] ? JSON.stringify({
          id: items[0].id,
          hasReadItems: !!items[0].readItems,
          hasFavorites: !!items[0].favorites,
          hasFeed: !!items[0].feed,
          feedType: items[0].feed?.type
        }) : 'no items')
        throw error
      }
    }),

  // Subscribe to a new feed
  subscribeFeed: subscribedProcedure
    .input(z.object({
      type: z.enum(['RSS', 'NOSTR']),
      url: z.string().optional(),
      npub: z.string().optional(),
      title: z.string().optional(),
      tags: z.array(z.string()).max(100).optional(),
      categoryId: z.string().optional().transform(v => v || null),
      // An import of the synced subscription list, which is no edit of the user's
      fromSync: z.boolean().optional(),
    }))
    .mutation(async ({ ctx, input }) => {
      const organized = input.fromSync ? {} : { organizedAt: new Date() }
      // Validate input based on type
      if (input.type === 'RSS' && !input.url) {
        throw new Error('RSS feeds require a URL')
      }
      if (input.type === 'NOSTR' && !input.npub) {
        throw new Error('Nostr feeds require an npub')
      }

      // Ensure the target category, if any, belongs to the requesting user
      if (input.categoryId) {
        await assertCategoryOwnership(ctx.db, ctx.nostrPubkey, input.categoryId)
      }

      let feedUrl = input.url
      let feedTitle = input.title

      // For RSS feeds, try to discover the actual feed URL
      if (input.type === 'RSS' && feedUrl) {
        const discovery = await discoverFeed(feedUrl)

        if (!discovery.found) {
          throw new Error(discovery.error || 'Could not find a valid RSS or Atom feed at this URL. Please check the URL and try again.')
        }

        feedUrl = discovery.feedUrl

        // If discovery didn't find a proper title (or just found generic "RSS"), parse the feed
        if (!discovery.title || discovery.title.toLowerCase() === 'rss' || discovery.title.toLowerCase() === 'atom') {
          try {
            const parsedFeed = await fetchAndParseFeed(discovery.feedUrl!)
            feedTitle = parsedFeed.title || input.title || new URL(discovery.feedUrl!).hostname
          } catch (error) {
            console.error('Error parsing feed for title:', error)
            feedTitle = input.title || new URL(discovery.feedUrl!).hostname
          }
        } else {
          feedTitle = discovery.title || input.title || new URL(discovery.feedUrl!).hostname
        }
      }

      // Check if feed already exists
      let existingFeed
      if (input.type === 'RSS') {
        existingFeed = await ctx.db.feed.findFirst({
          where: {
            type: 'RSS',
            url: feedUrl,
          },
        })
      } else {
        existingFeed = await ctx.db.feed.findFirst({
          where: {
            type: 'NOSTR',
            npub: input.npub,
            title: { not: { endsWith: '(Videos)' } }, // Exclude video feeds
          },
        })
      }

      let feed
      let mainFeedHasVideos = false
      if (existingFeed) {
        feed = existingFeed

        // If it's a Nostr feed and doesn't have a proper title (still shows npub), update it
        if (feed.type === 'NOSTR' && feed.npub && feed.title.includes('npub1')) {
          const nostrFetcher = getNostrFetcher()
          const profile = await nostrFetcher.getProfile(feed.npub)
          if (profile?.name) {
            feed = await ctx.db.feed.update({
              where: { id: feed.id },
              data: { title: profile.name },
            })
          }
        }

        // Check if feed has any items - if not, fetch them
        const itemCount = await ctx.db.feedItem.count({
          where: { feedId: feed.id },
        })

        if (itemCount === 0) {
          // Feed exists but has no items - fetch them now
          if (feed.type === 'RSS' && feed.url) {
            try {
              const parsedFeed = await fetchAndParseFeed(feed.url)

              for (const item of parsedFeed.items) {
                try {
                  // Mark if this feed contains video items
                  if (item.videoId || item.embedUrl) mainFeedHasVideos = true
                  await ctx.db.feedItem.create({
                    data: {
                      feedId: feed.id,
                      title: item.title,
                      content: item.content,
                      author: item.author,
                      publishedAt: item.publishedAt,
                      url: item.url,
                      guid: item.guid,
                      videoId: item.videoId,
                      embedUrl: item.embedUrl,
                      thumbnail: item.thumbnail,
                    },
                  })
                } catch (error) {
                  console.error('Error adding RSS item:', error)
                }
              }
            } catch (error) {
              console.error('Error fetching RSS feed:', error)
            }
          }

          // For existing Nostr article feeds with no items: fetch posts and ensure video feed exists
          if (feed.type === 'NOSTR' && feed.npub) {
            const nostrFetcher = getNostrFetcher()
            const [posts, videos] = await Promise.all([
              nostrFetcher.fetchLongFormPosts(feed.npub, 50),
              nostrFetcher.fetchVideoEvents(feed.npub, 50),
            ])

            // Add long-form posts to the article feed
            for (const post of posts) {
              try {
                await ctx.db.feedItem.create({
                  data: {
                    feedId: feed.id,
                    title: post.title,
                    content: post.content,
                    author: post.author,
                    publishedAt: post.publishedAt,
                    url: post.url,
                    guid: post.id,
                  },
                })
              } catch (error) {
                console.error('Error adding Nostr post:', error)
              }
            }

            // Ensure separate video feed exists and add videos there
            if (videos.length > 0) {
              let videoFeed = await ctx.db.feed.findFirst({
                where: { type: 'NOSTR_VIDEO' as const, npub: feed.npub },
              })

              if (!videoFeed) {
                try {
                  videoFeed = await ctx.db.feed.create({
                    data: {
                      type: 'NOSTR_VIDEO' as const,
                      title: `${feed.title} (Videos)`,
                      npub: feed.npub,
                    },
                  })
                } catch (error) {
                  console.error('Error creating video feed for npub:', error)
                }
              }

              if (videoFeed) {
                for (const video of videos) {
                  try {
                    await ctx.db.feedItem.create({
                      data: {
                        feedId: videoFeed.id,
                        title: video.title,
                        content: video.content,
                        author: video.author,
                        publishedAt: video.publishedAt,
                        url: video.videoUrl,
                        guid: video.id,
                        embedUrl: video.embedUrl,
                        thumbnail: video.thumbnail,
                      },
                    })
                  } catch (error) {
                    console.error('Error adding Nostr video:', error)
                  }
                }
              }
            }
          }
        }
      } else {
        // For Nostr feeds, fetch profile info to get the display name
        let finalTitle = feedTitle
        let videoFeedTitle = feedTitle
        if (input.type === 'NOSTR' && input.npub) {
          const nostrFetcher = getNostrFetcher()
          const profile = await nostrFetcher.getProfile(input.npub)
          const displayName = profile?.name || `${input.npub.slice(0, 16)}...`
          finalTitle = displayName
          videoFeedTitle = `${displayName} (Videos)`
        } else if (input.type === 'RSS') {
          finalTitle = feedTitle || new URL(feedUrl!).hostname
        }

        // Create main feed (articles for Nostr, all content for RSS)
        feed = await ctx.db.feed.create({
          data: {
            type: input.type,
            title: finalTitle || 'Untitled Feed',
            url: feedUrl,
            npub: input.npub,
          },
        })

        // For RSS feeds, immediately fetch initial items
        if (input.type === 'RSS' && feedUrl) {
          try {
            const parsedFeed = await fetchAndParseFeed(feedUrl)

            // Add items to database
            for (const item of parsedFeed.items) {
              try {
                if (item.videoId || item.embedUrl) mainFeedHasVideos = true
                await ctx.db.feedItem.create({
                  data: {
                    feedId: feed.id,
                    title: item.title,
                    content: item.content,
                    author: item.author,
                    publishedAt: item.publishedAt,
                    url: item.url,
                    guid: item.guid,
                    videoId: item.videoId,
                    embedUrl: item.embedUrl,
                    thumbnail: item.thumbnail,
                  },
                })
              } catch (error) {
                console.error('Error adding RSS item:', error)
                // Continue with other items
              }
            }
          } catch (error) {
            console.error('Error fetching RSS feed:', error)
            // Feed is created but empty - user can refresh later
          }
        }

        // For Nostr feeds, immediately fetch initial posts and videos
        if (input.type === 'NOSTR' && input.npub) {
          const nostrFetcher = getNostrFetcher()

          // Fetch both long-form posts and video events
          const [posts, videos] = await Promise.all([
            nostrFetcher.fetchLongFormPosts(input.npub, 50),
            nostrFetcher.fetchVideoEvents(input.npub, 50),
          ])

          // Add long-form posts to main feed
          for (const post of posts) {
            try {
              await ctx.db.feedItem.create({
                data: {
                  feedId: feed.id,
                  title: post.title,
                  content: post.content,
                  author: post.author,
                  publishedAt: post.publishedAt,
                  url: post.url,
                  guid: post.id,
                },
              })
            } catch (error) {
              console.error('Error adding Nostr post:', error)
              // Continue with other posts
            }
          }

          // If there are videos, create a separate video feed
          let videoFeed = null
          if (videos.length > 0) {
            // Check if video feed already exists
            const existingVideoFeed = await ctx.db.feed.findFirst({
              where: {
                type: 'NOSTR_VIDEO' as const,
                npub: input.npub,
                title: { endsWith: '(Videos)' },
              },
            })

            if (existingVideoFeed) {
              videoFeed = existingVideoFeed
            } else {
              // Create separate video feed
              videoFeed = await ctx.db.feed.create({
                data: {
                  type: 'NOSTR_VIDEO' as const,
                  title: videoFeedTitle || `${finalTitle} (Videos)`,
                  npub: input.npub,
                },
              })
            }

            // Add video events to video feed
            for (const video of videos) {
              try {
                await ctx.db.feedItem.create({
                  data: {
                    feedId: videoFeed.id,
                    title: video.title,
                    content: video.content,
                    author: video.author,
                    publishedAt: video.publishedAt,
                    url: video.videoUrl,
                    guid: video.id,
                    embedUrl: video.embedUrl,
                    thumbnail: video.thumbnail,
                  },
                })
              } catch (error) {
                console.error('Error adding Nostr video:', error)
                // Continue with other videos
              }
            }
          }
        }
      }

      // Check if user is already subscribed to the main feed
      const existingSubscription = await ctx.db.subscription.findUnique({
        where: {
          userPubkey_feedId: {
            userPubkey: ctx.nostrPubkey,
            feedId: feed.id,
          },
        },
      })

      if (existingSubscription && !existingSubscription.deletedAt) {
        // If already subscribed, just return the feed info without error
        return {
          id: feed.id,
          title: feed.title,
          type: feed.type,
          url: feed.url,
          npub: feed.npub,
          tags: existingSubscription.tags || [],
        }
      }

      // Create subscription for main feed, or revive the unsubscribed one as if new
      const subscriptionTags = (input.tags || []).concat(mainFeedHasVideos ? ['video'] : [])
      if (existingSubscription) {
        // Conditional so a concurrent subscribe that revived the row first wins
        // and this one reports it as already subscribed.
        const revived = await ctx.db.subscription.updateMany({
          where: { id: existingSubscription.id, deletedAt: { not: null } },
          data: { ...REACTIVATE_SUBSCRIPTION, tags: subscriptionTags, categoryId: input.categoryId, ...organized },
        })
        if (revived.count === 0) {
          const current = await ctx.db.subscription.findUnique({ where: { id: existingSubscription.id } })
          return {
            id: feed.id,
            title: feed.title,
            type: feed.type,
            url: feed.url,
            npub: feed.npub,
            tags: current?.tags || [],
          }
        }
      } else {
        await ctx.db.subscription.create({
          data: {
            userPubkey: ctx.nostrPubkey,
            feedId: feed.id,
            tags: subscriptionTags,
            categoryId: input.categoryId,
            ...organized,
          },
        })
      }

      // If this is a Nostr feed with videos, also subscribe to video feed
      if (input.type === 'NOSTR' && input.npub) {
        const videoFeed = await ctx.db.feed.findFirst({
          where: {
            type: 'NOSTR_VIDEO' as const,
            npub: input.npub,
            title: { endsWith: '(Videos)' },
          },
        })

        if (videoFeed) {
          // Check if already subscribed to video feed
          const existingVideoSub = await ctx.db.subscription.findUnique({
            where: {
              userPubkey_feedId: {
                userPubkey: ctx.nostrPubkey,
                feedId: videoFeed.id,
              },
            },
          })

          // Auto-tag video feed with 'video' tag plus user's tags
          const videoTags = [...(input.tags || []), 'video']
          if (existingVideoSub?.deletedAt) {
            await ctx.db.subscription.updateMany({
              where: { id: existingVideoSub.id, deletedAt: { not: null } },
              data: { ...REACTIVATE_SUBSCRIPTION, tags: videoTags, categoryId: input.categoryId, ...organized },
            })
          } else if (!existingVideoSub) {
            await ctx.db.subscription.create({
              data: {
                userPubkey: ctx.nostrPubkey,
                feedId: videoFeed.id,
                tags: videoTags,
                categoryId: input.categoryId, // Use same category as main feed
                ...organized,
              },
            })
          }
        }
      }

      return {
        id: feed.id,
        title: feed.title,
        type: feed.type,
        url: feed.url,
        npub: feed.npub,
        tags: input.tags || [],
        categoryId: input.categoryId,
      }
    }),

  // Unsubscribe from a feed (soft delete for sync tracking)
  unsubscribeFeed: subscribedProcedure
    .input(z.object({
      feedId: z.string(),
    }))
    .mutation(async ({ ctx, input }) => {
      // Soft delete by setting deletedAt timestamp
      await ctx.db.subscription.update({
        where: {
          userPubkey_feedId: {
            userPubkey: ctx.nostrPubkey,
            feedId: input.feedId,
          },
        },
        data: {
          deletedAt: new Date(),
        },
      })

      return { success: true }
    }),

  // Update subscription tags
  updateSubscriptionTags: subscribedProcedure
    .input(z.object({
      feedId: z.string(),
      tags: z.array(z.string()).max(100),
    }))
    .mutation(async ({ ctx, input }) => {
      await ctx.db.subscription.update({
        where: {
          userPubkey_feedId: {
            userPubkey: ctx.nostrPubkey,
            feedId: input.feedId,
          },
        },
        data: {
          tags: input.tags,
          organizedAt: new Date(),
        },
      })

      return { success: true }
    }),

  // Get all user tags with unread counts
  getUserTags: subscribedProcedure
    .query(async ({ ctx }) => {
      const subscriptions = await ctx.db.subscription.findMany({
        where: {
          userPubkey: ctx.nostrPubkey,
          deletedAt: null,
        },
        include: {
          feed: {
            include: {
              items: {
                where: {
                  readItems: {
                    none: {
                      userPubkey: ctx.nostrPubkey,
                    },
                  },
                },
              },
            },
          },
        },
      })

      // Aggregate tags with unread counts
      const tagMap = new Map<string, { tag: string; unreadCount: number; feedCount: number }>()

      for (const sub of subscriptions) {
        const unreadCount = sub.feed.items.length

        for (const tag of sub.tags) {
          const existing = tagMap.get(tag)
          if (existing) {
            existing.unreadCount += unreadCount
            existing.feedCount += 1
          } else {
            tagMap.set(tag, {
              tag,
              unreadCount,
              feedCount: 1,
            })
          }
        }
      }

      return Array.from(tagMap.values()).sort((a, b) => a.tag.localeCompare(b.tag))
    }),

  // Mark an item as read
  markAsRead: subscribedProcedure
    .input(z.object({
      itemId: z.string(),
    }))
    .mutation(async ({ ctx, input }) => {
      await ctx.db.readItem.upsert({
        where: {
          userPubkey_itemId: {
            userPubkey: ctx.nostrPubkey,
            itemId: input.itemId,
          },
        },
        create: {
          userPubkey: ctx.nostrPubkey,
          itemId: input.itemId,
        },
        update: {},
      })

      return { success: true }
    }),

  // Mark an item as unread
  markAsUnread: subscribedProcedure
    .input(z.object({
      itemId: z.string(),
    }))
    .mutation(async ({ ctx, input }) => {
      await ctx.db.readItem.delete({
        where: {
          userPubkey_itemId: {
            userPubkey: ctx.nostrPubkey,
            itemId: input.itemId,
          },
        },
      })

      return { success: true }
    }),

  // Add item to favorites
  addFavorite: subscribedProcedure
    .input(z.object({
      itemId: z.string(),
    }))
    .mutation(async ({ ctx, input }) => {
      await ctx.db.favorite.create({
        data: {
          userPubkey: ctx.nostrPubkey,
          itemId: input.itemId,
        },
      })

      return { success: true }
    }),

  // Remove item from favorites
  removeFavorite: subscribedProcedure
    .input(z.object({
      itemId: z.string(),
    }))
    .mutation(async ({ ctx, input }) => {
      await ctx.db.favorite.delete({
        where: {
          userPubkey_itemId: {
            userPubkey: ctx.nostrPubkey,
            itemId: input.itemId,
          },
        },
      })

      return { success: true }
    }),

  // Get all favorited items
  getFavorites: subscribedProcedure
    .input(z.object({
      limit: z.number().min(1).max(100).default(50),
      cursor: z.string().optional(),
    }))
    .query(async ({ ctx, input }) => {
      const favorites = await ctx.db.favorite.findMany({
        where: {
          userPubkey: ctx.nostrPubkey,
        },
        include: {
          feedItem: {
            include: {
              feed: true,
            },
          },
        },
        orderBy: {
          createdAt: 'desc',
        },
        take: input.limit + 1,
        cursor: input.cursor ? { id: input.cursor } : undefined,
      })

      let nextCursor: string | undefined = undefined
      if (favorites.length > input.limit) {
        const nextItem = favorites.pop()
        nextCursor = nextItem!.id
      }

      return {
        items: favorites.map((fav: FavoriteWithFeedItem) => ({
          id: fav.feedItem.id,
          title: fav.feedItem.title,
          content: fav.feedItem.content,
          author: fav.feedItem.author,
          publishedAt: fav.feedItem.publishedAt,
          url: fav.feedItem.url,
          originalUrl: buildNostrOriginalUrl(fav.feedItem.feed.type, fav.feedItem.guid) ?? fav.feedItem.url ?? undefined,
          videoId: fav.feedItem.videoId,
          embedUrl: fav.feedItem.embedUrl,
          thumbnail: fav.feedItem.thumbnail,
          isRead: true, // Favorites are typically already read
          isFavorited: true,
          feedTitle: fav.feedItem.feed.title,
          feedType: fav.feedItem.feed.type,
          favoritedAt: fav.createdAt,
        })),
        nextCursor,
      }
    }),

  // Mark all items in a feed as read
  markFeedAsRead: subscribedProcedure
    .input(z.object({
      feedId: z.string(),
    }))
    .mutation(async ({ ctx, input }) => {
      // Get all items in the feed
      const feedItems = await ctx.db.feedItem.findMany({
        where: { feedId: input.feedId },
        select: { id: true },
      })

      // Create read items for all unread items
      const readItemsData = feedItems.map((item: { id: string }) => ({
        userPubkey: ctx.nostrPubkey,
        itemId: item.id,
      }))

      await ctx.db.readItem.createMany({
        data: readItemsData,
        skipDuplicates: true,
      })

      return { success: true }
    }),

  // Mark all unread items across the user's subscriptions as read
  markAllAsRead: subscribedProcedure
    .input(z.object({}).optional())
    .mutation(async ({ ctx }) => {
      const subscriptions = await ctx.db.subscription.findMany({
        where: { userPubkey: ctx.nostrPubkey, deletedAt: null },
        select: { feedId: true },
      })

      const feedIds = subscriptions.map((sub: { feedId: string }) => sub.feedId)
      if (feedIds.length === 0) {
        return { success: true }
      }

      const PAGE_SIZE = 10000
      let cursor: string | undefined
      for (;;) {
        const page = await ctx.db.feedItem.findMany({
          where: {
            feedId: { in: feedIds },
            readItems: { none: { userPubkey: ctx.nostrPubkey } },
          },
          select: { id: true },
          orderBy: { id: 'asc' },
          take: PAGE_SIZE,
          ...(cursor ? { cursor: { id: cursor }, skip: 1 } : {}),
        })

        if (page.length === 0) {
          break
        }

        await ctx.db.readItem.createMany({
          data: page.map((item: { id: string }) => ({
            userPubkey: ctx.nostrPubkey,
            itemId: item.id,
          })),
          skipDuplicates: true,
        })

        if (page.length < PAGE_SIZE) {
          break
        }
        cursor = page[page.length - 1]!.id
      }

      return { success: true }
    }),

  // Discover feed URLs from a website
  discoverFeeds: subscribedProcedure
    .input(z.object({
      url: z.string().url(),
    }))
    .mutation(async ({ input }) => {
      const feedUrls = await discoverFeed(input.url)
      return { feedUrls }
    }),

  // Preview a feed before subscribing
  previewFeed: subscribedProcedure
    .input(z.object({
      url: z.string().url(),
    }))
    .mutation(async ({ input }) => {
      const parsedFeed = await fetchAndParseFeed(input.url)
      return {
        title: parsedFeed.title,
        description: parsedFeed.description,
        url: parsedFeed.url,
        itemCount: parsedFeed.items.length,
        latestItems: parsedFeed.items.slice(0, 3).map(item => ({
          title: item.title,
          publishedAt: item.publishedAt,
        })),
      }
    }),

  // Refresh a feed (fetch new items)
  refreshFeed: subscribedProcedure
    .input(z.object({
      feedId: z.string(),
    }))
    .mutation(async ({ ctx, input }) => {
      const feed = await ctx.db.feed.findUnique({
        where: { id: input.feedId },
      })

      if (!feed) {
        throw new Error('Feed not found')
      }

      if (feed.type !== 'RSS' || !feed.url) {
        throw new Error('Only RSS feeds can be refreshed')
      }

      const parsedFeed = await fetchAndParseFeed(feed.url)

      // Update feed title if it has changed
      await ctx.db.feed.update({
        where: { id: feed.id },
        data: {
          title: parsedFeed.title,
          lastFetchedAt: new Date(),
        },
      })

      // Add new items to database
      let newItemsCount = 0
      for (const item of parsedFeed.items) {
        try {
          // Check if item already exists (by URL or GUID)
          const existingItem = await ctx.db.feedItem.findFirst({
            where: {
              feedId: feed.id,
              OR: [
                { url: item.url },
                { guid: item.guid },
              ].filter(condition =>
                (condition.url && condition.url !== null) ||
                (condition.guid && condition.guid !== null)
              ),
            },
          })

          if (!existingItem) {
            await ctx.db.feedItem.create({
              data: {
                feedId: feed.id,
                title: item.title,
                content: item.content,
                author: item.author,
                publishedAt: item.publishedAt,
                url: item.url,
                guid: item.guid,
                videoId: item.videoId,
                embedUrl: item.embedUrl,
                thumbnail: item.thumbnail,
              },
            })
            newItemsCount++
          }
        } catch (error) {
          console.error('Error adding feed item:', error)
          // Continue processing other items
        }
      }

      return {
        success: true,
        newItemsCount,
        totalItems: parsedFeed.items.length,
      }
    }),

  // Validate a Nostr npub for feed subscription
  validateNostrFeed: subscribedProcedure
    .input(z.object({
      npub: z.string().startsWith('npub1'),
    }))
    .mutation(async ({ input }) => {
      const nostrFetcher = getNostrFetcher()
      const result = await nostrFetcher.validateNostrFeed(input.npub)
      return result
    }),

  // Preview Nostr feed content
  previewNostrFeed: subscribedProcedure
    .input(z.object({
      npub: z.string().startsWith('npub1'),
    }))
    .mutation(async ({ input }) => {
      const nostrFetcher = getNostrFetcher()

      // Get profile info
      const profile = await nostrFetcher.getProfile(input.npub)

      // Get recent posts
      const posts = await nostrFetcher.fetchLongFormPosts(input.npub, 5)

      return {
        npub: input.npub,
        profile: profile || {},
        postCount: posts.length,
        latestPosts: posts.map(post => ({
          title: post.title,
          publishedAt: post.publishedAt,
          tags: post.tags.slice(0, 3), // Show first 3 tags
        })),
      }
    }),

  // Refresh Nostr feed (fetch new long-form posts and videos)
  refreshNostrFeed: subscribedProcedure
    .input(z.object({
      feedId: z.string(),
    }))
    .mutation(async ({ ctx, input }) => {
      const feed = await ctx.db.feed.findUnique({
        where: { id: input.feedId },
      })

      if (!feed) {
        throw new Error('Feed not found')
      }

      if ((feed.type !== 'NOSTR' && feed.type !== 'NOSTR_VIDEO') || !feed.npub) {
        throw new Error('Only Nostr feeds can be refreshed with this method')
      }

      const nostrFetcher = getNostrFetcher()

      // Get the last fetch time to only get new content
      const lastFetched = feed.lastFetchedAt

      // Decide what to fetch based on feed type
      let posts: any[] = []
      let videos: any[] = []
      if (feed.type === 'NOSTR') {
        posts = await nostrFetcher.fetchLongFormPosts(feed.npub, 50, lastFetched || undefined)
      } else if (feed.type === 'NOSTR_VIDEO') {
        videos = await nostrFetcher.fetchVideoEvents(feed.npub, 50, lastFetched || undefined)
      }

      // Update feed last fetched time
      await ctx.db.feed.update({
        where: { id: feed.id },
        data: {
          lastFetchedAt: new Date(),
        },
      })

      // Add new long-form posts to database
      let newItemsCount = 0
      for (const post of posts) {
        try {
          // Check if post already exists by Nostr event ID
          const existingItem = await ctx.db.feedItem.findFirst({
            where: {
              feedId: feed.id,
              guid: post.id, // Nostr event ID as GUID
            },
          })

          if (!existingItem) {
            await ctx.db.feedItem.create({
              data: {
                feedId: feed.id,
                title: post.title,
                content: post.content,
                author: post.author,
                publishedAt: post.publishedAt,
                url: post.url,
                guid: post.id, // Nostr event ID
              },
            })
            newItemsCount++
          }
        } catch (error) {
          console.error('Error adding Nostr feed item:', error)
          // Continue processing other items
        }
      }

      // Add new video events to database
      for (const video of videos) {
        try {
          // Check if video already exists by Nostr event ID
          const existingItem = await ctx.db.feedItem.findFirst({
            where: {
              feedId: feed.id,
              guid: video.id, // Nostr event ID as GUID
            },
          })

          if (!existingItem) {
            await ctx.db.feedItem.create({
              data: {
                feedId: feed.id,
                title: video.title,
                content: video.content,
                author: video.author,
                publishedAt: video.publishedAt,
                url: video.videoUrl,
                guid: video.id, // Nostr event ID
                embedUrl: video.embedUrl,
                thumbnail: video.thumbnail,
              },
            })
            newItemsCount++
          }
        } catch (error) {
          console.error('Error adding Nostr video item:', error)
          // Continue processing other items
        }
      }

      return {
        success: true,
        newItemsCount,
        totalItems: posts.length + videos.length,
      }
    }),

  // Search for Nostr profiles
  searchProfiles: subscribedProcedure
    .input(z.object({
      query: z.string().min(1).max(200),
      limit: z.number().min(1).max(20).default(10),
      relays: z.array(z.string().max(MAX_RELAY_URL_LENGTH)).max(MAX_CLIENT_RELAYS).optional(),
    }))
    .mutation(async ({ ctx, input }) => {
      limitProfileDiscovery('feed.searchProfiles', ctx.nostrPubkey)
      const profiles = await withRequestFetcher(input.relays, (fetcher) =>
        fetcher.searchProfiles(input.query, input.limit))
      return { profiles }
    }),

  // Get popular Nostr users for discovery
  getPopularUsers: subscribedProcedure
    .input(z.object({
      limit: z.number().min(1).max(50).default(20),
      relays: z.array(z.string().max(MAX_RELAY_URL_LENGTH)).max(MAX_CLIENT_RELAYS).optional(),
    }))
    .mutation(async ({ ctx, input }) => {
      limitProfileDiscovery('feed.getPopularUsers', ctx.nostrPubkey)
      const profiles = await withRequestFetcher(input.relays, (fetcher) => fetcher.getPopularUsers(input.limit))
      return { profiles }
    }),

  // Refresh all user's feeds at once
  refreshAllFeeds: subscribedProcedure
    .input(z.object({ force: z.boolean().optional() }).optional())
    .mutation(async ({ ctx, input }) => {
      return await refreshAllUserFeedsInternal(ctx.db, ctx.nostrPubkey, input?.force ?? true)
    }),

  // ==================== CATEGORIES ====================

  // Get all user categories
  getCategories: subscribedProcedure
    .query(async ({ ctx }) => {
      const categories = await ctx.db.category.findMany({
        where: { userPubkey: ctx.nostrPubkey },
        include: {
          _count: {
            select: { subscriptions: { where: { deletedAt: null } } },
          },
        },
        orderBy: { sortOrder: 'asc' },
      })

      return categories.map((cat: CategoryWithCount) => ({
        id: cat.id,
        name: cat.name,
        color: cat.color,
        icon: cat.icon,
        sortOrder: cat.sortOrder,
        feedCount: cat._count.subscriptions,
      }))
    }),

  // Create a new category
  createCategory: subscribedProcedure
    .input(z.object({
      name: z.string().trim().min(1).max(50),
      color: z.string().optional(),
      icon: z.string().optional(),
      // An import of the synced subscription list, which is no edit of the user's
      fromSync: z.boolean().optional(),
    }))
    .mutation(async ({ ctx, input }) => {
      // Get max sortOrder for this user
      const maxSortOrder = await ctx.db.category.aggregate({
        where: { userPubkey: ctx.nostrPubkey },
        _max: { sortOrder: true },
      })

      const category = await ctx.db.category.create({
        data: {
          userPubkey: ctx.nostrPubkey,
          name: input.name,
          color: input.color,
          icon: input.icon,
          sortOrder: (maxSortOrder._max.sortOrder ?? -1) + 1,
          ...(!input.fromSync && { styledAt: new Date() }),
        },
      })

      return category
    }),

  // Update a category
  updateCategory: subscribedProcedure
    .input(z.object({
      id: z.string(),
      name: z.string().trim().min(1).max(50).optional(),
      color: z.string().optional(),
      icon: z.string().optional(),
    }))
    .mutation(async ({ ctx, input }) => {
      const category = await ctx.db.category.update({
        where: {
          id: input.id,
          userPubkey: ctx.nostrPubkey,
        },
        data: {
          ...(input.name && { name: input.name }),
          ...(input.color !== undefined && { color: input.color }),
          ...(input.icon !== undefined && { icon: input.icon }),
          styledAt: new Date(),
        },
      })

      return category
    }),

  // Delete a category
  deleteCategory: subscribedProcedure
    .input(z.object({
      id: z.string(),
    }))
    .mutation(async ({ ctx, input }) => {
      // Uncategorize its feeds through Prisma first, unlike onDelete: SetNull,
      // so their organizedAt records the edit and a pull of an older
      // subscription list does not file them under the category again.
      await ctx.db.$transaction([
        ctx.db.subscription.updateMany({
          where: { userPubkey: ctx.nostrPubkey, categoryId: input.id },
          data: { categoryId: null, organizedAt: new Date() },
        }),
        ctx.db.category.delete({
          where: {
            id: input.id,
            userPubkey: ctx.nostrPubkey,
          },
        }),
      ])

      return { success: true }
    }),

  // Reorder categories
  reorderCategories: subscribedProcedure
    .input(z.object({
      categoryIds: z.array(z.string()).max(500),
    }))
    .mutation(async ({ ctx, input }) => {
      // Update sortOrder for each category
      await Promise.all(
        input.categoryIds.map((id, index) =>
          ctx.db.category.update({
            where: {
              id,
              userPubkey: ctx.nostrPubkey,
            },
            data: { sortOrder: index },
          })
        )
      )

      return { success: true }
    }),

  // Update subscription category
  updateSubscriptionCategory: subscribedProcedure
    .input(z.object({
      feedId: z.string(),
      categoryId: z.string().nullable().transform(v => v || null),
    }))
    .mutation(async ({ ctx, input }) => {
      // Ensure the target category, if any, belongs to the requesting user
      if (input.categoryId) {
        await assertCategoryOwnership(ctx.db, ctx.nostrPubkey, input.categoryId)
      }

      await ctx.db.subscription.update({
        where: {
          userPubkey_feedId: {
            userPubkey: ctx.nostrPubkey,
            feedId: input.feedId,
          },
        },
        data: {
          categoryId: input.categoryId,
          organizedAt: new Date(),
        },
      })

      return { success: true }
    }),

  // Get categories with unread counts
  getCategoriesWithUnread: subscribedProcedure
    .query(async ({ ctx }) => {
      const categories = await ctx.db.category.findMany({
        where: { userPubkey: ctx.nostrPubkey },
        include: {
          subscriptions: {
            where: { deletedAt: null },
            include: {
              feed: {
                include: {
                  items: {
                    where: {
                      readItems: {
                        none: {
                          userPubkey: ctx.nostrPubkey,
                        },
                      },
                    },
                  },
                },
              },
            },
          },
        },
        orderBy: { sortOrder: 'asc' },
      })

      // Get uncategorized subscriptions
      const uncategorizedSubs = await ctx.db.subscription.findMany({
        where: {
          userPubkey: ctx.nostrPubkey,
          categoryId: null,
          deletedAt: null,
        },
        include: {
          feed: {
            include: {
              items: {
                where: {
                  readItems: {
                    none: {
                      userPubkey: ctx.nostrPubkey,
                    },
                  },
                },
              },
            },
          },
        },
      })

      const result = categories.map((cat: CategoryWithSubscriptions) => ({
        id: cat.id,
        name: cat.name,
        color: cat.color,
        icon: cat.icon,
        feedCount: cat.subscriptions.length,
        unreadCount: cat.subscriptions.reduce((sum: number, sub: CategoryWithSubscriptions['subscriptions'][number]) => sum + sub.feed.items.length, 0),
      }))

      // Add uncategorized as a special category if there are any uncategorized subscriptions
      if (uncategorizedSubs.length > 0) {
        result.push({
          id: 'uncategorized',
          name: 'Uncategorized',
          color: '#64748b', // slate gray
          icon: '📦',
          feedCount: uncategorizedSubs.length,
          unreadCount: uncategorizedSubs.reduce((sum, sub) => sum + sub.feed.items.length, 0),
        })
      }

      return result
    }),

  // ==================== USER PREFERENCES ====================

  // Get user preference (organization mode)
  getUserPreference: subscribedProcedure
    .query(async ({ ctx }) => {
      const preference = await ctx.db.userPreference.findUnique({
        where: { userPubkey: ctx.nostrPubkey },
      })

      return {
        organizationMode: (preference?.organizationMode ?? 'tags') as 'tags' | 'categories',
      }
    }),

  // Update user preference
  updateUserPreference: subscribedProcedure
    .input(z.object({
      organizationMode: z.enum(['tags', 'categories']),
    }))
    .mutation(async ({ ctx, input }) => {
      const preference = await ctx.db.userPreference.upsert({
        where: { userPubkey: ctx.nostrPubkey },
        create: {
          userPubkey: ctx.nostrPubkey,
          organizationMode: input.organizationMode,
        },
        update: {
          organizationMode: input.organizationMode,
        },
      })

      return preference
    }),

  // ==================== SYNC OPERATIONS ====================

  // Get all subscriptions including soft-deleted for sync
  getSubscriptionsForSync: subscribedProcedure
    .query(async ({ ctx }) => {
      const subscriptions = await ctx.db.subscription.findMany({
        where: {
          userPubkey: ctx.nostrPubkey,
        },
        include: {
          feed: true,
        },
      })

      return subscriptions.map(sub => ({
        type: sub.feed.type,
        url: sub.feed.url || sub.feed.npub || '',
        tags: sub.tags,
        deletedAt: sub.deletedAt,
      }))
    }),

  // Hard delete old soft-deleted subscriptions (cleanup)
  cleanupDeletedSubscriptions: subscribedProcedure
    .input(z.object({
      olderThanDays: z.number().default(90),
    }))
    .mutation(async ({ ctx, input }) => {
      const cutoffDate = new Date()
      cutoffDate.setDate(cutoffDate.getDate() - input.olderThanDays)

      const result = await ctx.db.subscription.deleteMany({
        where: {
          userPubkey: ctx.nostrPubkey,
          deletedAt: {
            not: null,
            lt: cutoffDate,
          },
        },
      })

      return { deletedCount: result.count }
    }),

  // Mark read items as synced
  markReadItemsSynced: subscribedProcedure
    .input(z.object({
      itemIds: z.array(z.string()).max(1000),
    }))
    .mutation(async ({ ctx, input }) => {
      await ctx.db.readItem.updateMany({
        where: {
          userPubkey: ctx.nostrPubkey,
          itemId: {
            in: input.itemIds,
          },
        },
        data: {
          syncedAt: new Date(),
        },
      })

      return { success: true }
    }),

  // Get unsynced read items
  getUnsyncedReadItems: subscribedProcedure
    .query(async ({ ctx }) => {
      const readItems = await ctx.db.readItem.findMany({
        where: {
          userPubkey: ctx.nostrPubkey,
          syncedAt: null,
        },
        include: {
          feedItem: {
            select: {
              guid: true,
            },
          },
        },
      })

      return readItems
        .filter(item => item.feedItem.guid)
        .map(item => ({
          itemId: item.itemId,
          guid: item.feedItem.guid!,
          readAt: item.readAt,
        }))
    }),
  // Read-status keys for the kind 30405 event, newest read first, from feeds
  // the user still subscribes to, capped to what the web publishes (see
  // ReadSyncGuidCollector). The cap also bounds the response and the pages read.
  getReadGuidsForSync: subscribedProcedure
    .query(async ({ ctx }) => {
      limitPerUser('feed.getReadGuidsForSync', ctx.nostrPubkey, READ_GUIDS_FOR_SYNC_PER_MINUTE, 60 * 1000)
      const subscriptions = await ctx.db.subscription.findMany({
        where: { userPubkey: ctx.nostrPubkey, deletedAt: null },
        select: { feedId: true },
      })
      const feedIds = subscriptions.map((sub: { feedId: string }) => sub.feedId)
      if (feedIds.length === 0) return { guids: [] as string[] }

      const PAGE_SIZE = 1000
      const collector = new ReadSyncGuidCollector()
      let cursor: string | undefined
      while (!collector.full) {
        const page = await ctx.db.readItem.findMany({
          where: { userPubkey: ctx.nostrPubkey, feedItem: { feedId: { in: feedIds } } },
          orderBy: [{ readAt: 'desc' }, { id: 'desc' }],
          select: { id: true, feedItem: { select: { guid: true, url: true } } },
          take: PAGE_SIZE,
          ...(cursor ? { cursor: { id: cursor }, skip: 1 } : {}),
        })
        for (const row of page) collector.add(readSyncKey(row.feedItem))
        if (page.length < PAGE_SIZE) break
        cursor = page[page.length - 1]!.id
      }
      return { guids: collector.guids }
    }),

  // Apply a pulled kind 30405 event: mark read the user's subscribed items whose
  // key matches. Additive only, as on the desktop: a key missing from the list
  // never marks anything unread. With feedIds, only the caller's active
  // subscriptions among them are touched, so the list can be applied to newly
  // subscribed feeds without being applied again to feeds that already had it;
  // ids of feeds the caller does not subscribe to are ignored.
  markReadByGuids: subscribedProcedure
    .input(markReadByGuidsInputSchema)
    .mutation(async ({ ctx, input }) => {
      if (input.feedIds) {
        limitPerUser('feed.markReadByGuids.cover', ctx.nostrPubkey, MARK_READ_BY_GUIDS_COVER_PER_10_MIN, 10 * 60 * 1000)
      } else {
        limitPerUser('feed.markReadByGuids', ctx.nostrPubkey, MARK_READ_BY_GUIDS_PER_10_MIN, 10 * 60 * 1000)
      }
      const guids = [...new Set(input.guids)].filter(g => g.length > 0)
      if (guids.length === 0) return { marked: 0 }

      // A cover call may come from a browser holding an older list of uncovered
      // feeds, so it skips feeds another browser has covered since: applying the
      // list there again would re-read items the user has marked unread.
      const subscriptions = await ctx.db.subscription.findMany({
        where: {
          userPubkey: ctx.nostrPubkey,
          deletedAt: null,
          ...(input.feedIds ? { feedId: { in: [...new Set(input.feedIds)] }, readListAppliedAt: null } : {}),
        },
        select: { feedId: true },
      })
      const feedIds = subscriptions.map((sub: { feedId: string }) => sub.feedId)
      if (feedIds.length === 0) return { marked: 0 }

      let marked = 0
      for (const part of chunk(guids, GUID_QUERY_CHUNK)) {
        const items = await ctx.db.feedItem.findMany({
          where: {
            feedId: { in: feedIds },
            OR: [{ guid: { in: part } }, { guid: null, url: { in: part } }],
            readItems: { none: { userPubkey: ctx.nostrPubkey } },
          },
          select: { id: true },
        })
        if (items.length === 0) continue
        const result = await ctx.db.readItem.createMany({
          data: items.map((item: { id: string }) => ({ userPubkey: ctx.nostrPubkey, itemId: item.id })),
          skipDuplicates: true,
        })
        marked += result.count
      }
      return { marked }
    }),

  // The caller's active subscriptions the pulled read list has not been applied
  // to yet (see Subscription.readListAppliedAt), at most READ_SYNC_FEED_IDS_MAX
  // of them; `more` says whether others remain. The server decides, not the
  // client's feed list, which may be filtered by category or tag.
  getReadSyncUncoveredFeeds: subscribedProcedure
    .query(async ({ ctx }) => {
      limitPerUser('feed.getReadSyncUncoveredFeeds', ctx.nostrPubkey, READ_SYNC_UNCOVERED_PER_10_MIN, 10 * 60 * 1000)
      const rows = await ctx.db.subscription.findMany({
        // A feed whose first fetch stored no items has nothing to match yet.
        // Marking it applied now would leave the items its next refresh
        // brings without the list, so it stays uncovered until it has some.
        where: { userPubkey: ctx.nostrPubkey, deletedAt: null, readListAppliedAt: null, feed: { items: { some: {} } } },
        select: { feedId: true },
        orderBy: { createdAt: 'asc' },
        take: READ_SYNC_FEED_IDS_MAX + 1,
      })
      const feedIds = rows.slice(0, READ_SYNC_FEED_IDS_MAX).map((row: { feedId: string }) => row.feedId)
      return { feedIds, more: rows.length > READ_SYNC_FEED_IDS_MAX }
    }),

  // Record that the pulled read list has been applied to these feeds, so no
  // browser applies it to them again. Only the caller's active subscriptions
  // not yet marked are touched, which keeps the first time it was applied.
  markReadListApplied: subscribedProcedure
    .input(markReadListAppliedInputSchema)
    .mutation(async ({ ctx, input }) => {
      limitPerUser('feed.markReadListApplied', ctx.nostrPubkey, MARK_READ_LIST_APPLIED_PER_10_MIN, 10 * 60 * 1000)
      const result = await ctx.db.subscription.updateMany({
        where: {
          userPubkey: ctx.nostrPubkey,
          deletedAt: null,
          readListAppliedAt: null,
          feedId: { in: [...new Set(input.feedIds)] },
        },
        data: { readListAppliedAt: new Date() },
      })
      return { updated: result.count }
    }),

  // The created_at of the newest kind 30405 event any of the caller's browsers
  // applied or published, or null. Read state lives here, shared by all of
  // them, so a browser must not apply an event this says is already applied,
  // even though its own watermark (in localStorage) has never seen it.
  getReadListAppliedCreatedAt: subscribedProcedure
    .input(getReadListAppliedInputSchema)
    .query(async ({ ctx }) => {
      limitPerUser('feed.getReadListAppliedCreatedAt', ctx.nostrPubkey, READ_LIST_APPLIED_CREATED_AT_PER_10_MIN, 10 * 60 * 1000)
      const row = await ctx.db.readSyncState.findUnique({
        where: { userPubkey: ctx.nostrPubkey },
        select: { readListAppliedCreatedAt: true },
      })
      return { createdAt: row ? Number(row.readListAppliedCreatedAt) : null }
    }),

  // Record that an event with this created_at was applied or published. Only
  // ever raised: each step is one conditional statement, so a browser that
  // records an older event after another recorded a newer one changes nothing.
  advanceReadListAppliedCreatedAt: subscribedProcedure
    .input(advanceReadListAppliedInputSchema)
    .mutation(async ({ ctx, input }) => {
      limitPerUser('feed.advanceReadListAppliedCreatedAt', ctx.nostrPubkey, READ_LIST_APPLIED_CREATED_AT_PER_10_MIN, 10 * 60 * 1000)
      const createdAt = BigInt(input.createdAt)
      // An insert that skips an existing row, so two browsers recording at
      // once cannot both create it and fail on the key.
      const created = await ctx.db.readSyncState.createMany({
        data: [{ userPubkey: ctx.nostrPubkey, readListAppliedCreatedAt: createdAt }],
        skipDuplicates: true,
      })
      if (created.count > 0) return { advanced: true }
      const raised = await ctx.db.readSyncState.updateMany({
        where: { userPubkey: ctx.nostrPubkey, readListAppliedCreatedAt: { lt: createdAt } },
        data: { readListAppliedCreatedAt: createdAt },
      })
      return { advanced: raised.count > 0 }
    }),
})
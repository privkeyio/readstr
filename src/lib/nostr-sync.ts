import { SimplePool, Event, nip19 } from 'nostr-tools'
import type { Filter, UnsignedEvent } from 'nostr-tools'
import { z } from 'zod'
import { normalizeViews, type SavedView } from './saved-views'
import { getDefaultRelays, getUserOrDefaultRelays } from './relays'
import type { ReadingPrefs, Theme } from '@/contexts/ThemeContext'

// Privacy note: sync events (kinds 30404, 30405 and 30406) are published to
// public relays in cleartext by design. The subscription list must stay
// readable by the server-side sync path (fetchSubscriptionListFromServer),
// which holds no private key under the keyless NIP-07 model and therefore
// cannot decrypt it. Do not put anything in these events that should not be
// public, and treat a user's pubkey as permanently linkable to their
// subscriptions, read status and saved views.
// Carve-out for kind 30406 (saved views): keywords.exclude (mute words) is
// stripped before publish and never leaves the device; the remaining view
// fields (name, icon, keywords.include, source ids) are published in cleartext
// like the other kinds.

// Kind 30404 for subscription list sync
const SUBSCRIPTION_LIST_KIND = 30404
// Kind 30405 for read status sync
const READ_STATUS_KIND = 30405
// Kind 30406 for saved smart-views sync
const VIEW_LIST_KIND = 30406
// Kind 30407 for reading + theme preferences sync
const READING_PREFS_KIND = 30407

const debugLog = (...args: unknown[]) => {
  if (process.env.NODE_ENV === 'development') console.log(...args)
}

// Subscription list event structure
export interface SubscriptionList {
  rss: string[] // RSS feed URLs
  nostr: string[] // Nostr npubs for long-form content
  tags?: Record<string, string[]> // Optional: tags per feed (feedUrl -> tags)
  categories?: Record<string, { name: string; color?: string; icon?: string }> // Optional: category info per feed (feedUrl -> category)
  deleted?: string[] // Feeds that were explicitly removed (URLs or npubs)
  // Set by parsing only, never published: keys whose category entry was
  // dropped as invalid, so a pull keeps those feeds' categories.
  droppedCategoryKeys?: string[]
  lastUpdated?: number // Unix timestamp
}

// Read status sync using kind 30405
export interface ReadStatusList {
  itemGuids: string[] // FeedItem guids that have been read
  lastUpdated?: number // Unix timestamp
}

// Caps bound untrusted relay payloads so a malicious/malformed event cannot
// drive resource-exhaustion (the server loops over these arrays to import/fetch).
// Oversized or malformed payloads fail validation and are rejected wholesale.
// MAX_CONTENT_BYTES bounds event.content; getNewestReplaceableEvent skips frames
// over the cap during selection so an oversized payload is never parsed. It
// comfortably covers an honest max-size read-status list (~100k short guids).
export const MAX_CONTENT_BYTES = 8 * 1024 * 1024 // max raw event.content length before parsing
export const MAX_SYNC_FEEDS = 5000 // max rss/nostr/deleted entries, and tags/categories keys
export const MAX_READ_ITEMS = 100000 // max read itemGuids
const MAX_URL_LEN = 2048 // max length of a feed URL / npub
const SYNC_QUERY_TIMEOUT_MS = 8000 // max time to wait for relays when fetching sync events
export const MAX_GUID_LEN = 256 // max length of a read-status itemGuid
const MAX_TAGS_PER_FEED = 100 // max tags attached to a single feed
const MAX_VIEWS_SYNC = 100 // max saved views accepted from a relay payload

// Postgres text cannot hold NUL, so a name with one would fail every write of
// it, and other C0 controls are no names either: those tags and category
// entries are dropped rather than the whole list.
const hasControlChar = (s: string) => {
  for (let i = 0; i < s.length; i++) if (s.charCodeAt(i) < 0x20) return true
  return false
}

const subscriptionListSchema: z.ZodType<SubscriptionList> = z.object({
  rss: z.array(z.string().max(MAX_URL_LEN)).max(MAX_SYNC_FEEDS),
  nostr: z.array(z.string().max(MAX_URL_LEN)).max(MAX_SYNC_FEEDS),
  tags: z
    .record(
      z.string().max(MAX_URL_LEN),
      z.array(z.string().max(256)).max(MAX_TAGS_PER_FEED).transform(tags => tags.filter(t => !hasControlChar(t)))
    )
    .refine(o => Object.keys(o).length <= MAX_SYNC_FEEDS, 'too many tag entries')
    .optional(),
  categories: z
    .record(
      z.string().max(MAX_URL_LEN),
      z.object({
        name: z.string().max(256),
        color: z.string().max(64).optional(),
        icon: z.string().max(256).optional(),
      })
    )
    .refine(o => Object.keys(o).length <= MAX_SYNC_FEEDS, 'too many category entries')
    .optional(),
  deleted: z.array(z.string().max(MAX_URL_LEN)).max(MAX_SYNC_FEEDS).optional(),
  lastUpdated: z.number().int().nonnegative().optional(),
}).transform(({ categories, ...list }) => {
  if (!categories) return list
  const kept: NonNullable<SubscriptionList['categories']> = {}
  const droppedCategoryKeys: string[] = []
  for (const [key, c] of Object.entries(categories)) {
    if ([c.name, c.color ?? '', c.icon ?? ''].some(hasControlChar)) droppedCategoryKeys.push(key)
    else kept[key] = c
  }
  return { ...list, categories: kept, ...(droppedCategoryKeys.length > 0 && { droppedCategoryKeys }) }
})

// zod's string max counts code points, but both apps measure guids in UTF-16
// units (string.length here, QString::size on the desktop), so the length is
// checked directly to keep the cap identical on both sides.
export const readGuidSchema = z.string().refine((s) => s.length <= MAX_GUID_LEN, {
  message: `guid longer than ${MAX_GUID_LEN} UTF-16 units`,
})

export const readStatusListSchema: z.ZodType<ReadStatusList> = z.object({
  itemGuids: z.array(readGuidSchema).max(MAX_READ_ITEMS),
  lastUpdated: z.number().int().nonnegative().optional(),
})

// Saved smart-views sync (kind 30406). Caps mirror the subscription schema's
// defensive style; final canonical shaping (cap/reorder/sanitize) is delegated to
// normalizeViews, so the schema stays permissive on extra/unknown fields.
const syncViewSchema = z
  .object({
    id: z.string().max(256).optional(),
    name: z.string().max(64),
    icon: z.string().max(8).optional(),
    order: z.number().optional(),
    source: z
      .object({
        kind: z.string().max(32),
        feedId: z.string().max(256).optional(),
        categoryId: z.string().max(256).optional(),
        tags: z.array(z.string().max(256)).max(MAX_SYNC_FEEDS).optional(),
      })
      .passthrough()
      .optional(),
    readState: z.string().max(16).optional(),
    sort: z.string().max(16).optional(),
    keywords: z
      .object({
        include: z.array(z.string().max(256)).max(MAX_SYNC_FEEDS).optional(),
        exclude: z.array(z.string().max(256)).max(MAX_SYNC_FEEDS).optional(),
      })
      .passthrough()
      .optional(),
    organizationMode: z.string().max(16).optional(),
  })
  .passthrough()

const viewListSchema = z.object({
  views: z.array(syncViewSchema).max(MAX_VIEWS_SYNC),
  lastUpdated: z.number().int().nonnegative().optional(),
})

// Reading + theme preferences sync (kind 30407). Permissive on shape; final
// clamping is delegated to normalizeReading in the consumer (feed-reader).
const readingPrefsSyncSchema = z.object({
  reading: z
    .object({
      scale: z.number().optional(),
      contentFont: z.string().max(64).optional(),
      headingFont: z.string().max(64).optional(),
      lineHeight: z.number().optional(),
      measure: z.string().max(16).optional(),
      paraGap: z.string().max(16).optional(),
    })
    .partial()
    .optional(),
  theme: z.enum(['light', 'dark', 'newspaper', 'parchment']).optional(),
  lastUpdated: z.number().int().nonnegative().optional(),
})

// Helper to get relays from localStorage or use defaults
export function getSyncRelays(): string[] {
  return getUserOrDefaultRelays()
}

/**
 * Get relays for server-side sync from provided list or defaults
 */
export function getSyncRelaysFromServer(providedRelays?: string[]): string[] {
  if (providedRelays && providedRelays.length > 0) {
    return providedRelays
  }
  return getDefaultRelays()
}

// Get the user's pubkey in hex format
function getPubkeyHex(npubOrHex: string): string {
  if (npubOrHex.startsWith('npub')) {
    const decoded = nip19.decode(npubOrHex)
    if (decoded.type === 'npub') {
      return decoded.data
    }
    throw new Error('Invalid npub')
  }
  return npubOrHex
}

// Verify a relay-returned event actually matches the requested author, kind, and d-tag.
// nostr-tools validates the signature but does not enforce these against the filter,
// so a malicious relay could return a validly-signed event from a different author.
function isExpectedEvent(
  event: Event,
  pubkeyHex: string,
  kind: number,
  dTag: string
): boolean {
  if (event.pubkey.toLowerCase() !== pubkeyHex.toLowerCase()) return false
  if (event.kind !== kind) return false
  const eventDTag = event.tags.find(t => t[0] === 'd')?.[1]
  return eventDTag === dTag
}

// Replaceable events (kind 30000-39999) should have a single newest version, but
// a relay that retains older versions can return a stale one under pool.get's
// implicit limit:1, hiding the true-newest from the result and poisoning the
// freshness watermark so later imports are blocked. Query without a limit so every
// retained version is returned, then select the newest by created_at. Do NOT
// re-add limit:1 here — that reintroduces the bug.
async function getNewestReplaceableEvent(
  pool: SimplePool,
  relays: string[],
  pubkeyHex: string,
  kind: number,
  dTag: string,
  accept?: (event: Event) => boolean
): Promise<Event | null> {
  // maxWait bounds the query so an unresponsive relay can't hang the fetch (and
  // leak the pool, which is closed in the caller's finally) indefinitely.
  const events = await pool.querySync(relays, {
    kinds: [kind],
    authors: [pubkeyHex],
    '#d': [dTag],
  }, { maxWait: SYNC_QUERY_TIMEOUT_MS })
  return selectNewestEvent(events, pubkeyHex, kind, dTag, accept).newest
}

/**
 * Like pool.querySync, but also reports whether at least one relay sent EOSE.
 * querySync resolves the same way when every relay times out or fails to
 * connect as when they all answer with nothing, and a caller that publishes a
 * replacement needs to tell "no event exists" from "no relay answered". Each
 * subscription's own EOSE timeout is set past our deadline, so oneose fires
 * only for a real EOSE. The caller closes the pool, which closes any
 * subscription still open.
 */
async function queryTrackingEose(
  pool: SimplePool,
  relays: string[],
  filter: Filter,
  maxWait: number
): Promise<{ events: Event[]; complete: boolean }> {
  const events: Event[] = []
  const subs: { close: () => void }[] = []
  // A publish may have reached a single relay, so "no relay has it" needs an
  // EOSE from every relay that connected; one that connected and then timed
  // out or closed may hold the only copy. Relays that never connect cannot
  // answer either way and are left out, so one dead relay does not block sync.
  let connected = 0
  let eosedCount = 0
  let finished = false
  let timer: ReturnType<typeof setTimeout> | undefined
  await new Promise<void>((resolve) => {
    let pending = relays.length
    const settle = () => {
      if (--pending <= 0) resolve()
    }
    timer = setTimeout(resolve, maxWait)
    if (pending === 0) resolve()
    for (const url of relays) {
      pool.ensureRelay(url, { connectionTimeout: maxWait }).then((relay) => {
        if (finished) return
        connected++
        let done = false
        const finish = () => {
          if (done) return
          done = true
          settle()
        }
        subs.push(relay.subscribe([filter], {
          onevent: (event) => events.push(event),
          oneose: () => {
            if (!done) eosedCount++
            finish()
          },
          onclose: finish,
          eoseTimeout: maxWait * 2,
        }))
      }, settle)
    }
  })
  finished = true
  clearTimeout(timer)
  for (const sub of subs) sub.close()
  return { events, complete: eosedCount > 0 && eosedCount === connected }
}

// Also reports how many events from the expected author, kind and d-tag were
// skipped for size, so a caller can tell "nothing published" from "the only
// copy was too large to read".
function selectNewestEvent(
  events: Event[],
  pubkeyHex: string,
  kind: number,
  dTag: string,
  accept?: (event: Event) => boolean
): { newest: Event | null; oversizedSkipped: number } {
  let newest: Event | null = null
  let oversizedSkipped = 0
  for (const event of events) {
    if (!isExpectedEvent(event, pubkeyHex, kind, dTag)) continue
    if (accept && !accept(event)) continue
    // Skip oversized payloads during selection so a malicious relay can't make us
    // hold or parse a huge content frame even if it carries the highest created_at.
    if (event.content.length > MAX_CONTENT_BYTES) {
      oversizedSkipped++
      continue
    }
    if (!newest || event.created_at > newest.created_at) newest = event
  }
  if (oversizedSkipped > 0) {
    console.error(`Skipped ${oversizedSkipped} oversized replaceable event payload(s)`)
  }
  return { newest, oversizedSkipped }
}

// The server orders a subscription list's created_at against local unsubscribe
// times, so a list dated in the future would undo later unsubscribes, and a
// value Date or BigInt cannot hold would break every sync. Allow clock skew only.
export const MAX_FUTURE_SKEW_SECONDS = 600

export function isAcceptableListCreatedAt(
  createdAt: unknown,
  nowSeconds = Math.floor(Date.now() / 1000)
): createdAt is number {
  return (
    typeof createdAt === 'number' &&
    Number.isSafeInteger(createdAt) &&
    createdAt >= 0 &&
    createdAt <= nowSeconds + MAX_FUTURE_SKEW_SECONDS
  )
}

const acceptSubscriptionListEvent = (event: Event) => isAcceptableListCreatedAt(event.created_at)

/**
 * Publish a subscription list to Nostr relays using kind 30404
 * This is a replaceable event (kind 30000-39999), so newer versions replace older ones
 */
export async function publishSubscriptionList(
  subscriptionList: SubscriptionList,
  signEvent: (event: UnsignedEvent) => Promise<Event>
): Promise<{ success: boolean; eventId?: string; error?: string }> {
  const pool = new SimplePool()
  const relays = getSyncRelays()
  
  try {
    // Create the unsigned event
    const unsignedEvent: UnsignedEvent = {
      kind: SUBSCRIPTION_LIST_KIND,
      created_at: Math.floor(Date.now() / 1000),
      tags: [
        ['d', 'readstr-subscriptions'], // d-tag for replaceable event identification
        ['client', 'readstr'],
      ],
      content: JSON.stringify({
        ...subscriptionList,
        lastUpdated: Math.floor(Date.now() / 1000),
      }),
      pubkey: '', // Will be filled by the signing process
    }

    // Sign the event using NIP-07 or provided signer
    const signedEvent = await signEvent(unsignedEvent)
    
    // Publish to all relays
    const publishPromises = pool.publish(relays, signedEvent)
    
    // Wait for at least one relay to accept (use Promise.race as fallback)
    await Promise.race(publishPromises)
    
    debugLog('Published subscription list to Nostr:', signedEvent.id)
    
    return { success: true, eventId: signedEvent.id }
  } catch (error) {
    console.error('Failed to publish subscription list:', error)
    return { 
      success: false, 
      error: error instanceof Error ? error.message : 'Unknown error' 
    }
  } finally {
    pool.close(relays)
  }
}

/**
 * Fetch the user's subscription list from Nostr relays
 */
export async function fetchSubscriptionList(
  userPubkey: string
): Promise<{ success: boolean; data?: SubscriptionList; eventId?: string; createdAt?: number; error?: string }> {
  const pool = new SimplePool()
  const relays = getSyncRelays()
  
  try {
    const pubkeyHex = getPubkeyHex(userPubkey)

    // Fetch the newest subscription list event across relays
    const event = await getNewestReplaceableEvent(
      pool,
      relays,
      pubkeyHex,
      SUBSCRIPTION_LIST_KIND,
      'readstr-subscriptions',
      acceptSubscriptionListEvent
    )

    if (!event) {
      return {
        success: true,
        data: { rss: [], nostr: [] }, // Return empty list if none found
      }
    }

    const parsed = subscriptionListSchema.safeParse(JSON.parse(event.content))
    if (!parsed.success) {
      console.error('Rejected malformed subscription list payload:', parsed.error.message)
      return {
        success: true,
        data: { rss: [], nostr: [] },
      }
    }

    return {
      success: true,
      data: parsed.data,
      eventId: event.id,
      createdAt: event.created_at,
    }
  } catch (error) {
    console.error('Failed to fetch subscription list:', error)
    return {
      success: false,
      error: error instanceof Error ? error.message : 'Unknown error'
    }
  } finally {
    pool.close(relays)
  }
}

/**
 * Fetch the user's subscription list from Nostr relays (server-side version)
 * Accepts relays as parameter for server-side use
 */
export async function fetchSubscriptionListFromServer(
  userPubkey: string,
  relays?: string[]
): Promise<{ success: boolean; data?: SubscriptionList; eventId?: string; createdAt?: number; error?: string }> {
  const pool = new SimplePool()
  const syncRelays = getSyncRelaysFromServer(relays)
  
  try {
    const pubkeyHex = getPubkeyHex(userPubkey)

    // Fetch the newest subscription list event across relays
    const event = await getNewestReplaceableEvent(
      pool,
      syncRelays,
      pubkeyHex,
      SUBSCRIPTION_LIST_KIND,
      'readstr-subscriptions',
      acceptSubscriptionListEvent
    )

    if (!event) {
      return {
        success: true,
        data: { rss: [], nostr: [] }, // Return empty list if none found
      }
    }
    
    const parsed = subscriptionListSchema.safeParse(JSON.parse(event.content))
    if (!parsed.success) {
      console.error('Rejected malformed subscription list payload:', parsed.error.message)
      return {
        success: true,
        data: { rss: [], nostr: [] },
      }
    }

    return {
      success: true,
      data: parsed.data,
      eventId: event.id,
      createdAt: event.created_at,
    }
  } catch (error) {
    console.error('Failed to fetch subscription list:', error)
    return { 
      success: false, 
      error: error instanceof Error ? error.message : 'Unknown error' 
    }
  } finally {
    pool.close(syncRelays)
  }
}

/**
 * Build a subscription list from current feeds, including deleted feeds
 */
export function buildSubscriptionListFromFeeds(
  feeds: Array<{
    type: 'RSS' | 'NOSTR' | 'NOSTR_VIDEO'
    url: string
    tags?: string[]
    category?: { name: string; color?: string | null; icon?: string | null } | null
    deletedAt?: Date | null
  }>
): SubscriptionList {
  const rss: string[] = []
  const nostr: string[] = []
  const deleted: string[] = []
  const tags: Record<string, string[]> = {}
  const categories: Record<string, { name: string; color?: string; icon?: string }> = {}
  const setOrganization = (key: string, feedTags: string[] | undefined, category: typeof feeds[number]['category']) => {
    if (feedTags && feedTags.length > 0) tags[key] = feedTags
    else delete tags[key]
    if (category) {
      categories[key] = {
        name: category.name,
        color: category.color || undefined,
        icon: category.icon || undefined,
      }
    } else {
      delete categories[key]
    }
  }

  // The main and the video feed of an npub share one entry. It describes the
  // active main feed, or the active video feed when there is none, without the
  // 'video' tag every video feed carries; a pull adds that back to video feeds.
  const nostrKey = (url: string) => url.match(/npub\w+/)?.[0] || url
  const mainFeeds = feeds.filter((f) => f.type === 'NOSTR')
  const mainNpubs = new Set(mainFeeds.map((f) => nostrKey(f.url)))
  const activeMainNpubs = new Set(mainFeeds.filter((f) => !f.deletedAt).map((f) => nostrKey(f.url)))

  for (const feed of feeds) {
    const identifier = feed.type === 'RSS' ? feed.url : nostrKey(feed.url)

    // Track deleted feeds. A deleted npub means its main feed was dropped, so
    // a dropped video feed only counts when there is no main feed.
    if (feed.deletedAt) {
      if (feed.type !== 'NOSTR_VIDEO' || !mainNpubs.has(identifier)) deleted.push(identifier)
      continue
    }

    if (feed.type === 'RSS') {
      rss.push(feed.url)
      setOrganization(feed.url, feed.tags, feed.category)
    } else if (feed.type === 'NOSTR') {
      nostr.push(identifier)
      setOrganization(identifier, feed.tags, feed.category)
    } else if (feed.type === 'NOSTR_VIDEO') {
      nostr.push(identifier)
      if (!activeMainNpubs.has(identifier)) {
        setOrganization(identifier, feed.tags?.filter((t) => t !== 'video'), feed.category)
      }
    }
  }

  return { 
    rss, 
    nostr, 
    tags: Object.keys(tags).length > 0 ? tags : undefined,
    categories: Object.keys(categories).length > 0 ? categories : undefined,
    deleted: deleted.length > 0 ? deleted : undefined 
  }
}

/**
 * Normalize a URL for comparison purposes
 * Handles trailing slashes, protocol, and common variations
 */
export function normalizeUrlForComparison(url: string): string {
  try {
    const urlObj = new URL(url.trim())
    // Remove trailing slash from pathname
    let pathname = urlObj.pathname.replace(/\/+$/, '')
    // Lowercase the host, keeping a non-default port (URL drops 80/443)
    const hostname = urlObj.host.toLowerCase()
    // Sort and normalize search params
    urlObj.searchParams.sort()
    const search = urlObj.searchParams.toString()
    // Construct normalized URL without protocol
    return `${hostname}${pathname}${search ? '?' + search : ''}`
  } catch {
    // If URL parsing fails, just lowercase and trim
    return url.toLowerCase().trim().replace(/\/+$/, '')
  }
}

/**
 * Normalize an npub for comparison
 */
export function normalizeNpub(value: string): string {
  // Try to extract npub from the value (might be a URL or just npub)
  const match = value.match(/npub1[a-zA-Z0-9]+/)
  if (match) {
    return match[0].toLowerCase()
  }
  return value.toLowerCase().trim()
}

/**
 * Drop from an import the feeds the user unsubscribed from at or after the
 * list's created_at: the list predates that choice, so it must not undo it.
 * `subscriptions` includes soft-deleted rows with their deletedAt.
 */
export function excludeUnsubscribedSince<T extends { type: 'RSS' | 'NOSTR'; url: string }>(
  toAdd: T[],
  subscriptions: Array<{ type: 'RSS' | 'NOSTR' | 'NOSTR_VIDEO'; url: string; deletedAt?: Date | null }>,
  listCreatedAt: number | undefined
): T[] {
  const feedKey = (type: 'RSS' | 'NOSTR', url: string) =>
    type === 'RSS' ? `RSS:${normalizeUrlForComparison(url)}` : `NOSTR:${normalizeNpub(url)}`
  const listAtMs = listCreatedAt == null ? null : listCreatedAt * 1000
  const unsubscribed = new Set<string>()
  for (const sub of subscriptions) {
    if (!sub.deletedAt || !sub.url || sub.type === 'NOSTR_VIDEO') continue
    if (listAtMs != null && sub.deletedAt.getTime() < listAtMs) continue
    unsubscribed.add(feedKey(sub.type, sub.url))
  }
  return toAdd.filter((feed) => !unsubscribed.has(feedKey(feed.type, feed.url)))
}

/**
 * Merge remote subscription list with local feeds
 * Returns lists of feeds to add, remove, and local-only
 */
export function mergeSubscriptionLists(
  localFeeds: Array<{ type: 'RSS' | 'NOSTR' | 'NOSTR_VIDEO'; url: string; tags?: string[]; deletedAt?: Date | null }>,
  remoteList: SubscriptionList
): {
  toAdd: Array<{ type: 'RSS' | 'NOSTR'; url: string; tags?: string[]; category?: { name: string; color?: string; icon?: string } }>
  toRemove: Array<{ type: 'RSS' | 'NOSTR' | 'NOSTR_VIDEO'; url: string }>
  localOnly: Array<{ type: 'RSS' | 'NOSTR' | 'NOSTR_VIDEO'; url: string }>
} {
  // Normalize RSS URLs for comparison
  const localRssUrls = new Set(
    localFeeds
      .filter(f => f.type === 'RSS' && f.url && !f.deletedAt)
      .map(f => normalizeUrlForComparison(f.url))
  )
  
  // For Nostr feeds, extract and normalize npubs
  const localNpubs = new Set(
    localFeeds
      .filter(f => (f.type === 'NOSTR' || f.type === 'NOSTR_VIDEO') && !f.deletedAt)
      .filter(f => f.url) // Filter out empty URLs
      .map(f => normalizeNpub(f.url))
  )
  
  debugLog('🔍 Sync merge - Local RSS URLs (normalized):', Array.from(localRssUrls))
  debugLog('🔍 Sync merge - Local Nostr npubs (normalized):', Array.from(localNpubs))
  debugLog('🔍 Sync merge - Remote RSS URLs:', remoteList.rss)
  debugLog('🔍 Sync merge - Remote Nostr npubs:', remoteList.nostr)
  debugLog('🔍 Sync merge - Remote deleted feeds:', remoteList.deleted)
  
  const toAdd: Array<{ type: 'RSS' | 'NOSTR'; url: string; tags?: string[]; category?: { name: string; color?: string; icon?: string } }> = []
  const toRemove: Array<{ type: 'RSS' | 'NOSTR' | 'NOSTR_VIDEO'; url: string }> = []
  
  // Build set of remotely deleted feeds
  const remoteDeleted = new Set<string>()
  if (remoteList.deleted) {
    for (const deletedFeed of remoteList.deleted) {
      // Try to normalize as both URL and npub
      try {
        remoteDeleted.add(normalizeUrlForComparison(deletedFeed))
      } catch {
        remoteDeleted.add(normalizeNpub(deletedFeed))
      }
    }
  }
  
  // Check local feeds against remote deleted list
  for (const localFeed of localFeeds) {
    if (localFeed.deletedAt) continue // Skip already deleted
    
    const normalized = localFeed.type === 'RSS' 
      ? normalizeUrlForComparison(localFeed.url)
      : normalizeNpub(localFeed.url)
    
    if (remoteDeleted.has(normalized)) {
      debugLog(`🗑️ Feed was deleted remotely, marking for removal: ${localFeed.url}`)
      toRemove.push(localFeed)
    }
  }
  
  // Check RSS feeds
  for (const rssUrl of remoteList.rss) {
    const normalizedRemoteUrl = normalizeUrlForComparison(rssUrl)
    const exists = localRssUrls.has(normalizedRemoteUrl)
    
    debugLog(`🔍 RSS check: "${rssUrl}" -> normalized: "${normalizedRemoteUrl}" -> exists: ${exists}`)
    
    if (!exists) {
      toAdd.push({
        type: 'RSS',
        url: rssUrl,
        tags: remoteList.tags?.[rssUrl],
        category: remoteList.categories?.[rssUrl],
      })
    }
  }
  
  // Check Nostr feeds
  for (const npub of remoteList.nostr) {
    const normalizedRemoteNpub = normalizeNpub(npub)
    const exists = localNpubs.has(normalizedRemoteNpub)
    
    debugLog(`🔍 Nostr check: "${npub}" -> normalized: "${normalizedRemoteNpub}" -> exists: ${exists}`)
    
    if (!exists) {
      toAdd.push({
        type: 'NOSTR',
        url: npub,
        tags: remoteList.tags?.[npub],
        category: remoteList.categories?.[npub],
      })
    }
  }
  
  // Find local-only feeds (not in remote and not in deleted list)
  const remoteRssNormalized = new Set(remoteList.rss.map(u => normalizeUrlForComparison(u)))
  const remoteNpubsNormalized = new Set(remoteList.nostr.map(n => normalizeNpub(n)))
  
  const localOnly = localFeeds.filter(f => {
    if (!f.url || f.deletedAt) return false // Skip empty or deleted
    
    const normalized = f.type === 'RSS' 
      ? normalizeUrlForComparison(f.url)
      : normalizeNpub(f.url)
    
    const inRemote = f.type === 'RSS' 
      ? remoteRssNormalized.has(normalized)
      : remoteNpubsNormalized.has(normalized)
    
    const inDeleted = remoteDeleted.has(normalized)
    
    return !inRemote && !inDeleted
  })
  
  debugLog(`🔍 Sync result: ${toAdd.length} to add, ${toRemove.length} to remove, ${localOnly.length} local-only`)
  
  return { toAdd, toRemove, localOnly }
}

/**
 * Get the last sync timestamp from localStorage
 */
export function getLastSyncTime(): number | null {
  if (typeof window === 'undefined') return null
  const stored = localStorage.getItem('readstr_last_sync')
  return stored ? parseInt(stored, 10) : null
}

/**
 * Save the last sync timestamp to localStorage
 */
export function setLastSyncTime(timestamp: number): void {
  if (typeof window !== 'undefined') {
    localStorage.setItem('readstr_last_sync', timestamp.toString())
  }
}

/**
 * Whether cross-device sync of reading + theme preferences is enabled.
 * Opt-in, defaults to false (local-only).
 */
export function getPrefsSyncEnabled(): boolean {
  if (typeof window === 'undefined') return false
  return localStorage.getItem('readstr_prefs_sync') === 'true'
}

/**
 * Enable or disable cross-device sync of reading + theme preferences.
 */
export function setPrefsSyncEnabled(v: boolean): void {
  if (typeof window !== 'undefined') {
    localStorage.setItem('readstr_prefs_sync', v ? 'true' : 'false')
  }
}

export const READ_SYNC_KEY = 'readstr_read_sync'

/**
 * Whether read status is synced through Nostr (kind 30405). Opt-in, defaults to
 * false: the event is cleartext, so it publishes the user's reading history.
 */
// Set when the setting could not be saved. Sync then reads as off for the
// rest of the page session, so turning it off takes effect even when storage
// still holds 'true'.
let readSyncOffOverride = false

export function getReadSyncEnabled(): boolean {
  if (typeof window === 'undefined' || readSyncOffOverride) return false
  try {
    return localStorage.getItem(READ_SYNC_KEY) === 'true'
  } catch {
    return false
  }
}

export function setReadSyncEnabled(v: boolean): void {
  if (typeof window === 'undefined') return
  try {
    localStorage.setItem(READ_SYNC_KEY, v ? 'true' : 'false')
    readSyncOffOverride = false
  } catch (error) {
    // Storage disabled: the setting stays off.
    readSyncOffOverride = true
    console.warn('Could not save the read status sync setting, so sync stays off:', error)
  }
}

export const APPLIED_CREATEDAT_PREFIX = 'readstr_applied_createdat:'

/**
 * Get the created_at of the last applied sync event for a given d-tag.
 * This is a per-d-tag freshness watermark, separate from the rate-limit timestamp.
 */
export function getLastAppliedSyncCreatedAt(dTag: string): number | null {
  if (typeof window === 'undefined') return null
  const stored = localStorage.getItem(APPLIED_CREATEDAT_PREFIX + dTag)
  return stored ? parseInt(stored, 10) : null
}

/**
 * Persist the created_at of the last applied sync event for a given d-tag.
 */
export function setLastAppliedSyncCreatedAt(dTag: string, createdAt: number): void {
  if (typeof window !== 'undefined') {
    localStorage.setItem(APPLIED_CREATEDAT_PREFIX + dTag, createdAt.toString())
  }
}

/**
 * The watermark d-tag for one account's read status list. Unlike the other
 * lists, it is kept per account: applying it marks items read in that
 * account's server state, which every browser of the account then trusts (see
 * the applied created_at in read-sync.ts), so one account's watermark must
 * never make another skip its own list on a shared browser. The unkeyed
 * 'readstr-read-status' watermark older builds wrote is no longer read: on a
 * browser that predates the owner key, nothing says which account wrote it.
 */
export function readStatusWatermarkTag(npub: string): string {
  return `readstr-read-status:${npub}`
}

/**
 * Determine whether a fetched sync event is newer than the last applied one.
 * Equal-or-older events are stale and must be ignored to prevent rollback.
 */
export function isSyncEventFresh(dTag: string, fetchedCreatedAt?: number): boolean {
  if (fetchedCreatedAt == null) return false
  const stored = getLastAppliedSyncCreatedAt(dTag)
  return stored == null || fetchedCreatedAt > stored
}

/**
 * Advance the freshness watermark for a d-tag, but only when a created_at is
 * present and only monotonically. Centralizes the null-check and monotonic guard
 * so a missing created_at can't throw and a stale relay event can't roll the
 * watermark backward.
 */
export function advanceSyncWatermarkIfFresh(dTag: string, createdAt?: number): void {
  if (createdAt != null && isSyncEventFresh(dTag, createdAt)) {
    setLastAppliedSyncCreatedAt(dTag, createdAt)
  }
}

/**
 * Publish read status to Nostr relays using kind 30405. The event's created_at
 * is at least minCreatedAt, so a caller can keep its own events in order
 * within one second: relays keep only the newest replaceable event, and of
 * two with the same created_at they may keep either.
 */
export async function publishReadStatus(
  readItemGuids: string[],
  signEvent: (event: UnsignedEvent) => Promise<Event>,
  minCreatedAt = 0
): Promise<{ success: boolean; eventId?: string; createdAt?: number; error?: string }> {
  const pool = new SimplePool()
  const relays = getSyncRelays()
  
  try {
    const unsignedEvent: UnsignedEvent = {
      kind: READ_STATUS_KIND,
      created_at: Math.max(Math.floor(Date.now() / 1000), minCreatedAt),
      tags: [
        ['d', 'readstr-read-status'],
        ['client', 'readstr'],
      ],
      content: JSON.stringify({
        itemGuids: readItemGuids,
        lastUpdated: Math.floor(Date.now() / 1000),
      }),
      pubkey: '',
    }

    const signedEvent = await signEvent(unsignedEvent)
    // Promise.any, not race: the publish succeeds once any relay accepts it,
    // so one relay refusing or being down does not fail it.
    await Promise.any(pool.publish(relays, signedEvent))
    
    debugLog('Published read status to Nostr:', signedEvent.id)
    
    return { success: true, eventId: signedEvent.id, createdAt: signedEvent.created_at }
  } catch (error) {
    console.error('Failed to publish read status:', error)
    return { 
      success: false, 
      error: error instanceof Error ? error.message : 'Unknown error' 
    }
  } finally {
    pool.close(relays)
  }
}

/**
 * Result of fetching the newest kind 30405 event. `found: false` means every
 * relay that connected answered (EOSE) and none had an event, which is the
 * only case where "nothing published" is known rather than guessed. A timeout,
 * a malformed or oversized payload and other errors are `success: false`, so a
 * caller never mistakes them for an empty list it may publish over. A found
 * event has `complete: false` when some connected relay did not answer: a
 * newer event may sit there, so the caller may apply this one but must not
 * publish a replacement on the strength of it.
 */
export type ReadStatusFetchResult =
  | { success: true; found: false }
  | { success: true; found: true; data: ReadStatusList; createdAt: number; fresh: boolean; complete: boolean }
  | { success: false; error: string }

/**
 * Fetch read status from Nostr relays
 */
export async function fetchReadStatus(userPubkey: string): Promise<ReadStatusFetchResult> {
  const pool = new SimplePool()
  const relays = getSyncRelays()
  
  try {
    const pubkeyHex = getPubkeyHex(userPubkey)
    const { events, complete } = await queryTrackingEose(
      pool,
      relays,
      { kinds: [READ_STATUS_KIND], authors: [pubkeyHex], '#d': ['readstr-read-status'] },
      SYNC_QUERY_TIMEOUT_MS
    )
    const { newest: event, oversizedSkipped } = selectNewestEvent(events, pubkeyHex, READ_STATUS_KIND, 'readstr-read-status')

    if (!event) {
      // An event exists but cannot be read, so publishing over it would drop
      // whatever it holds.
      if (oversizedSkipped > 0) return { success: false, error: 'Read status event is too large' }
      return complete
        ? { success: true, found: false }
        : { success: false, error: 'Not every connected relay answered' }
    }
    
    const parsed = readStatusListSchema.safeParse(JSON.parse(event.content))
    if (!parsed.success) {
      console.error('Rejected malformed read status payload:', parsed.error.message)
      return { success: false, error: 'Malformed read status payload' }
    }

    // Defense-in-depth: `fresh` is false for a stale or replayed event, which
    // the caller must not apply, so a relay can't roll back read status. The
    // caller advances the watermark on apply (mirrors the subscription path),
    // so it isn't persisted here.
    return {
      success: true,
      found: true,
      data: parsed.data,
      createdAt: event.created_at,
      fresh: isSyncEventFresh(readStatusWatermarkTag(userPubkey), event.created_at),
      complete,
    }
  } catch (error) {
    console.error('Failed to fetch read status:', error)
    return {
      success: false,
      error: error instanceof Error ? error.message : 'Unknown error'
    }
  } finally {
    pool.close(relays)
  }
}

// Strip keywords.exclude from a view for publishing. The mute words are sensitive
// and must NEVER appear in the cleartext event; only include-keywords sync.
function stripViewForPublish(view: SavedView): SavedView {
  if (!view.keywords?.exclude) return view
  const keywords = { ...view.keywords }
  delete keywords.exclude
  const out = { ...view }
  if (keywords.include && keywords.include.length > 0) out.keywords = keywords
  else delete out.keywords
  return out
}

/**
 * Publish saved smart-views to Nostr relays using kind 30406
 * This is a replaceable event (kind 30000-39999), so newer versions replace older ones
 */
export async function publishViewList(
  views: SavedView[],
  signEvent: (event: UnsignedEvent) => Promise<Event>
): Promise<{ success: boolean; eventId?: string; error?: string }> {
  const pool = new SimplePool()
  const relays = getSyncRelays()

  try {
    // Privacy: strip mute words (keywords.exclude) from every view before it
    // ever leaves the device — they must not be published in cleartext.
    const publishable = views.map(stripViewForPublish)

    const unsignedEvent: UnsignedEvent = {
      kind: VIEW_LIST_KIND,
      created_at: Math.floor(Date.now() / 1000),
      tags: [
        ['d', 'readstr-views'],
        ['client', 'readstr'],
      ],
      content: JSON.stringify({
        views: publishable,
        lastUpdated: Math.floor(Date.now() / 1000),
      }),
      pubkey: '',
    }

    const signedEvent = await signEvent(unsignedEvent)
    const publishPromises = pool.publish(relays, signedEvent)
    await Promise.race(publishPromises)

    debugLog('Published view list to Nostr:', signedEvent.id)

    return { success: true, eventId: signedEvent.id }
  } catch (error) {
    console.error('Failed to publish view list:', error)
    return {
      success: false,
      error: error instanceof Error ? error.message : 'Unknown error',
    }
  } finally {
    pool.close(relays)
  }
}

/**
 * Fetch the user's saved smart-views from Nostr relays
 */
export async function fetchViewList(
  userPubkey: string
): Promise<{ success: boolean; data?: { views: SavedView[] }; eventId?: string; createdAt?: number; error?: string }> {
  const pool = new SimplePool()
  const relays = getSyncRelays()

  try {
    const pubkeyHex = getPubkeyHex(userPubkey)

    const event = await getNewestReplaceableEvent(
      pool,
      relays,
      pubkeyHex,
      VIEW_LIST_KIND,
      'readstr-views'
    )

    if (!event) {
      return {
        success: true,
        data: { views: [] },
      }
    }

    const parsed = viewListSchema.safeParse(JSON.parse(event.content))
    if (!parsed.success) {
      console.error('Rejected malformed view list payload:', parsed.error.message)
      return {
        success: true,
        data: { views: [] },
      }
    }

    return {
      success: true,
      data: { views: normalizeViews(parsed.data.views) },
      eventId: event.id,
      createdAt: event.created_at,
    }
  } catch (error) {
    console.error('Failed to fetch view list:', error)
    return {
      success: false,
      error: error instanceof Error ? error.message : 'Unknown error',
    }
  } finally {
    pool.close(relays)
  }
}

/**
 * Publish reading + theme preferences to Nostr relays using kind 30407
 * This is a replaceable event (kind 30000-39999), so newer versions replace older ones
 */
export async function publishReadingPrefs(
  payload: { reading: ReadingPrefs; theme: Theme },
  signEvent: (event: UnsignedEvent) => Promise<Event>
): Promise<{ success: boolean; eventId?: string; error?: string }> {
  const pool = new SimplePool()
  const relays = getSyncRelays()

  try {
    const unsignedEvent: UnsignedEvent = {
      kind: READING_PREFS_KIND,
      created_at: Math.floor(Date.now() / 1000),
      tags: [
        ['d', 'readstr-prefs'],
        ['client', 'readstr'],
      ],
      content: JSON.stringify({
        reading: payload.reading,
        theme: payload.theme,
        lastUpdated: Math.floor(Date.now() / 1000),
      }),
      pubkey: '',
    }

    const signedEvent = await signEvent(unsignedEvent)
    const publishPromises = pool.publish(relays, signedEvent)
    await Promise.race(publishPromises)

    debugLog('Published reading prefs to Nostr:', signedEvent.id)

    return { success: true, eventId: signedEvent.id }
  } catch (error) {
    console.error('Failed to publish reading prefs:', error)
    return {
      success: false,
      error: error instanceof Error ? error.message : 'Unknown error',
    }
  } finally {
    pool.close(relays)
  }
}

/**
 * Fetch the user's reading + theme preferences from Nostr relays
 */
export async function fetchReadingPrefs(
  userPubkey: string
): Promise<{ success: boolean; data?: { reading?: Partial<ReadingPrefs>; theme?: Theme }; eventId?: string; createdAt?: number; error?: string }> {
  const pool = new SimplePool()
  const relays = getSyncRelays()

  try {
    const pubkeyHex = getPubkeyHex(userPubkey)

    const event = await getNewestReplaceableEvent(
      pool,
      relays,
      pubkeyHex,
      READING_PREFS_KIND,
      'readstr-prefs'
    )

    if (!event) {
      return {
        success: true,
        data: {},
      }
    }

    const parsed = readingPrefsSyncSchema.safeParse(JSON.parse(event.content))
    if (!parsed.success) {
      console.error('Rejected malformed reading prefs payload:', parsed.error.message)
      return {
        success: true,
        data: {},
      }
    }

    return {
      success: true,
      data: {
        reading: parsed.data.reading as Partial<ReadingPrefs> | undefined,
        theme: parsed.data.theme,
      },
      eventId: event.id,
      createdAt: event.created_at,
    }
  } catch (error) {
    console.error('Failed to fetch reading prefs:', error)
    return {
      success: false,
      error: error instanceof Error ? error.message : 'Unknown error',
    }
  } finally {
    pool.close(relays)
  }
}

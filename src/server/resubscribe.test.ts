import { beforeEach, describe, expect, it, vi } from 'vitest'
import { feedRouter } from '@/server/api/routers/feed'
import { __resetRateLimitForTests } from '@/server/rate-limit'
import type { SubscriptionLookups } from '@/server/paywall'

vi.mock('@/lib/feed-discovery', () => ({
  discoverFeed: vi.fn(async (url: string) => ({ found: true, feedUrl: url, title: 'Example' })),
}))

vi.mock('@/lib/rss-parser', () => ({
  fetchAndParseFeed: vi.fn(async () => ({ title: 'Example', items: [] })),
}))

vi.mock('@/lib/nostr-sync', async (importOriginal) => ({
  ...(await importOriginal<typeof import('@/lib/nostr-sync')>()),
  fetchSubscriptionListFromServer: vi.fn(),
}))

// Relay events served to the real fetchSubscriptionListFromServer
const relayEvents: unknown[] = []
vi.mock('nostr-tools', async (importOriginal) => {
  const actual = await importOriginal<typeof import('nostr-tools')>()
  class FakePool {
    async querySync() {
      return relayEvents
    }
    close() {}
  }
  return { ...actual, SimplePool: FakePool }
})

const { fetchSubscriptionListFromServer } = await import('@/lib/nostr-sync')
const { discoverFeed } = await import('@/lib/feed-discovery')
const { fetchAndParseFeed } = await import('@/lib/rss-parser')
const actualSync = await vi.importActual<typeof import('@/lib/nostr-sync')>('@/lib/nostr-sync')

const PUBKEY = '3bf0c63fcb93463407af97a5e5ee64fa883d107ef9e558472c4eb9aaaefa459d'
const NPUB = 'npub180cvv07tjdrrgpa0j7j7tmnyl2yr6yr7l8j4s3evf6u64th6gkwsyjh6w6'
const URL_A = 'https://a.example/feed.xml'
const URL_B = 'https://b.example/feed.xml'

function ctx(db: unknown) {
  return { db: db as never, nostrPubkey: PUBKEY, clientIp: '127.0.0.1', subscriptionLookups: new Map() as SubscriptionLookups }
}

type Feed = {
  id: string
  type: 'RSS' | 'NOSTR' | 'NOSTR_VIDEO'
  url: string | null
  npub: string | null
  title: string
  isActive: boolean
  lastFetchedAt: Date | null
}
type Row = {
  id: string
  userPubkey: string
  feedId: string
  tags: string[]
  categoryId: string | null
  deletedAt: Date | null
  readListAppliedAt: Date | null
  organizedAt: Date | null
  updatedAt: Date
}
type Category = {
  id: string
  userPubkey: string
  name: string
  color: string | null
  icon: string | null
  sortOrder: number
  styledAt: Date | null
  updatedAt: Date
}
type Where = Record<string, unknown>

function checkDate(d: unknown) {
  if (d instanceof Date && Number.isNaN(d.getTime())) throw new Error('PrismaClientValidationError: Invalid Date')
}

function matchDate(value: Date | null, filter: unknown): boolean {
  if (filter === null) return value === null
  const f = filter as Record<string, unknown>
  for (const key of Object.keys(f)) {
    if (!['lt', 'gte', 'not'].includes(key)) throw new Error(`fake db: unsupported deletedAt filter ${key}`)
    checkDate(f[key])
  }
  if ('not' in f) {
    if (f.not !== null) throw new Error('fake db: only deletedAt.not = null is supported')
    if (value === null) return false
  }
  if (f.lt !== undefined && !(value !== null && value < (f.lt as Date))) return false
  if (f.gte !== undefined && !(value !== null && value >= (f.gte as Date))) return false
  return true
}

function categoryMatches(category: Category, where: Where): boolean {
  for (const [key, value] of Object.entries(where)) {
    switch (key) {
      case 'styledAt':
        if (!matchDate(category.styledAt, value)) return false
        break
      case 'OR':
        if (!(value as Where[]).some((w) => categoryMatches(category, w))) return false
        break
      default:
        throw new Error(`fake db: unsupported subscription category where key ${key}`)
    }
  }
  return true
}

// Throws on a where key it does not model, so a filter the code relies on can
// never be silently ignored by the fake.
function matches(row: Row, where: Where, categories: Category[] = []): boolean {
  for (const [key, value] of Object.entries(where)) {
    switch (key) {
      case 'id':
      case 'userPubkey':
      case 'categoryId':
        if (row[key] !== value) return false
        break
      case 'feedId':
        if (typeof value === 'string' ? row.feedId !== value : !(value as { in: string[] }).in.includes(row.feedId)) return false
        break
      case 'deletedAt':
      case 'organizedAt':
      case 'readListAppliedAt':
        if (!matchDate(row[key], value)) return false
        break
      case 'OR':
        if (!(value as Where[]).some((w) => matches(row, w, categories))) return false
        break
      case 'category': {
        const filter = value as Where
        if (Object.keys(filter).join() !== 'is') throw new Error('fake db: only category.is is supported')
        if (row.categoryId === null) return false
        // Fixtures name categories they do not create; the foreign key would
        // make them exist, so one not created counts as never styled.
        const category = categories.find((c) => c.id === row.categoryId) ?? ({ styledAt: null } as Category)
        if (!categoryMatches(category, filter.is as Where)) return false
        break
      }
      default:
        throw new Error(`fake db: unsupported subscription where key ${key}`)
    }
  }
  return true
}

type FeedWhere = { type?: string; url?: string; npub?: string; title?: { endsWith?: string; not?: { endsWith?: string } } }
function feedMatches(f: Feed, w: FeedWhere) {
  for (const key of Object.keys(w)) {
    if (!['type', 'url', 'npub', 'title'].includes(key)) throw new Error(`fake db: unsupported feed where key ${key}`)
  }
  if (w.type !== undefined && f.type !== w.type) return false
  if (w.url !== undefined && f.url !== w.url) return false
  if (w.npub !== undefined && f.npub !== w.npub) return false
  if (w.title?.endsWith && !f.title.endsWith(w.title.endsWith)) return false
  if (w.title?.not?.endsWith && f.title.endsWith(w.title.not.endsWith)) return false
  return true
}

const tick = () => new Promise((resolve) => setTimeout(resolve, 0))

// In-memory tables honouring the query shapes these paths use.
function fakeDb(feeds: Feed[], rows: Row[], categories: Category[] = []) {
  let seq = 1000
  const feedOf = (row: Row) => ({ ...feeds.find((f) => f.id === row.feedId)!, _count: { items: 0 }, items: [] })
  const withRelations = (row: Row) => ({ ...row, feed: feedOf(row), category: null })
  const byKey = (key: { userPubkey: string; feedId: string }) =>
    rows.find((r) => r.userPubkey === key.userPubkey && r.feedId === key.feedId)
  const newRow = (data: Partial<Row>) =>
    ({ id: `sub-${++seq}`, tags: [], categoryId: null, deletedAt: null, readListAppliedAt: null, organizedAt: null, ...data, updatedAt: new Date() }) as Row
  // Prisma's @updatedAt
  const touch = <T extends { updatedAt: Date }>(target: T, data: object) => Object.assign(target, data, { updatedAt: new Date() })
  return {
    feed: {
      findFirst: vi.fn(async ({ where }: { where: FeedWhere }) => feeds.find((f) => feedMatches(f, where)) ?? null),
      create: vi.fn(async ({ data }: { data: Partial<Feed> }) => {
        if (feeds.some((f) => f.type === data.type && ((data.url && f.url === data.url) || (data.npub && f.npub === data.npub))))
          throw new Error('P2002 Unique constraint failed on Feed')
        const feed = { id: `feed-${++seq}`, url: null, npub: null, isActive: false, lastFetchedAt: null, title: 'x', ...data } as Feed
        feeds.push(feed)
        return feed
      }),
      update: vi.fn(async ({ where, data }: { where: { id: string }; data: Partial<Feed> }) =>
        Object.assign(feeds.find((f) => f.id === where.id)!, data),
      ),
    },
    category: {
      findFirst: vi.fn(async ({ where }: { where: { userPubkey: string; name: string } }) =>
        categories.find((c) => c.userPubkey === where.userPubkey && c.name === where.name) ?? null,
      ),
      aggregate: vi.fn(async () => ({ _max: { sortOrder: categories.length ? Math.max(...categories.map((c) => c.sortOrder)) : null } })),
      create: vi.fn(async ({ data }: { data: Partial<Category> }) => {
        if (categories.some((c) => c.userPubkey === data.userPubkey && c.name === data.name))
          throw new Error('P2002 Unique constraint failed on Category')
        if (data.sortOrder !== undefined && data.sortOrder > 2147483647) throw new Error('integer out of range')
        if ([data.name, data.color, data.icon].some((v) => v?.includes('\u0000'))) throw new Error('invalid byte sequence 0x00')
        const category = { id: `cat-${++seq}`, color: null, icon: null, sortOrder: 0, styledAt: null, ...data, updatedAt: new Date() } as Category
        categories.push(category)
        return category
      }),
      updateMany: vi.fn(async ({ where, data }: {
        where: { userPubkey: string; id: { in: string[] }; OR?: Array<{ styledAt: unknown }> }
        data: Partial<Category>
      }) => {
        for (const key of Object.keys(where)) {
          if (!['userPubkey', 'id', 'OR'].includes(key)) throw new Error(`fake db: unsupported category where key ${key}`)
        }
        for (const w of where.OR ?? []) {
          if (Object.keys(w).join() !== 'styledAt') throw new Error('fake db: unsupported category OR filter')
        }
        const hit = categories.filter((c) => c.userPubkey === where.userPubkey && where.id.in.includes(c.id)
          && (where.OR === undefined || where.OR.some((w) => matchDate(c.styledAt, w.styledAt))))
        for (const c of hit) touch(c, data)
        return { count: hit.length }
      }),
      update: vi.fn(async ({ where, data }: { where: { id: string; userPubkey: string }; data: Partial<Category> }) => {
        const category = categories.find((c) => c.id === where.id && c.userPubkey === where.userPubkey)
        if (!category) throw new Error('P2025 Record not found')
        return touch(category, data)
      }),
      delete: vi.fn(async ({ where }: { where: { id: string; userPubkey: string } }) => {
        const i = categories.findIndex((c) => c.id === where.id && c.userPubkey === where.userPubkey)
        if (i < 0) throw new Error('P2025 Record not found')
        // onDelete: SetNull, which bypasses @updatedAt
        for (const r of rows) if (r.categoryId === where.id) r.categoryId = null
        return categories.splice(i, 1)[0]
      }),
      findMany: vi.fn(async ({ where, include }: {
        where: { userPubkey: string }
        include?: { _count?: { select: { subscriptions: true | { where: Where } } }; subscriptions?: { where?: Where } }
      }) => {
        const subsOf = (c: Category, filter: Where = {}) => rows.filter((r) => r.categoryId === c.id && matches(r, filter))
        return categories
          .filter((c) => c.userPubkey === where.userPubkey)
          .map((c) => {
            const countSelect = include?._count?.select.subscriptions
            return {
              ...c,
              ...(include?._count ? { _count: { subscriptions: subsOf(c, countSelect === true ? {} : countSelect?.where).length } } : {}),
              ...(include?.subscriptions ? { subscriptions: subsOf(c, include.subscriptions.where).map(withRelations) } : {}),
            }
          })
      }),
    },
    feedItem: { count: vi.fn(async () => 1), createMany: vi.fn(async () => ({ count: 0 })) },
    // The array form, whose queries the fake has already run in order
    $transaction: vi.fn(async (queries: Promise<unknown>[]) => Promise.all(queries)),
    userPreference: { findUnique: vi.fn(async () => null), upsert: vi.fn(async (args: { update: object }) => args) },
    subscription: {
      findMany: vi.fn(async ({ where }: { where: Where }) => rows.filter((r) => matches(r, where)).map(withRelations)),
      findUnique: vi.fn(async ({ where }: { where: { id?: string; userPubkey_feedId?: { userPubkey: string; feedId: string } } }) => {
        await tick()
        const row = where.id ? rows.find((r) => r.id === where.id) : byKey(where.userPubkey_feedId!)
        return row ? { ...row } : null
      }),
      create: vi.fn(async ({ data }: { data: Partial<Row> }) => {
        if (byKey(data as never)) throw new Error('P2002 Unique constraint failed on Subscription')
        const row = newRow(data)
        rows.push(row)
        return row
      }),
      update: vi.fn(async ({ where, data }: { where: { id: string }; data: Partial<Row> }) => {
        const row = rows.find((r) => r.id === where.id)
        if (!row) throw new Error('P2025 Record not found')
        return touch(row, data)
      }),
      updateMany: vi.fn(async ({ where, data }: { where: Where; data: Partial<Row> }) => {
        const hit = rows.filter((r) => matches(r, where, categories))
        for (const row of hit) touch(row, data)
        return { count: hit.length }
      }),
      upsert: vi.fn(async ({ where, create, update }: {
        where: { userPubkey_feedId: { userPubkey: string; feedId: string } }
        create: Partial<Row>
        update: Partial<Row>
      }) => {
        const row = byKey(where.userPubkey_feedId)
        if (row) return Object.keys(update).length ? touch(row, update) : row
        const created = newRow(create)
        rows.push(created)
        return created
      }),
    },
  }
}

const rss = (id: string, url: string, extra: Partial<Feed> = {}): Feed =>
  ({ id, type: 'RSS', url, npub: null, title: id, isActive: false, lastFetchedAt: null, ...extra })
const feedA = rss('feed-a', URL_A)
const feedB = rss('feed-b', URL_B)
const mainFeed: Feed = { id: 'main', type: 'NOSTR', url: null, npub: NPUB, title: 'Alice', isActive: false, lastFetchedAt: null }
const videoFeed: Feed = { id: 'video', type: 'NOSTR_VIDEO', url: null, npub: NPUB, title: 'Alice (Videos)', isActive: false, lastFetchedAt: null }
const APPLIED = new Date('2026-11-01T00:00:00Z')
const LIST_AT = Date.parse('2026-11-15T00:00:00Z') / 1000
const BEFORE = new Date((LIST_AT - 3600) * 1000)
const AFTER = new Date((LIST_AT + 3600) * 1000)

function row(feedId: string, extra: Partial<Row> = {}): Row {
  return {
    id: `sub-${feedId}`,
    userPubkey: PUBKEY,
    feedId,
    tags: ['old'],
    categoryId: 'cat-old',
    deletedAt: null,
    readListAppliedAt: APPLIED,
    organizedAt: null,
    updatedAt: BEFORE,
    ...extra,
  }
}

function category(id: string, name: string, extra: Partial<Category> = {}): Category {
  return { id, userPubkey: PUBKEY, name, color: null, icon: null, sortOrder: 0, styledAt: null, updatedAt: BEFORE, ...extra }
}

beforeEach(() => {
  __resetRateLimitForTests()
  vi.mocked(fetchSubscriptionListFromServer).mockReset()
  vi.mocked(discoverFeed).mockClear()
  vi.mocked(fetchAndParseFeed).mockClear()
  relayEvents.length = 0
  vi.restoreAllMocks()
})

describe('feed.subscribeFeed on an existing subscription row', () => {
  it('reactivates a soft-deleted row so it shows again and read sync re-applies', async () => {
    const rows = [row('feed-a', { deletedAt: new Date('2026-11-10T00:00:00Z') })]
    const db = fakeDb([feedA], rows)

    const result = await feedRouter.createCaller(ctx(db)).subscribeFeed({ type: 'RSS', url: URL_A, tags: ['news'] })

    expect(result).toMatchObject({ id: 'feed-a', tags: ['news'], categoryId: null })
    expect(db.subscription.create).not.toHaveBeenCalled()
    expect(rows).toHaveLength(1)
    expect(rows[0]).toMatchObject({ deletedAt: null, readListAppliedAt: null, tags: ['news'], categoryId: null })
  })

  it('leaves an active row untouched', async () => {
    const rows = [row('feed-a')]
    const before = { ...rows[0]! }
    const db = fakeDb([feedA], rows)

    const result = await feedRouter.createCaller(ctx(db)).subscribeFeed({ type: 'RSS', url: URL_A, tags: ['news'] })

    expect(result).toMatchObject({ id: 'feed-a', tags: ['old'] })
    expect(db.subscription.create).not.toHaveBeenCalled()
    expect(db.subscription.updateMany).not.toHaveBeenCalled()
    expect(rows[0]).toEqual(before)
  })

  it('lets the first of two concurrent resubscribes win and reports it to the second', async () => {
    const rows = [row('feed-a', { deletedAt: BEFORE })]
    const db = fakeDb([feedA], rows)
    const caller = feedRouter.createCaller(ctx(db))

    const results = await Promise.all([
      caller.subscribeFeed({ type: 'RSS', url: URL_A, tags: ['first'] }),
      caller.subscribeFeed({ type: 'RSS', url: URL_A, tags: ['second'] }),
    ])

    expect(rows).toHaveLength(1)
    expect(rows[0]).toMatchObject({ deletedAt: null, readListAppliedAt: null, tags: ['first'] })
    expect(results.map((r) => r.tags)).toEqual([['first'], ['first']])
  })

  it('reactivates both the main and the video subscription of a Nostr feed', async () => {
    const rows = [row('main', { deletedAt: BEFORE }), row('video', { deletedAt: BEFORE })]
    const db = fakeDb([mainFeed, videoFeed], rows)

    await feedRouter.createCaller(ctx(db)).subscribeFeed({ type: 'NOSTR', npub: NPUB, tags: ['x'] })

    expect(rows.map((r) => [r.feedId, r.deletedAt, r.readListAppliedAt, r.tags])).toEqual([
      ['main', null, null, ['x']],
      ['video', null, null, ['x', 'video']],
    ])
  })

  it('records a revive as an edit, but not one from a sync import', async () => {
    const rows = [row('main', { deletedAt: BEFORE }), row('video', { deletedAt: BEFORE }), row('feed-a', { deletedAt: BEFORE })]
    const db = fakeDb([mainFeed, videoFeed, feedA], rows)
    const caller = feedRouter.createCaller(ctx(db))

    await caller.subscribeFeed({ type: 'NOSTR', npub: NPUB, tags: ['x'], fromSync: true })
    await caller.subscribeFeed({ type: 'RSS', url: URL_A, tags: ['y'] })

    expect(rows.map((r) => [r.feedId, r.deletedAt, r.organizedAt === null])).toEqual([
      ['main', null, true],
      ['video', null, true],
      ['feed-a', null, false],
    ])
  })

  it('records a new subscription as an edit, but not one from a sync import', async () => {
    const rows: Row[] = []
    const db = fakeDb([feedA, feedB], rows)
    const caller = feedRouter.createCaller(ctx(db))

    await caller.subscribeFeed({ type: 'RSS', url: URL_A, fromSync: true })
    await caller.subscribeFeed({ type: 'RSS', url: URL_B })

    expect(rows.map((r) => [r.feedId, r.organizedAt === null])).toEqual([['feed-a', true], ['feed-b', false]])
  })
})

describe('feed category mutations', () => {
  it('trims a category name on create and rename, and rejects a blank one', async () => {
    const categories: Category[] = []
    const db = fakeDb([], [], categories)
    const caller = feedRouter.createCaller(ctx(db))

    const created = await caller.createCategory({ name: '  Work ' })
    await caller.createCategory({ name: 'Home', fromSync: true })

    expect(categories.map((c) => [c.name, c.styledAt === null || c.styledAt === undefined])).toEqual([['Work', false], ['Home', true]])
    await caller.updateCategory({ id: created.id, name: ' Office  ' })
    expect(categories[0]).toMatchObject({ name: 'Office' })
    await expect(caller.createCategory({ name: '   ' })).rejects.toThrow()
    await expect(caller.updateCategory({ id: created.id, name: '  ' })).rejects.toThrow()
  })
})

describe('feed.getFeeds applying a kind 30404 subscription list', () => {
  function remoteList(
    list: {
      rss?: string[]
      nostr?: string[]
      deleted?: string[]
      tags?: Record<string, string[]>
      categories?: Record<string, { name: string }>
      droppedCategoryKeys?: string[]
    },
    createdAt: number = LIST_AT,
  ) {
    vi.mocked(fetchSubscriptionListFromServer).mockResolvedValue({
      success: true,
      data: { rss: [], nostr: [], tags: {}, categories: {}, ...list } as never,
      createdAt,
    })
  }
  const sync = (db: unknown) => feedRouter.createCaller(ctx(db)).getFeeds({ forceSync: true })
  function keepPrefs(db: ReturnType<typeof fakeDb>) {
    const state: { prefs: Record<string, unknown> | null } = { prefs: null }
    db.userPreference.findUnique.mockImplementation(async () => state.prefs as never)
    db.userPreference.upsert.mockImplementation(async (args: { create?: object; update: object }) => {
      state.prefs = state.prefs ? { ...state.prefs, ...args.update } : { ...args.create }
      return args
    })
    return state
  }

  it('reactivates a feed unsubscribed before the list was published', async () => {
    const rows = [row('feed-a', { deletedAt: new Date('2026-11-10T00:00:00Z') })]
    const db = fakeDb([feedA], rows)
    remoteList({ rss: [URL_A] })

    const feeds = await sync(db)

    expect(rows).toHaveLength(1)
    expect(rows[0]).toMatchObject({ deletedAt: null, readListAppliedAt: null })
    expect(feeds.map((f) => f.id)).toEqual(['feed-a'])
  })

  it('keeps a feed unsubscribed after the list was published', async () => {
    const rows = [row('feed-a', { deletedAt: AFTER })]
    const db = fakeDb([feedA], rows)
    remoteList({ rss: [URL_A] })

    const feeds = await sync(db)

    expect(db.subscription.updateMany).not.toHaveBeenCalled()
    expect(db.subscription.upsert).not.toHaveBeenCalled()
    expect(rows[0]).toMatchObject({ deletedAt: AFTER, readListAppliedAt: APPLIED })
    expect(feeds).toEqual([])
  })

  it('keeps a feed unsubscribed in the same instant the list was published', async () => {
    const at = new Date(LIST_AT * 1000)
    const rows = [row('feed-a', { deletedAt: at })]
    const db = fakeDb([feedA], rows)
    remoteList({ rss: [URL_A] })

    expect(await sync(db)).toEqual([])
    expect(rows[0]).toMatchObject({ deletedAt: at, readListAppliedAt: APPLIED })
  })

  it('does not reset read sync coverage of an active feed', async () => {
    const rows = [row('feed-a'), row('feed-b', { deletedAt: BEFORE })]
    const db = fakeDb([feedA, feedB], rows)
    remoteList({ rss: [URL_A, URL_B] })

    await sync(db)

    expect(rows[0]).toMatchObject({ deletedAt: null, readListAppliedAt: APPLIED, tags: [] })
    expect(rows[1]).toMatchObject({ deletedAt: null, readListAppliedAt: null })
    expect(db.subscription.upsert).not.toHaveBeenCalled()
  })

  it.each([
    ['a trailing slash', 'https://a.example/feed.xml/'],
    ['an uppercase host', 'https://A.EXAMPLE/feed.xml'],
  ])('reactivates the existing row when the list spells the URL with %s', async (_, spelling) => {
    const feeds = [feedA]
    const rows = [row('feed-a', { deletedAt: BEFORE })]
    const db = fakeDb(feeds, rows)
    remoteList({ rss: [spelling, URL_A] })

    await sync(db)

    expect(discoverFeed).not.toHaveBeenCalled()
    expect(feeds).toHaveLength(1)
    expect(rows).toHaveLength(1)
    expect(rows[0]).toMatchObject({ deletedAt: null, readListAppliedAt: null })
  })

  it('gives a reactivated row the list category, or none, rather than its old one', async () => {
    const rows = [row('feed-a', { deletedAt: BEFORE }), row('feed-b', { deletedAt: BEFORE })]
    const db = fakeDb([feedA, feedB], rows, [category('cat-news', 'News')])
    remoteList({ rss: [URL_A, URL_B], tags: { [URL_A]: ['t'] }, categories: { [URL_A]: { name: 'News' } } })

    await sync(db)

    expect(rows[0]).toMatchObject({ deletedAt: null, categoryId: 'cat-news', tags: ['t'] })
    expect(rows[1]).toMatchObject({ deletedAt: null, categoryId: null, tags: [] })
  })

  it('keeps the tags of a row the user resubscribed to while the import ran', async () => {
    const rows = [row('feed-a', { deletedAt: BEFORE })]
    const db = fakeDb([feedA], rows)
    db.category.findMany.mockImplementation(async () => {
      Object.assign(rows[0]!, { deletedAt: null, tags: ['mine'], readListAppliedAt: null, organizedAt: new Date() })
      return [category('cat-news', 'News')] as never
    })
    remoteList({ rss: [URL_A], tags: { [URL_A]: ['remote'] }, categories: { [URL_A]: { name: 'News' } } })

    await sync(db)

    expect(rows[0]).toMatchObject({ deletedAt: null, tags: ['mine'], categoryId: 'cat-old' })
  })

  it('reactivates many feeds in batched queries', async () => {
    const feeds: Feed[] = []
    const rows: Row[] = []
    const urls: string[] = []
    for (let i = 0; i < 1200; i++) {
      const url = `https://f${i}.example/feed.xml`
      urls.push(url)
      feeds.push(rss(`f${i}`, url))
      rows.push(row(`f${i}`, { deletedAt: BEFORE }))
    }
    const db = fakeDb(feeds, rows)
    remoteList({ rss: urls })

    await sync(db)

    expect(rows.every((r) => r.deletedAt === null && r.readListAppliedAt === null)).toBe(true)
    expect(db.subscription.updateMany).toHaveBeenCalledTimes(3)
    expect(db.feed.findFirst).not.toHaveBeenCalled()
  })

  describe('Nostr feeds', () => {
    it('reactivates the main feed and its video feed, matching the npub case-insensitively', async () => {
      const feeds = [mainFeed, videoFeed]
      const rows = [row('main', { deletedAt: BEFORE }), row('video', { deletedAt: BEFORE })]
      const db = fakeDb(feeds, rows)
      const upper = 'npub1' + NPUB.slice(5).toUpperCase()
      remoteList({ nostr: [upper], tags: { [upper]: ['n'] } })

      await sync(db)

      expect(feeds).toHaveLength(2)
      expect(rows.map((r) => [r.feedId, r.deletedAt, r.readListAppliedAt, r.tags])).toEqual([
        ['main', null, null, ['n']],
        ['video', null, null, ['n', 'video']],
      ])
    })

    it('leaves a video feed unsubscribed after the list alone', async () => {
      const rows = [row('main', { deletedAt: BEFORE }), row('video', { deletedAt: AFTER })]
      const db = fakeDb([mainFeed, videoFeed], rows)
      remoteList({ nostr: [NPUB] })

      await sync(db)

      expect(rows[0]).toMatchObject({ deletedAt: null })
      expect(rows[1]).toMatchObject({ deletedAt: AFTER })
    })

    it('reactivates the main feed although the video feed is still subscribed', async () => {
      const rows = [row('main', { deletedAt: BEFORE }), row('video')]
      const db = fakeDb([mainFeed, videoFeed], rows)
      remoteList({ nostr: [NPUB] })

      await sync(db)

      expect(rows[0]).toMatchObject({ deletedAt: null, readListAppliedAt: null })
      expect(rows[1]).toMatchObject({ deletedAt: null, readListAppliedAt: APPLIED, tags: ['old'], categoryId: 'cat-old' })
    })

    it('brings back only the video feed when the list keeps the videos and records the main feed as deleted', async () => {
      const feeds = [mainFeed, videoFeed]
      const rows = [row('main', { deletedAt: BEFORE }), row('video', { deletedAt: BEFORE })]
      const db = fakeDb(feeds, rows)
      remoteList({ nostr: [NPUB], deleted: [NPUB], tags: { [NPUB]: ['n', 'video'] } })

      await sync(db)

      expect(feeds).toHaveLength(2)
      expect(rows).toHaveLength(2)
      expect(rows[0]).toMatchObject({ deletedAt: BEFORE, readListAppliedAt: APPLIED, tags: ['old'] })
      expect(rows[1]).toMatchObject({ deletedAt: null, readListAppliedAt: null, tags: ['n', 'video'] })
    })

    it('does not create the main feed when the list records it as deleted and no video row can return', async () => {
      const feeds: Feed[] = []
      const rows: Row[] = []
      const db = fakeDb(feeds, rows)
      remoteList({ nostr: [NPUB], deleted: [NPUB] })

      await sync(db)

      expect(feeds).toEqual([])
      expect(rows).toEqual([])
    })

    it('brings back both feeds when the list has the npub in nostr only', async () => {
      const rows = [row('main', { deletedAt: BEFORE }), row('video', { deletedAt: BEFORE })]
      const db = fakeDb([mainFeed, videoFeed], rows)
      remoteList({ nostr: [NPUB] })

      await sync(db)

      expect(rows.map((r) => [r.feedId, r.deletedAt, r.readListAppliedAt, r.tags])).toEqual([
        ['main', null, null, []],
        ['video', null, null, ['video']],
      ])
    })

    it('keeps the main feed unsubscribed when the list records the npub as deleted', async () => {
      const rows = [row('main', { deletedAt: BEFORE }), row('video')]
      const db = fakeDb([mainFeed, videoFeed], rows)
      remoteList({ nostr: [NPUB], deleted: [NPUB] })

      await sync(db)

      expect(rows[0]).toMatchObject({ deletedAt: BEFORE })
    })
  })

  describe('tags and categories of feeds already subscribed', () => {
    const OTHER = 'f'.repeat(64)

    it('files an existing feed under a new category, created with the list color and icon', async () => {
      const categories: Category[] = []
      const rows = [row('feed-a', { categoryId: null })]
      const db = fakeDb([feedA], rows, categories)
      remoteList({ rss: [URL_A], categories: { [URL_A]: { name: 'News', color: '#f00', icon: 'N' } } as never })

      await sync(db)

      expect(categories).toMatchObject([{ userPubkey: PUBKEY, name: 'News', color: '#f00', icon: 'N' }])
      expect(rows[0]).toMatchObject({ categoryId: categories[0]!.id })
    })

    it('moves a feed to another existing category, matched by name case-sensitively', async () => {
      const categories = [category('cat-old', 'Old'), category('cat-news', 'News'), category('cat-lower', 'tech')]
      const rows = [row('feed-a'), row('feed-b')]
      const db = fakeDb([feedA, feedB], rows, categories)
      remoteList({ rss: [URL_A, URL_B], categories: { [URL_A]: { name: 'News' }, [URL_B]: { name: 'Tech' } } })

      await sync(db)

      expect(rows[0]).toMatchObject({ categoryId: 'cat-news' })
      expect(categories.map((c) => c.name)).toEqual(['Old', 'News', 'tech', 'Tech'])
      expect(rows[1]).toMatchObject({ categoryId: categories[3]!.id })
      expect(categories[3]).toMatchObject({ sortOrder: 1 })
    })

    it('uncategorizes a listed feed the categories map leaves out, keeping the emptied category', async () => {
      const categories = [category('cat-old', 'Old')]
      const rows = [row('feed-a'), row('feed-b')]
      const db = fakeDb([feedA, feedB], rows, categories)
      remoteList({ rss: [URL_A], categories: { [URL_B]: { name: 'Old' } } })

      await sync(db)

      expect(rows[0]).toMatchObject({ categoryId: null })
      // Unlisted and without a tag entry, so left alone, as on the desktop
      expect(rows[1]).toMatchObject({ categoryId: 'cat-old', tags: ['old'] })
      expect(categories).toHaveLength(1)
    })

    it('keeps the category of a feed the map leaves out when the map is full', async () => {
      const full: Record<string, { name: string }> = {}
      for (let i = 0; i < 5000; i++) full[`https://x${i}.example/feed.xml`] = { name: 'Other' }
      const rows = [row('feed-a')]
      const db = fakeDb([feedA], rows, [category('cat-old', 'Old')])
      remoteList({ rss: [URL_A], tags: { [URL_A]: ['new'] }, categories: full })

      await sync(db)

      expect(rows[0]).toMatchObject({ categoryId: 'cat-old', tags: ['new'] })
    })

    it('follows the list tags, clears them for a listed feed without an entry, and leaves unlisted feeds alone', async () => {
      const urlC = 'https://c.example/feed.xml'
      const rows = [row('feed-a', { categoryId: null }), row('feed-b', { categoryId: null }), row('feed-c')]
      const db = fakeDb([feedA, feedB, rss('feed-c', urlC)], rows)
      remoteList({ rss: [URL_A, URL_B], tags: { [URL_A]: ['x', 'y', 'x'] } })

      await sync(db)

      expect(rows.map((r) => r.tags)).toEqual([['x', 'y'], [], ['old']])
      expect(rows[2]).toMatchObject({ categoryId: 'cat-old' })
    })

    it('gives a category the color and icon the list gives, and keeps the ones it leaves out', async () => {
      const categories = [
        category('cat-news', 'News', { color: '#000', icon: 'O' }),
        category('cat-tech', 'Tech', { color: '#111', icon: 'T' }),
        category('cat-mine', 'Mine', { color: '#222', styledAt: AFTER }),
      ]
      const rows = [row('feed-a', { categoryId: 'cat-news' }), row('feed-b', { categoryId: 'cat-tech' })]
      const db = fakeDb([feedA, feedB], rows, categories)
      remoteList({
        rss: [URL_A, URL_B],
        categories: {
          [URL_A]: { name: 'News' },
          'https://z.example/feed.xml': { name: 'News', color: '#f00', icon: 'N' },
          [URL_B]: { name: 'Tech', color: '#0f0' },
          'https://m.example/feed.xml': { name: 'Mine', color: '#333' },
        } as never,
      })

      await sync(db)

      expect(categories.map((c) => [c.name, c.color, c.icon])).toEqual([
        ['News', '#f00', 'N'],
        ['Tech', '#0f0', 'T'],
        ['Mine', '#222', null],
      ])
      expect(db.category.updateMany).toHaveBeenCalledTimes(2)
    })

    it.each([
      ['a trailing slash and an uppercase host', 'https://A.EXAMPLE/feed.xml/'],
      ['another scheme', 'http://a.example/feed.xml'],
    ])('finds the entry of an existing feed the list spells with %s', async (_, spelling) => {
      const rows = [row('feed-a')]
      const db = fakeDb([feedA], rows, [category('cat-news', 'News')])
      remoteList({ rss: [spelling], tags: { [spelling]: ['t'] }, categories: { [spelling]: { name: 'News' } } })

      await sync(db)

      expect(rows[0]).toMatchObject({ tags: ['t'], categoryId: 'cat-news' })
    })

    it('gives a Nostr feed the list tags and category, and leaves its video feed its own', async () => {
      const upper = 'npub1' + NPUB.slice(5).toUpperCase()
      const rows = [row('main'), row('video')]
      const db = fakeDb([mainFeed, videoFeed], rows, [category('cat-news', 'News')])
      remoteList({ nostr: [upper], tags: { [upper]: ['n'] }, categories: { [upper]: { name: 'News' } } })

      await sync(db)

      expect(rows.map((r) => [r.feedId, r.tags, r.categoryId])).toEqual([
        ['main', ['n'], 'cat-news'],
        ['video', ['old'], 'cat-old'],
      ])
    })

    it('gives a video feed without a main feed the list tags and category, with its video tag', async () => {
      const rows = [row('video', { tags: ['video', 'n'] })]
      const db = fakeDb([videoFeed], rows, [category('cat-news', 'News')])
      remoteList({ nostr: [NPUB], tags: { [NPUB]: ['n', 'm'] }, categories: { [NPUB]: { name: 'News' } } })

      await sync(db)

      expect(rows[0]).toMatchObject({ tags: ['n', 'm', 'video'], categoryId: 'cat-news' })
    })

    it('does not give a main Nostr feed the video tag of an entry older publishes took from its video feed', async () => {
      const rows = [row('main', { tags: ['a'] }), row('video', { tags: ['b', 'video'] })]
      const db = fakeDb([mainFeed, videoFeed], rows)
      remoteList({ nostr: [NPUB, NPUB], tags: { [NPUB]: ['b', 'video'] } })

      await sync(db)

      expect(rows.map((r) => [r.feedId, r.tags])).toEqual([
        ['main', ['b']],
        ['video', ['b', 'video']],
      ])
    })

    it('keeps the video tag of a main Nostr feed that has one', async () => {
      const rows = [row('main', { tags: ['a', 'video'], categoryId: null })]
      const db = fakeDb([mainFeed], rows)
      remoteList({ nostr: [NPUB], tags: { [NPUB]: ['a', 'video'] } })

      await sync(db)

      expect(rows[0]).toMatchObject({ tags: ['a', 'video'] })
      expect(db.subscription.updateMany).not.toHaveBeenCalled()
    })

    it('leaves an active main Nostr feed alone when the list keeps only its videos', async () => {
      const rows = [row('main'), row('video')]
      const db = fakeDb([mainFeed, videoFeed], rows)
      remoteList({ nostr: [NPUB], deleted: [NPUB], tags: { [NPUB]: ['n', 'video'] } })

      await sync(db)

      expect(rows.map((r) => [r.feedId, r.tags, r.categoryId])).toEqual([
        ['main', ['old'], 'cat-old'],
        ['video', ['n', 'video'], null],
      ])
    })

    it('keeps the tags and category of a feed edited here since the list was published', async () => {
      const editedAt = new Date(LIST_AT * 1000)
      const rows = [row('feed-a', { organizedAt: editedAt }), row('feed-b', { organizedAt: AFTER })]
      const db = fakeDb([feedA, feedB], rows, [category('cat-news', 'News')])
      remoteList({ rss: [URL_A, URL_B], tags: { [URL_B]: ['remote'] }, categories: { [URL_A]: { name: 'News' } } })

      await sync(db)

      expect(rows.map((r) => [r.tags, r.categoryId])).toEqual([[['old'], 'cat-old'], [['old'], 'cat-old']])
      expect(db.subscription.updateMany).not.toHaveBeenCalled()
    })

    it('keeps the feeds and the style of a category renamed here since the list was published', async () => {
      const categories = [category('cat-old', 'Headlines', { color: '#abc', styledAt: AFTER })]
      const rows = [row('feed-a', { tags: ['t'] })]
      const db = fakeDb([feedA], rows, categories)
      remoteList({ rss: [URL_A], tags: { [URL_A]: ['t'] } })

      await sync(db)

      expect(rows[0]).toMatchObject({ categoryId: 'cat-old', tags: ['t'] })
      expect(categories).toHaveLength(1)
    })

    it('keeps a feed uncategorized after its category was deleted here since the list', async () => {
      const categories = [category('cat-news', 'News')]
      const rows = [row('feed-a', { categoryId: 'cat-news' })]
      const db = fakeDb([feedA], rows, categories)
      await feedRouter.createCaller(ctx(db)).deleteCategory({ id: 'cat-news' })
      remoteList({ rss: [URL_A], tags: { [URL_A]: ['old'] }, categories: { [URL_A]: { name: 'News' } } }, Math.floor(Date.now() / 1000) - 60)

      await sync(db)

      expect(rows[0]).toMatchObject({ categoryId: null })
      expect(categories).toEqual([])
      expect(db.$transaction).toHaveBeenCalledTimes(1)
    })

    it('keeps an edit made while the pull ran', async () => {
      const rows = [row('feed-a')]
      const db = fakeDb([feedA], rows, [category('cat-news', 'News')])
      const findMany = db.category.findMany.getMockImplementation()!
      db.category.findMany.mockImplementation(async (args) => {
        Object.assign(rows[0]!, { tags: ['mine'], organizedAt: new Date() })
        return findMany(args)
      })
      remoteList({ rss: [URL_A], tags: { [URL_A]: ['remote'] }, categories: { [URL_A]: { name: 'News' } } })

      await sync(db)

      expect(rows[0]).toMatchObject({ tags: ['mine'], categoryId: 'cat-old' })
    })

    it("touches only the current user's subscriptions and categories", async () => {
      const categories = [category('cat-theirs', 'News', { userPubkey: OTHER, color: '#000' })]
      const rows = [row('feed-a'), row('feed-a', { id: 'sub-theirs', userPubkey: OTHER })]
      const db = fakeDb([feedA], rows, categories)
      remoteList({ rss: [URL_A], tags: { [URL_A]: ['t'] }, categories: { [URL_A]: { name: 'News', color: '#f00' } } as never })

      await sync(db)

      expect(rows[1]).toEqual(row('feed-a', { id: 'sub-theirs', userPubkey: OTHER }))
      expect(categories[0]).toMatchObject({ userPubkey: OTHER, color: '#000' })
      expect(categories[1]).toMatchObject({ userPubkey: PUBKEY, name: 'News', color: '#f00' })
      expect(rows[0]).toMatchObject({ tags: ['t'], categoryId: categories[1]!.id })
    })

    it('ignores a list no newer than the one last applied', async () => {
      const rows = [row('feed-a')]
      const db = fakeDb([feedA], rows)
      db.userPreference.findUnique.mockResolvedValue({ lastSubscriptionSyncCreatedAt: BigInt(LIST_AT) } as never)
      remoteList({ rss: [URL_A], tags: { [URL_A]: ['t'] } })

      await sync(db)

      expect(rows[0]).toMatchObject({ tags: ['old'], categoryId: 'cat-old' })
    })

    it('updates many feeds in batched queries', async () => {
      const feeds: Feed[] = []
      const rows: Row[] = []
      const urls: string[] = []
      const categories: Record<string, { name: string }> = {}
      for (let i = 0; i < 1200; i++) {
        const url = `https://f${i}.example/feed.xml`
        urls.push(url)
        feeds.push(rss(`f${i}`, url))
        rows.push(row(`f${i}`))
        categories[url] = { name: i % 2 ? 'Odd' : 'Even' }
      }
      const db = fakeDb(feeds, rows)
      remoteList({ rss: urls, categories })

      await sync(db)

      expect(rows.every((r, i) => r.tags.length === 0 && r.categoryId !== null && r.categoryId !== rows[i ^ 1]!.categoryId)).toBe(true)
      expect(db.category.findMany).toHaveBeenCalledTimes(1)
      expect(db.category.create).toHaveBeenCalledTimes(2)
      expect(db.subscription.updateMany).toHaveBeenCalledTimes(7)
    })

    it('keeps a feed in a category restyled here while the pull ran, and still takes the list tags', async () => {
      const categories = [category('cat-old', 'Old'), category('cat-news', 'News')]
      const rows = [row('feed-a'), row('feed-b', { categoryId: null })]
      const db = fakeDb([feedA, feedB], rows, categories)
      const updateMany = db.subscription.updateMany.getMockImplementation()!
      db.subscription.updateMany.mockImplementation(async (args) => {
        categories[0]!.styledAt = new Date()
        return updateMany(args)
      })
      remoteList({
        rss: [URL_A, URL_B],
        tags: { [URL_A]: ['new'], [URL_B]: ['new'] },
        categories: { [URL_A]: { name: 'News' }, [URL_B]: { name: 'News' } },
      })

      await sync(db)

      expect(rows.map((r) => [r.feedId, r.tags, r.categoryId])).toEqual([
        ['feed-a', ['new'], 'cat-old'],
        ['feed-b', ['new'], 'cat-news'],
      ])
    })

    it('does not move a feed whose category changed here while the pull ran', async () => {
      const categories = [category('cat-old', 'Old'), category('cat-news', 'News'), category('cat-mine', 'Mine')]
      const rows = [row('feed-a'), row('feed-b')]
      const db = fakeDb([feedA, feedB], rows, categories)
      const updateMany = db.subscription.updateMany.getMockImplementation()!
      db.subscription.updateMany.mockImplementationOnce(async (args) => {
        rows[0]!.categoryId = 'cat-mine'
        return updateMany(args)
      })
      remoteList({
        rss: [URL_A, URL_B],
        tags: { [URL_A]: ['new'], [URL_B]: ['new'] },
        categories: { [URL_A]: { name: 'News' }, [URL_B]: { name: 'News' } },
      })

      await sync(db)

      expect(rows.map((r) => [r.feedId, r.tags, r.categoryId])).toEqual([
        ['feed-a', ['new'], 'cat-mine'],
        ['feed-b', ['new'], 'cat-news'],
      ])
    })

    it('retries the list on the next sync when an update fails', async () => {
      const errors = vi.spyOn(console, 'error').mockImplementation(() => {})
      const rows = [row('feed-a')]
      const db = fakeDb([feedA], rows)
      const state = keepPrefs(db)
      db.subscription.updateMany.mockImplementationOnce(async () => { throw new Error('connection reset') })
      remoteList({ rss: [URL_A], tags: { [URL_A]: ['t'] } })

      await sync(db)

      expect(errors).toHaveBeenCalled()
      expect(rows[0]).toMatchObject({ tags: ['old'] })
      expect(state.prefs).not.toHaveProperty('lastSubscriptionSyncCreatedAt')

      await sync(db)

      expect(rows[0]).toMatchObject({ tags: ['t'] })
      expect(state.prefs).toMatchObject({ lastSubscriptionSyncCreatedAt: BigInt(LIST_AT) })
    })
  })

  describe('hardening of the tags and categories pass', () => {
    const BRIDGE = `https://bridge.example/${NPUB}/rss`
    const subOfType = (feeds: Feed[], rows: Row[], type: Feed['type']) =>
      rows.find((r) => feeds.find((f) => f.id === r.feedId)?.type === type)

    it.each([
      ['main first', ['NOSTR', 'NOSTR_VIDEO'] as const],
      ['video first', ['NOSTR_VIDEO', 'NOSTR'] as const],
    ])('leaves a main Nostr feed and its video feed as they are after pulling the list published from them (%s)', async (_, order) => {
      const categories = [category('cat-m', 'Main'), category('cat-v', 'Videos')]
      const rows = [
        row('main', { tags: ['m'], categoryId: 'cat-m' }),
        row('video', { tags: ['v', 'video'], categoryId: 'cat-v' }),
      ]
      const db = fakeDb([mainFeed, videoFeed], rows, categories)
      const published = {
        NOSTR: { type: 'NOSTR' as const, url: NPUB, tags: ['m'], category: { name: 'Main' } },
        NOSTR_VIDEO: { type: 'NOSTR_VIDEO' as const, url: NPUB, tags: ['v', 'video'], category: { name: 'Videos' } },
      }
      const list = actualSync.buildSubscriptionListFromFeeds(order.map((type) => published[type]))
      expect(list.tags).toEqual({ [NPUB]: ['m'] })
      expect(list.categories).toEqual({ [NPUB]: { name: 'Main' } })
      const before = rows.map((r) => ({ ...r }))
      remoteList(list)

      await sync(db)

      expect(rows).toEqual(before)
      expect(db.subscription.updateMany).not.toHaveBeenCalled()
    })

    it('leaves a video feed whose main feed was dropped as it is after pulling the list published from it', async () => {
      const rows = [
        row('main', { tags: ['m'], categoryId: null, deletedAt: BEFORE }),
        row('video', { tags: ['v', 'video'], categoryId: 'cat-v' }),
      ]
      const db = fakeDb([mainFeed, videoFeed], rows, [category('cat-v', 'Videos')])
      const list = actualSync.buildSubscriptionListFromFeeds([
        { type: 'NOSTR', url: NPUB, tags: ['m'], deletedAt: BEFORE },
        { type: 'NOSTR_VIDEO', url: NPUB, tags: ['v', 'video'], category: { name: 'Videos' } },
      ])
      expect(list).toMatchObject({ nostr: [NPUB], deleted: [NPUB], tags: { [NPUB]: ['v'] } })
      const before = rows.map((r) => ({ ...r }))
      remoteList(list)

      await sync(db)

      expect(rows).toEqual(before)
    })

    it('S1: gives a Nostr feed its own entry, not that of an RSS URL with its npub in it', async () => {
      const categories = [category('cat-b', 'Bridge'), category('cat-n', 'Nostr')]
      const rows = [row('bridge'), row('main')]
      const db = fakeDb([rss('bridge', BRIDGE), mainFeed], rows, categories)
      remoteList({
        rss: [BRIDGE],
        nostr: [NPUB],
        tags: { [BRIDGE]: ['b'], [NPUB]: ['n'] },
        categories: { [BRIDGE]: { name: 'Bridge' }, [NPUB]: { name: 'Nostr' } },
      })

      await sync(db)

      expect(rows.map((r) => [r.feedId, r.tags, r.categoryId])).toEqual([
        ['bridge', ['b'], 'cat-b'],
        ['main', ['n'], 'cat-n'],
      ])
    })

    it('S1b: gives a new Nostr feed none of the entry of an RSS URL with its npub in it', async () => {
      const feeds: Feed[] = []
      const rows: Row[] = []
      const db = fakeDb(feeds, rows)
      remoteList({ rss: [BRIDGE], nostr: [NPUB], tags: { [BRIDGE]: ['b'] }, categories: { [BRIDGE]: { name: 'Bridge' } } })

      await sync(db)

      expect(subOfType(feeds, rows, 'RSS')).toMatchObject({ tags: ['b'] })
      expect(subOfType(feeds, rows, 'RSS')!.categoryId).not.toBeNull()
      expect(subOfType(feeds, rows, 'NOSTR')).toMatchObject({ tags: [], categoryId: null })
    })

    it('S16: does not count a deleted RSS URL with an npub in it as deleting the Nostr feed', async () => {
      const rows = [row('main'), row('bridge', { deletedAt: BEFORE })]
      const db = fakeDb([mainFeed, rss('bridge', BRIDGE)], rows)
      remoteList({ nostr: [NPUB], deleted: [BRIDGE], tags: { [NPUB]: ['n'] } })

      await sync(db)

      expect(rows[0]).toMatchObject({ tags: ['n'], categoryId: null })
      expect(rows[1]).toMatchObject({ deletedAt: BEFORE })
    })

    it('S16: brings back the main Nostr feed when only an RSS URL with its npub in it is deleted', async () => {
      const rows = [row('main', { deletedAt: BEFORE }), row('video')]
      const db = fakeDb([mainFeed, videoFeed], rows)
      remoteList({ nostr: [NPUB], deleted: [BRIDGE] })

      await sync(db)

      expect(rows[0]).toMatchObject({ deletedAt: null })
    })

    it('S3: applies a list to a feed whose read coverage was recorded after the list', async () => {
      const rows = [row('feed-a', { readListAppliedAt: null })]
      const db = fakeDb([feedA], rows)
      await feedRouter.createCaller(ctx(db)).markReadListApplied({ feedIds: ['feed-a'] })
      expect(rows[0]!.updatedAt.getTime()).toBeGreaterThan(LIST_AT * 1000)
      remoteList({ rss: [URL_A], tags: { [URL_A]: ['t'] } })

      await sync(db)

      expect(rows[0]).toMatchObject({ tags: ['t'], categoryId: null })
    })

    it('S4: applies a newer list after the writes of the pull before it', async () => {
      const rows = [row('feed-a')]
      const db = fakeDb([feedA], rows)
      const state = keepPrefs(db)
      remoteList({ rss: [URL_A], tags: { [URL_A]: ['first'] } })
      await sync(db)
      expect(rows[0]).toMatchObject({ tags: ['first'], organizedAt: null })

      remoteList({ rss: [URL_A], tags: { [URL_A]: ['second'] } }, LIST_AT + 60)
      await sync(db)

      expect(rows[0]).toMatchObject({ tags: ['second'] })
      expect(state.prefs).toMatchObject({ lastSubscriptionSyncCreatedAt: BigInt(LIST_AT + 60) })
    })

    it('keeps the tags of a feed the tag map leaves out when the map is full', async () => {
      const full: Record<string, string[]> = {}
      for (let i = 0; i < 5000; i++) full[`https://x${i}.example/feed.xml`] = ['other']
      const rows = [row('feed-a', { categoryId: null })]
      const db = fakeDb([feedA], rows)
      remoteList({ rss: [URL_A], tags: full })

      await sync(db)

      expect(rows[0]).toMatchObject({ tags: ['old'], categoryId: null })
    })

    it('trims tags and category names, drops empty and repeated tags, and keeps their case', async () => {
      const rows = [row('feed-a'), row('feed-b', { deletedAt: BEFORE }), row('feed-c')]
      const urlC = 'https://c.example/feed.xml'
      const db = fakeDb([feedA, feedB, rss('feed-c', urlC)], rows, [category('cat-news', 'News')])
      const tags = [' x ', 'x', '', '  ', 'X']
      remoteList({
        rss: [URL_A, URL_B, urlC],
        tags: { [URL_A]: tags, [URL_B]: tags },
        categories: { [URL_A]: { name: '  News ' }, [URL_B]: { name: 'News' }, [urlC]: { name: '   ' } },
      })

      await sync(db)

      expect(rows.map((r) => [r.tags, r.categoryId])).toEqual([
        [['x', 'X'], 'cat-news'],
        [['x', 'X'], 'cat-news'],
        [[], null],
      ])
    })

    it('maps a category name with spaces at its ends back to its own category after a publish', async () => {
      const categories = [category('cat-w', ' Work', { color: '#f00' })]
      const rows = [row('feed-a', { tags: ['t'], categoryId: 'cat-w' })]
      const db = fakeDb([feedA], rows, categories)
      const list = actualSync.buildSubscriptionListFromFeeds([
        { type: 'RSS', url: URL_A, tags: ['t'], category: { name: ' Work', color: '#f00' } },
      ])
      const before = rows.map((r) => ({ ...r }))
      remoteList(list)

      await sync(db)

      expect(rows).toEqual(before)
      expect(categories).toHaveLength(1)
      expect(db.category.create).not.toHaveBeenCalled()
      expect(db.subscription.updateMany).not.toHaveBeenCalled()
      expect(db.category.updateMany).not.toHaveBeenCalled()
    })

    it('files a feed under an existing category whose name the list gives with spaces at its ends, and styles it', async () => {
      const categories = [category('cat-w', 'Work')]
      const rows = [row('feed-a')]
      const db = fakeDb([feedA], rows, categories)
      remoteList({ rss: [URL_A], categories: { [URL_A]: { name: ' Work', color: '#0f0' } } as never })

      await sync(db)

      expect(rows[0]).toMatchObject({ categoryId: 'cat-w' })
      expect(categories).toMatchObject([{ name: 'Work', color: '#0f0' }])
    })

    it('keeps the category of a listed feed whose category entry was dropped as invalid', async () => {
      relayEvents.push({
        kind: 30404,
        pubkey: PUBKEY,
        created_at: LIST_AT,
        tags: [['d', 'readstr-subscriptions']],
        content: JSON.stringify({ rss: [URL_A, URL_B], nostr: [], categories: { [URL_A]: { name: 'Bad\u0000' } } }),
        id: 'id-dropped',
        sig: 'sig',
      })
      const parsed = await actualSync.fetchSubscriptionListFromServer(PUBKEY, ['wss://relay.invalid'])
      expect(parsed.data).toMatchObject({ categories: {}, droppedCategoryKeys: [URL_A] })
      vi.mocked(fetchSubscriptionListFromServer).mockResolvedValue(parsed)
      const rows = [row('feed-a'), row('feed-b')]
      const db = fakeDb([feedA, feedB], rows, [category('cat-old', 'Old')])

      await sync(db)

      expect(rows.map((r) => [r.feedId, r.categoryId])).toEqual([['feed-a', 'cat-old'], ['feed-b', null]])
    })

    it('lets the main Nostr feed follow the list after publishing with only its video feed unsubscribed', async () => {
      const list = actualSync.buildSubscriptionListFromFeeds([
        { type: 'NOSTR', url: NPUB, tags: ['n'], category: { name: 'News' } },
        { type: 'NOSTR_VIDEO', url: NPUB, tags: ['v', 'video'], deletedAt: BEFORE },
      ])
      expect(list.deleted ?? []).toEqual([])
      expect(list).toMatchObject({ nostr: [NPUB], tags: { [NPUB]: ['n'] }, categories: { [NPUB]: { name: 'News' } } })
      const rows = [row('main'), row('video', { deletedAt: BEFORE })]
      const db = fakeDb([mainFeed, videoFeed], rows, [category('cat-news', 'News')])
      remoteList(list)

      await sync(db)

      expect(rows.map((r) => [r.feedId, r.tags, r.categoryId, r.deletedAt])).toEqual([
        ['main', ['n'], 'cat-news', null],
        ['video', ['old'], 'cat-old', BEFORE],
      ])
    })

    it('publishes an npub as deleted for a dropped main feed, or a dropped video feed without one', () => {
      const build = actualSync.buildSubscriptionListFromFeeds
      const OTHER_NPUB = 'npub1' + 'q'.repeat(58)
      expect(build([
        { type: 'NOSTR', url: NPUB, deletedAt: BEFORE },
        { type: 'NOSTR_VIDEO', url: NPUB, deletedAt: BEFORE },
        { type: 'NOSTR_VIDEO', url: OTHER_NPUB, deletedAt: BEFORE },
      ]).deleted).toEqual([NPUB, OTHER_NPUB])
    })

    it('creates a category past the largest sort order without failing the list', async () => {
      const categories = [category('cat-max', 'Max', { sortOrder: 2147483647 })]
      const rows = [row('feed-a'), row('feed-b')]
      const db = fakeDb([feedA, feedB], rows, categories)
      const state = keepPrefs(db)
      remoteList({ rss: [URL_A, URL_B], categories: { [URL_A]: { name: 'New' }, [URL_B]: { name: 'Newer' } } })

      await sync(db)

      expect(categories.map((c) => [c.name, c.sortOrder])).toEqual([
        ['Max', 2147483647],
        ['New', 2147483647],
        ['Newer', 2147483647],
      ])
      expect(state.prefs).toMatchObject({ lastSubscriptionSyncCreatedAt: BigInt(LIST_AT) })
    })

    it('keeps an edit made while the pull ran of a list dated ahead of this clock', async () => {
      const rows = [row('feed-a')]
      const db = fakeDb([feedA], rows, [category('cat-news', 'News')])
      const findMany = db.category.findMany.getMockImplementation()!
      db.category.findMany.mockImplementation(async (args) => {
        Object.assign(rows[0]!, { tags: ['mine'], organizedAt: new Date() })
        return findMany(args)
      })
      remoteList({ rss: [URL_A], tags: { [URL_A]: ['remote'] } }, Math.floor(Date.now() / 1000) + 300)

      await sync(db)

      expect(rows[0]).toMatchObject({ tags: ['mine'], categoryId: 'cat-old' })
    })

    it('does not count a pull of its own as an edit, nor a category it creates or restyles', async () => {
      const categories = [category('cat-news', 'News')]
      const rows = [row('feed-a'), row('feed-b')]
      const db = fakeDb([feedA, feedB], rows, categories)
      remoteList({
        rss: [URL_A, URL_B],
        tags: { [URL_A]: ['t'] },
        categories: { [URL_A]: { name: 'News', color: '#f00' }, [URL_B]: { name: 'Fresh', color: '#0f0' } } as never,
      })

      await sync(db)

      expect(categories).toMatchObject([
        { name: 'News', color: '#f00', styledAt: null },
        { name: 'Fresh', color: '#0f0', styledAt: null },
      ])
      expect(rows.map((r) => [r.tags, r.categoryId, r.organizedAt])).toEqual([
        [['t'], 'cat-news', null],
        [[], categories[1]!.id, null],
      ])
    })

    it('retries the list on the next sync when a category for a revived feed cannot be created', async () => {
      const errors = vi.spyOn(console, 'error').mockImplementation(() => {})
      const categories: Category[] = []
      const rows = [row('feed-a', { deletedAt: BEFORE })]
      const db = fakeDb([feedA], rows, categories)
      const state = keepPrefs(db)
      db.category.create.mockImplementationOnce(async () => { throw new Error('connection reset') })
      remoteList({ rss: [URL_A], categories: { [URL_A]: { name: 'News' } } })

      await sync(db)

      expect(errors).toHaveBeenCalled()
      expect(rows[0]).toMatchObject({ deletedAt: BEFORE })
      expect(state.prefs).not.toHaveProperty('lastSubscriptionSyncCreatedAt')

      await sync(db)

      expect(categories).toMatchObject([{ name: 'News' }])
      expect(rows[0]).toMatchObject({ deletedAt: null, categoryId: categories[0]!.id })
      expect(state.prefs).toMatchObject({ lastSubscriptionSyncCreatedAt: BigInt(LIST_AT) })
    })

    it('retries the list on the next sync when adding a feed fails', async () => {
      const errors = vi.spyOn(console, 'error').mockImplementation(() => {})
      const feeds: Feed[] = []
      const rows: Row[] = []
      const db = fakeDb(feeds, rows)
      const state = keepPrefs(db)
      db.feed.create.mockImplementationOnce(async () => { throw new Error('connection reset') })
      remoteList({ rss: [URL_A], tags: { [URL_A]: ['t'] } })

      await sync(db)

      expect(errors).toHaveBeenCalled()
      expect(rows).toEqual([])
      expect(state.prefs).not.toHaveProperty('lastSubscriptionSyncCreatedAt')

      await sync(db)

      expect(rows).toMatchObject([{ feedId: feeds[0]!.id, tags: ['t'] }])
      expect(state.prefs).toMatchObject({ lastSubscriptionSyncCreatedAt: BigInt(LIST_AT) })
    })

    it('keeps an edit made while the list was being fetched, of a list dated ahead of this clock', async () => {
      const rows = [row('feed-a')]
      const db = fakeDb([feedA], rows)
      const wait = () => new Promise((resolve) => setTimeout(resolve, 5))
      vi.mocked(fetchSubscriptionListFromServer).mockImplementation(async () => {
        await wait()
        Object.assign(rows[0]!, { tags: ['mine'], organizedAt: new Date() })
        await wait()
        return { success: true, data: { rss: [URL_A], nostr: [], tags: { [URL_A]: ['remote'] }, categories: {} } as never, createdAt: Math.floor(Date.now() / 1000) + 300 }
      })

      await sync(db)

      expect(rows[0]).toMatchObject({ tags: ['mine'], categoryId: 'cat-old' })
    })

    it('keeps the category of a feed the category map leaves out when entries dropped as invalid fill it', async () => {
      const categories: Record<string, { name: string }> = {}
      for (let i = 0; i < 4999; i++) categories[`https://x${i}.example/feed.xml`] = { name: 'Other' }
      const rows = [row('feed-a', { tags: [] })]
      const db = fakeDb([feedA], rows, [category('cat-old', 'Old')])
      remoteList({ rss: [URL_A], categories, droppedCategoryKeys: ['https://bad.example/feed.xml'] })

      await sync(db)

      expect(rows[0]).toMatchObject({ categoryId: 'cat-old' })
    })

    it('styles the category a feed is filed under when names differ only by spaces at their ends', async () => {
      const categories = [category('cat-sw', ' Work'), category('cat-w', 'Work')]
      const rows = [row('feed-a', { tags: [] })]
      const db = fakeDb([feedA], rows, categories)
      remoteList({ rss: [URL_A], categories: { [URL_A]: { name: ' Work', color: '#0f0' } } as never })

      await sync(db)

      expect(rows[0]).toMatchObject({ categoryId: 'cat-sw' })
      expect(categories.map((c) => [c.id, c.color])).toEqual([['cat-sw', '#0f0'], ['cat-w', null]])
    })
  })

  it('retries the list on the next sync when a revive batch fails', async () => {
    const errors = vi.spyOn(console, 'error').mockImplementation(() => {})
    const feeds: Feed[] = []
    const rows: Row[] = []
    const urls: string[] = []
    for (let i = 0; i < 700; i++) {
      const url = `https://f${i}.example/feed.xml`
      urls.push(url)
      feeds.push(rss(`f${i}`, url))
      rows.push(row(`f${i}`, { deletedAt: BEFORE }))
    }
    const db = fakeDb(feeds, rows)
    let prefs: Record<string, unknown> | null = null
    db.userPreference.findUnique.mockImplementation(async () => prefs as never)
    db.userPreference.upsert.mockImplementation(async (args: { create?: object; update: object }) => {
      prefs = prefs ? { ...prefs, ...args.update } : { ...args.create }
      return args
    })
    const updateMany = db.subscription.updateMany.getMockImplementation()!
    db.subscription.updateMany
      .mockImplementationOnce(updateMany)
      .mockImplementationOnce(async () => { throw new Error('connection reset') })
    remoteList({ rss: urls })

    await sync(db)

    expect(rows.filter((r) => r.deletedAt === null)).toHaveLength(500)
    expect(errors).toHaveBeenCalled()
    expect(db.userPreference.upsert).toHaveBeenCalledTimes(1)
    expect(db.userPreference.upsert.mock.calls[0]![0]).toHaveProperty('update.updatedAt')
    expect(db.userPreference.upsert.mock.calls[0]![0]).not.toHaveProperty('update.lastSubscriptionSyncCreatedAt')
    expect(db.userPreference.upsert.mock.calls[0]![0]).not.toHaveProperty('create.lastSubscriptionSyncCreatedAt')

    await sync(db)

    expect(rows.every((r) => r.deletedAt === null && r.readListAppliedAt === null)).toBe(true)
    expect(prefs).toMatchObject({ lastSubscriptionSyncCreatedAt: BigInt(LIST_AT) })
  })

  it.each([
    ['too large for a Date', 1e15],
    ['fractional', LIST_AT + 0.5],
    ['a day in the future', Math.floor(Date.now() / 1000) + 86400],
  ])('ignores a list whose created_at is %s', async (_, createdAt) => {
    const errors = vi.spyOn(console, 'error').mockImplementation(() => {})
    const rows = [row('feed-a', { deletedAt: new Date(Date.now() - 60_000) })]
    const db = fakeDb([feedA], rows)
    remoteList({ rss: [URL_A] }, createdAt)

    await sync(db)

    expect(errors).not.toHaveBeenCalled()
    expect(rows[0]!.deletedAt).not.toBeNull()
    expect(db.userPreference.upsert).toHaveBeenCalledTimes(1)
    expect(db.userPreference.upsert.mock.calls[0]![0]).not.toHaveProperty('update.lastSubscriptionSyncCreatedAt')
  })
})

describe('soft-deleted subscriptions are hidden', () => {
  const caller = (db: unknown) => feedRouter.createCaller(ctx(db))

  it('from the tag list', async () => {
    const rows = [row('feed-a', { tags: ['kept'] }), row('feed-b', { tags: ['gone'], deletedAt: BEFORE })]
    const tags = await caller(fakeDb([feedA, feedB], rows)).getUserTags()
    expect(tags.map((t: { tag: string }) => t.tag)).toEqual(['kept'])
  })

  it('from category feed counts', async () => {
    const rows = [row('feed-a', { categoryId: 'c' }), row('feed-b', { categoryId: 'c', deletedAt: BEFORE })]
    const categories = await caller(fakeDb([feedA, feedB], rows, [category('c', 'News')])).getCategories()
    expect(categories).toMatchObject([{ id: 'c', feedCount: 1 }])
  })

  it('from categories with unread counts, including the uncategorized bucket', async () => {
    const rows = [
      row('feed-a', { categoryId: 'c', deletedAt: BEFORE }),
      row('feed-b', { categoryId: null, deletedAt: BEFORE }),
    ]
    const categories = await caller(fakeDb([feedA, feedB], rows, [category('c', 'News')])).getCategoriesWithUnread()
    expect(categories).toEqual([expect.objectContaining({ id: 'c', feedCount: 0 })])
  })

  it('from the feed refresh', async () => {
    const feeds = [rss('feed-a', URL_A, { isActive: true }), rss('feed-b', URL_B, { isActive: true })]
    const rows = [row('feed-a'), row('feed-b', { deletedAt: BEFORE })]

    const result = await caller(fakeDb(feeds, rows)).refreshAllFeeds({ force: true })

    expect(result).toMatchObject({ total: 1, refreshed: 1 })
    expect(fetchAndParseFeed).toHaveBeenCalledTimes(1)
    expect(fetchAndParseFeed).toHaveBeenCalledWith(URL_A)
  })
})

describe('fetchSubscriptionListFromServer created_at validation', () => {
  const now = Math.floor(Date.now() / 1000)
  function listEvent(created_at: number, rssUrl: string) {
    return {
      kind: 30404,
      pubkey: PUBKEY,
      created_at,
      tags: [['d', 'readstr-subscriptions']],
      content: JSON.stringify({ rss: [rssUrl], nostr: [] }),
      id: `id-${created_at}`,
      sig: 'sig',
    }
  }

  it.each([
    ['a day in the future', now + 86400],
    ['too large for a Date', 1e15],
    ['fractional', now - 99.5],
    ['negative', -1],
  ])('skips an event dated %s and uses the newest valid one', async (_, bad) => {
    relayEvents.push(listEvent(now - 100, URL_A), listEvent(bad, URL_B))

    const result = await actualSync.fetchSubscriptionListFromServer(PUBKEY, ['wss://relay.invalid'])

    expect(result).toMatchObject({ success: true, createdAt: now - 100, data: { rss: [URL_A] } })
  })

  it('drops tags and category entries with control characters rather than the list', async () => {
    relayEvents.push({
      ...listEvent(now - 100, URL_A),
      content: JSON.stringify({
        rss: [URL_A, URL_B],
        nostr: [],
        tags: { [URL_A]: ['ok', 'bad\u0000', 'tab\there'] },
        categories: { [URL_A]: { name: 'News' }, [URL_B]: { name: 'Bad\u0000' }, [NPUB]: { name: 'Fine', icon: '\u0001' } },
      }),
    })

    const result = await actualSync.fetchSubscriptionListFromServer(PUBKEY, ['wss://relay.invalid'])

    expect(result).toMatchObject({ success: true, data: { rss: [URL_A, URL_B] } })
    expect(result.data!.tags).toEqual({ [URL_A]: ['ok'] })
    expect(result.data!.categories).toEqual({ [URL_A]: { name: 'News' } })
    expect(result.data!.droppedCategoryKeys).toEqual([URL_B, NPUB])
  })

  it('accepts an event within the allowed clock skew', async () => {
    const skewed = now + actualSync.MAX_FUTURE_SKEW_SECONDS - 60
    relayEvents.push(listEvent(now - 100, URL_A), listEvent(skewed, URL_B))

    const result = await actualSync.fetchSubscriptionListFromServer(PUBKEY, ['wss://relay.invalid'])

    expect(result).toMatchObject({ success: true, createdAt: skewed, data: { rss: [URL_B] } })
  })
})

describe('normalizeUrlForComparison', () => {
  const norm = actualSync.normalizeUrlForComparison

  it('keeps a non-default port so feeds on different ports stay distinct', () => {
    expect(norm('https://a.example:8000/feed.xml')).not.toBe(norm('https://a.example:9000/feed.xml'))
    expect(norm('https://a.example:8000/feed.xml')).not.toBe(norm(URL_A))
    expect(norm('https://A.EXAMPLE:8000/feed.xml/')).toBe(norm('http://a.example:8000/feed.xml'))
  })

  it('treats a default port as no port', () => {
    expect(norm('https://a.example:443/feed.xml')).toBe(norm(URL_A))
    expect(norm('http://a.example:80/feed.xml')).toBe(norm(URL_A))
  })
})

describe('excludeUnsubscribedSince', () => {
  const toAdd = [
    { type: 'RSS' as const, url: 'https://A.example/feed.xml/' },
    { type: 'RSS' as const, url: URL_B },
    { type: 'NOSTR' as const, url: NPUB },
  ]

  it('drops feeds unsubscribed at or after the list and keeps the rest', () => {
    const subs = [
      { type: 'RSS' as const, url: URL_A, deletedAt: new Date(LIST_AT * 1000) },
      { type: 'RSS' as const, url: URL_B, deletedAt: BEFORE },
      { type: 'NOSTR' as const, url: NPUB.toUpperCase().replace('NPUB1', 'npub1'), deletedAt: AFTER },
    ]
    expect(actualSync.excludeUnsubscribedSince(toAdd, subs, LIST_AT)).toEqual([toAdd[1]])
  })

  it('ignores video rows and active rows', () => {
    const subs = [
      { type: 'NOSTR_VIDEO' as const, url: NPUB, deletedAt: AFTER },
      { type: 'RSS' as const, url: URL_A, deletedAt: null },
    ]
    expect(actualSync.excludeUnsubscribedSince(toAdd, subs, LIST_AT)).toEqual(toAdd)
  })
})
